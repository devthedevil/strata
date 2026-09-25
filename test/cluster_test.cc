// Distributed correctness and fault tolerance.
//
// Every test here runs real cells behind the real protocol over real sockets on
// loopback, driven by the real coordinator. The point is that the invariant
// under test — the answer does not change when things fail — is checked against
// the same code path that serves production traffic.
#include "../src/cluster/coordinator.h"
#include "../src/cmd/dataset.h"
#include "../src/net/service.h"
#include "harness.h"

#include <unistd.h>
#include <memory>

using namespace strata;

namespace {

// One cell plus the server in front of it, on an ephemeral port.
struct TestCell {
  std::unique_ptr<Cell> cell;
  std::unique_ptr<Server> server;
  std::string id;
  std::string endpoint;
};

struct TestCluster {
  std::vector<std::unique_ptr<TestCell>> cells;
  std::string dir;

  ~TestCluster() {
    for (auto& c : cells) {
      if (c->server) c->server->Stop();
    }
  }

  std::vector<CellEndpoint> endpoints() const {
    std::vector<CellEndpoint> v;
    for (const auto& c : cells) v.push_back({c->id, c->endpoint});
    return v;
  }

  Cell* ById(const std::string& id) {
    for (auto& c : cells) {
      if (c->id == id) return c->cell.get();
    }
    return nullptr;
  }

  void DisarmAll() {
    for (auto& c : cells) c->cell->failpoints().DisarmAll();
  }
};

std::unique_ptr<TestCluster> StartCluster(size_t n) {
  static int counter = 0;
  auto tc = std::make_unique<TestCluster>();
  tc->dir = "/tmp/strata_cluster_" + std::to_string(getpid()) + "_" + std::to_string(counter++);
  EnsureDirectory(tc->dir);

  for (size_t i = 0; i < n; i++) {
    auto t = std::make_unique<TestCell>();
    t->id = "cell-" + std::to_string(i);
    Cell::Options o;
    o.data_dir = JoinPath(tc->dir, t->id);
    o.cell_id = t->id;
    o.cu_rows = 2048;
    o.dram_cache_bytes = 8 << 20;
    o.flash_cache_bytes = 16 << 20;
    CHECK_OK(Cell::Open(o, &t->cell));

    t->server = std::make_unique<Server>("127.0.0.1", 0, MakeCellHandler(t->cell.get()));
    CHECK_OK(t->server->Start());
    t->endpoint = "127.0.0.1:" + std::to_string(t->server->port());
    tc->cells.push_back(std::move(t));
  }
  return tc;
}

// Loads a segment and returns the cluster map.
ClusterMap LoadSegment(Coordinator* coord, uint64_t rows, uint32_t partitions,
                       uint32_t replication) {
  const Schema s = OrdersSchema();
  CHECK_OK(coord->CreateSegment("orders", s));
  LoadBatch b = GenerateOrders(rows);
  ClusterMap map;
  CHECK_OK(coord->Load("orders", s, b, partitions, replication, &map));
  return map;
}

ScanRequest CountRequest() {
  ScanRequest r;
  r.table = "orders";
  r.aggregates = {{AggKind::kCount, -1}, {AggKind::kSum, 5}};
  return r;
}

}  // namespace

TEST(DistributedScanReturnsEveryRowExactlyOnce) {
  auto tc = StartCluster(3);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 30000, 6, 2);

  CHECK_EQ(map.partitions.size(), size_t(6));
  CHECK_EQ(map.ReplicationFactor(), size_t(2));

  ScanResult res;
  CoordStats cs;
  CHECK_OK(coord.Scan(map, CountRequest(), &res, &cs));
  CHECK_EQ(res.aggregates[0].Final().i, int64_t(30000));
  CHECK_EQ(cs.cell_failures, uint64_t(0));
}

TEST(MirrorsLandOnDifferentCells) {
  auto tc = StartCluster(4);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 8000, 8, 2);
  for (const auto& p : map.partitions) {
    CHECK_EQ(p.replicas.size(), size_t(2));
    // Storing both copies on one machine would make the replication factor a
    // lie the moment that machine fails.
    CHECK_TRUE(p.replicas[0].cell_id != p.replicas[1].cell_id);
  }
}

TEST(ScanSurvivesACellRefusingWork) {
  auto tc = StartCluster(3);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 20000, 6, 2);

  ScanResult clean;
  CoordStats cs0;
  CHECK_OK(coord.Scan(map, CountRequest(), &clean, &cs0));

  tc->ById("cell-1")->failpoints().Arm(Failpoint::kRejectAll, 1.0);

  ScanResult degraded;
  CoordStats cs;
  CHECK_OK(coord.Scan(map, CountRequest(), &degraded, &cs));

  // The answer is the invariant. Losing a cell may cost latency; it must not
  // cost rows.
  CHECK_EQ(degraded.aggregates[0].Final().i, clean.aggregates[0].Final().i);
  CHECK_NEAR(degraded.aggregates[1].Final().d, clean.aggregates[1].Final().d, 1e-6);
  CHECK_TRUE(cs.partitions_failed_over > 0);
  CHECK_TRUE(cs.cell_failures > 0);
}

TEST(ScanSurvivesInjectedDeviceErrors) {
  auto tc = StartCluster(3);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 20000, 6, 2);

  ScanResult clean;
  CoordStats cs0;
  CHECK_OK(coord.Scan(map, CountRequest(), &clean, &cs0));

  tc->ById("cell-0")->failpoints().Arm(Failpoint::kScanIoError, 1.0);
  ScanResult degraded;
  CoordStats cs;
  CHECK_OK(coord.Scan(map, CountRequest(), &degraded, &cs));
  CHECK_EQ(degraded.aggregates[0].Final().i, clean.aggregates[0].Final().i);
}

TEST(ScanSurvivesInjectedCorruption) {
  auto tc = StartCluster(3);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 20000, 6, 2);

  ScanResult clean;
  CoordStats cs0;
  CHECK_OK(coord.Scan(map, CountRequest(), &clean, &cs0));

  // Corruption is not retryable at the same replica, but it is exactly the case
  // where the mirror is worth trying: the other copy is a different set of
  // bytes on a different device.
  tc->ById("cell-2")->failpoints().Arm(Failpoint::kScanCorruption, 1.0);
  ScanResult degraded;
  CoordStats cs;
  CHECK_OK(coord.Scan(map, CountRequest(), &degraded, &cs));
  CHECK_EQ(degraded.aggregates[0].Final().i, clean.aggregates[0].Final().i);
  CHECK_TRUE(cs.partitions_failed_over > 0);
}

TEST(ProjectionResultsAreIdenticalUnderFaults) {
  auto tc = StartCluster(3);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 12000, 6, 2);

  ScanRequest req;
  req.table = "orders";
  req.projection = {0};
  req.filter = Expr::Cmp(Op::kEq, 4, Value::Str("ACTIVE"));

  auto run = [&](ScanResult* out) {
    ScanRequest r;
    r.table = req.table;
    r.projection = req.projection;
    std::vector<uint8_t> tmp;
    req.filter->Encode(&tmp);
    Reader rr{Slice(tmp)};
    Schema dummy;
    CHECK_OK(Expr::Decode(&rr, dummy, &r.filter));
    CoordStats cs;
    CHECK_OK(coord.Scan(map, r, out, &cs));
  };

  ScanResult clean;
  run(&clean);

  tc->ById("cell-1")->failpoints().Arm(Failpoint::kScanIoError, 1.0);
  ScanResult degraded;
  run(&degraded);

  CHECK_EQ(degraded.rows.rows, clean.rows.rows);
  // Row order across cells is not guaranteed, so compare the multiset of keys.
  std::vector<int64_t> a = clean.rows.i64[0], b = degraded.rows.i64[0];
  std::sort(a.begin(), a.end());
  std::sort(b.begin(), b.end());
  CHECK_TRUE(a == b);
}

TEST(DistributedLimitReturnsExactlyTheRequestedRows) {
  auto tc = StartCluster(3);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 30000, 6, 2);

  for (uint64_t limit : {1ull, 7ull, 100ull}) {
    ScanRequest req;
    req.table = "orders";
    req.projection = {0};
    req.limit = limit;
    ScanResult res;
    CoordStats cs;
    CHECK_OK(coord.Scan(map, req, &res, &cs));
    // Every cell applies the limit to its own extents, so without a merge-side
    // truncation this comes back as limit multiplied by the number of cells.
    CHECK_EQ(res.rows.rows, size_t(limit));
    CHECK_EQ(res.rows.i64[0].size(), size_t(limit));
  }
}

TEST(NonRetryableErrorsFailFastInsteadOfFailingOver) {
  auto tc = StartCluster(3);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 6000, 6, 2);

  ScanRequest bad;
  bad.table = "orders";
  bad.projection = {99};  // no such column

  ScanResult res;
  CoordStats cs;
  Status s = coord.Scan(map, bad, &res, &cs);
  CHECK_CODE(s, Code::kInvalidArgument);
  // The whole point: an error that will fail identically at every replica must
  // not be retried once per replica.
  CHECK_TRUE(cs.attempts <= 1);
}

TEST(LosingEveryReplicaOfAPartitionIsReportedNotHidden) {
  auto tc = StartCluster(2);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 8000, 4, 2);

  tc->ById("cell-0")->failpoints().Arm(Failpoint::kRejectAll, 1.0);
  tc->ById("cell-1")->failpoints().Arm(Failpoint::kRejectAll, 1.0);

  ScanResult res;
  CoordStats cs;
  Status s = coord.Scan(map, CountRequest(), &res, &cs);
  // Returning a partial count silently would be the worst possible outcome.
  CHECK_FALSE(s.ok());
  CHECK_CODE(s, Code::kUnavailable);
}

TEST(SingleReplicaClusterStillFailsLoudly) {
  auto tc = StartCluster(3);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 9000, 3, 1);
  CHECK_EQ(map.ReplicationFactor(), size_t(1));

  ScanResult ok;
  CoordStats cs0;
  CHECK_OK(coord.Scan(map, CountRequest(), &ok, &cs0));
  CHECK_EQ(ok.aggregates[0].Final().i, int64_t(9000));

  tc->ById(map.partitions[0].replicas[0].cell_id)
      ->failpoints().Arm(Failpoint::kRejectAll, 1.0);
  ScanResult res;
  CoordStats cs;
  CHECK_FALSE(coord.Scan(map, CountRequest(), &res, &cs).ok());
}

TEST(RoutingAnExtentToTheWrongCellIsSurfaced) {
  auto tc = StartCluster(2);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 4000, 2, 1);

  // Hand a cell an extent id it does not hold. A cell that quietly returned
  // zero rows here would turn a routing bug into a wrong answer.
  ClusterMap broken = map;
  broken.partitions[0].replicas[0].extents = {9999};

  ScanResult res;
  CoordStats cs;
  Status s = coord.Scan(broken, CountRequest(), &res, &cs);
  CHECK_FALSE(s.ok());
}

TEST(SmartFileCreationFormatsLocally) {
  auto tc = StartCluster(1);
  Cell* c = tc->ById("cell-0");
  CHECK_OK(c->CreateSegment("cap", OrdersSchema()));

  uint64_t not_shipped = 0;
  std::vector<uint64_t> ext;
  CHECK_OK(c->CreateFile("cap", 16, 8192, &not_shipped, &ext));
  CHECK_EQ(ext.size(), size_t(16));
  CHECK_TRUE(not_shipped > 0);

  SegmentMeta m;
  CHECK_OK(c->DescribeSegment("cap", &m));
  CHECK_EQ(m.extents.size(), size_t(16));
  CHECK_EQ(m.Rows(), uint64_t(0));

  // The formatted extents must be readable, not just present.
  ScanRequest r;
  r.table = "cap";
  r.extents = ext;
  r.aggregates = {{AggKind::kCount, -1}};
  ScanResult res;
  CHECK_OK(c->Scan(r, &res));
  CHECK_EQ(res.aggregates[0].Final().i, int64_t(0));
}

TEST(IncrementalBackupShipsOnlyWhatChanged) {
  auto tc = StartCluster(1);
  Cell* c = tc->ById("cell-0");
  const Schema s = OrdersSchema();
  CHECK_OK(c->CreateSegment("bk", s));

  LoadBatch first = GenerateOrders(6000);
  CHECK_OK(c->Load("bk", first, nullptr));

  Cell::BackupPlan full;
  CHECK_OK(c->PlanBackup("bk", 0, &full));
  CHECK_TRUE(full.changed.size() > 0);
  const uint64_t watermark = full.segment_version;

  // Nothing has changed since the full backup.
  Cell::BackupPlan none;
  CHECK_OK(c->PlanBackup("bk", watermark, &none));
  CHECK_EQ(none.changed.size(), size_t(0));
  CHECK_EQ(none.bytes_changed, uint64_t(0));

  // Write more data; only the new extents should be in the next increment.
  LoadBatch more = GenerateOrders(2000, 7);
  CHECK_OK(c->Load("bk", more, nullptr));
  Cell::BackupPlan incr;
  CHECK_OK(c->PlanBackup("bk", watermark, &incr));
  CHECK_TRUE(incr.changed.size() > 0);
  CHECK_TRUE(incr.changed.size() < full.changed.size() + incr.changed.size());
  CHECK_TRUE(incr.bytes_changed < incr.bytes_total);

  // And the shipped extent must actually read back.
  std::vector<uint8_t> raw;
  CHECK_OK(c->ReadExtentRaw("bk", incr.changed[0].id, &raw));
  CHECK_TRUE(raw.size() > 0);
}

TEST(ClusterMapSurvivesASaveLoadCycle) {
  auto tc = StartCluster(2);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 5000, 4, 2);

  const std::string path = JoinPath(tc->dir, "map.bin");
  CHECK_OK(map.Save(path));
  ClusterMap back;
  CHECK_OK(ClusterMap::Load(path, &back));

  CHECK_STREQ(back.segment, map.segment);
  CHECK_EQ(back.partitions.size(), map.partitions.size());
  CHECK_EQ(back.schema.size(), map.schema.size());
  for (size_t i = 0; i < map.partitions.size(); i++) {
    CHECK_EQ(back.partitions[i].replicas.size(), map.partitions[i].replicas.size());
    CHECK_STREQ(back.partitions[i].replicas[0].cell_id,
                map.partitions[i].replicas[0].cell_id);
    CHECK_TRUE(back.partitions[i].replicas[0].extents ==
               map.partitions[i].replicas[0].extents);
  }

  ScanResult res;
  CoordStats cs;
  CHECK_OK(coord.Scan(back, CountRequest(), &res, &cs));
  CHECK_EQ(res.aggregates[0].Final().i, int64_t(5000));
}

TEST(CorruptClusterMapIsRejected) {
  auto tc = StartCluster(1);
  Coordinator coord(tc->endpoints(), {});
  ClusterMap map = LoadSegment(&coord, 1000, 1, 1);
  std::vector<uint8_t> buf;
  map.Encode(&buf);
  buf[buf.size() / 2] ^= 0xFF;
  ClusterMap out;
  CHECK_CODE(ClusterMap::Decode(Slice(buf), &out), Code::kCorruption);
}

TEST(PlacementSpreadsMirrorsAcrossCells) {
  // With five cells and two replicas, no cell should hold both copies of any
  // partition, and the mirror load should not all fall on one neighbour.
  std::map<size_t, int> mirror_counts;
  for (uint32_t p = 0; p < 100; p++) {
    auto r = PlaceReplicas(p, 5, 2);
    CHECK_EQ(r.size(), size_t(2));
    CHECK_TRUE(r[0] != r[1]);
    mirror_counts[r[1]]++;
  }
  CHECK_TRUE(mirror_counts.size() >= 4);
}

TEST_MAIN("cluster")
