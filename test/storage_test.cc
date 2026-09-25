#include "../src/cache/flash_cache.h"
#include "../src/io/extent.h"
#include "../src/scan/scan.h"
#include "harness.h"

#include <fcntl.h>
#include <unistd.h>
#include <random>

using namespace strata;

namespace {

std::string TmpDir() {
  static int n = 0;
  std::string d = "/tmp/strata_test_" + std::to_string(getpid()) + "_" + std::to_string(n++);
  EnsureDirectory(d);
  return d;
}

Schema OrdersSchema() {
  Schema s;
  s.Add("order_id", Type::kInt64);
  s.Add("customer_id", Type::kInt64);
  s.Add("region", Type::kString);
  s.Add("status", Type::kString);
  s.Add("amount", Type::kDouble);
  return s;
}

// Writes `units` compression units of `rows_per_unit` rows. Region is chosen so
// that each unit holds exactly one region, which gives the zone maps something
// to prune on.
std::string WriteOrders(const std::string& dir, int units, int rows_per_unit) {
  const char* regions[] = {"ap-tokyo-1", "eu-frankfurt-1", "us-ashburn-1", "us-phoenix-1"};
  const char* statuses[] = {"PENDING", "ACTIVE", "CLOSED"};
  Schema s = OrdersSchema();
  const std::string path = JoinPath(dir, "ext-0.strata");
  ExtentWriter w(path, s);

  int64_t oid = 0;
  for (int u = 0; u < units; u++) {
    CompressionUnitBuilder b(s);
    for (int i = 0; i < rows_per_unit; i++) {
      b.Append(0, oid);
      b.Append(1, int64_t(1000 + (oid % 50)));
      b.Append(2, std::string(regions[u % 4]));
      b.Append(3, std::string(statuses[int(oid) % 3]));
      b.Append(4, double(oid % 997) + 0.5);
      oid++;
    }
    Status st = w.AddCompressionUnit(b.Finish());
    CHECK_TRUE(st.ok());
  }
  CHECK_TRUE(w.Finish().ok());
  return path;
}

std::unique_ptr<ExtentReader> OpenOrders(const std::string& path) {
  std::unique_ptr<ExtentReader> r;
  CHECK_OK(ExtentReader::Open(path, &r));
  return r;
}

}  // namespace

TEST(ExtentRoundTripsEveryRow) {
  std::string dir = TmpDir();
  std::string path = WriteOrders(dir, 4, 1000);
  auto r = OpenOrders(path);
  CHECK_EQ(r->cu_count(), size_t(4));
  CHECK_EQ(r->rows(), uint64_t(4000));
  CHECK_EQ(r->schema().size(), size_t(5));

  ScanRequest req;
  req.projection = {0, 2, 4};
  ScanExecutor ex(nullptr);
  ScanResult res;
  CHECK_OK(ex.ScanExtent(0, *r, req, &res));
  CHECK_EQ(res.rows.rows, size_t(4000));
  CHECK_EQ(res.rows.i64[0][0], int64_t(0));
  CHECK_EQ(res.rows.i64[0][3999], int64_t(3999));
  CHECK_STREQ(res.rows.str[1][0], "ap-tokyo-1");
  CHECK_NEAR(res.rows.f64[2][10], 10.5, 1e-9);
}

TEST(ProjectionEliminatesIoForUnreadColumns) {
  std::string dir = TmpDir();
  std::string path = WriteOrders(dir, 8, 2000);
  auto r = OpenOrders(path);

  ScanExecutor ex(nullptr);

  ScanRequest all;
  for (int c = 0; c < 5; c++) all.projection.push_back(c);
  ScanResult ra;
  CHECK_OK(ex.ScanExtent(0, *r, all, &ra));

  ScanRequest one;
  one.projection = {0};
  ScanResult ro;
  CHECK_OK(ex.ScanExtent(0, *r, one, &ro));

  // Reading one of five columns must read materially fewer bytes off the
  // device. This is IO elimination, and it is the reason the format is
  // column-major inside the unit.
  CHECK_TRUE(ro.stats.bytes_read < ra.stats.bytes_read / 2);
  CHECK_EQ(ro.rows.rows, ra.rows.rows);
}

TEST(ZoneMapsPruneUnitsThatCannotMatch) {
  std::string dir = TmpDir();
  std::string path = WriteOrders(dir, 8, 2000);
  auto r = OpenOrders(path);

  ScanRequest req;
  req.projection = {0};
  req.filter = Expr::Cmp(Op::kEq, 2, Value::Str("us-ashburn-1"));

  ScanExecutor ex(nullptr);
  ScanResult res;
  CHECK_OK(ex.ScanExtent(0, *r, req, &res));

  // Each unit holds exactly one region, so six of eight units cannot match and
  // must be skipped without reading their payload at all.
  CHECK_EQ(res.stats.units_total, uint64_t(8));
  CHECK_EQ(res.stats.units_pruned, uint64_t(6));
  CHECK_EQ(res.rows.rows, size_t(4000));
  CHECK_EQ(res.stats.rows_scanned, uint64_t(4000));
}

TEST(PruningNeverDropsQualifyingRows) {
  // A pruner is allowed to be conservative but never optimistic. Compare the
  // pruned scan against a brute-force count over every row.
  std::string dir = TmpDir();
  std::string path = WriteOrders(dir, 6, 1500);
  auto r = OpenOrders(path);
  ScanExecutor ex(nullptr);

  struct Case { const char* name; std::unique_ptr<Expr> e; };
  std::vector<std::pair<std::string, std::unique_ptr<Expr>>> cases;
  cases.emplace_back("id>5000", Expr::Cmp(Op::kGt, 0, Value::Int(5000)));
  cases.emplace_back("id<=100", Expr::Cmp(Op::kLe, 0, Value::Int(100)));
  cases.emplace_back("region!=eu", Expr::Cmp(Op::kNe, 2, Value::Str("eu-frankfurt-1")));
  cases.emplace_back("status=ACTIVE", Expr::Cmp(Op::kEq, 3, Value::Str("ACTIVE")));
  cases.emplace_back("amount>=900", Expr::Cmp(Op::kGe, 4, Value::Dbl(900.0)));
  cases.emplace_back("prefix us-", Expr::Prefix(2, "us-"));
  {
    std::vector<std::unique_ptr<Expr>> kids;
    kids.push_back(Expr::Cmp(Op::kGt, 0, Value::Int(2000)));
    kids.push_back(Expr::Cmp(Op::kEq, 2, Value::Str("us-phoenix-1")));
    cases.emplace_back("and", Expr::And(std::move(kids)));
  }
  {
    std::vector<Value> in{Value::Str("PENDING"), Value::Str("CLOSED")};
    cases.emplace_back("in", Expr::In(3, std::move(in)));
  }

  for (auto& c : cases) {
    ScanRequest pruned;
    pruned.projection = {0};
    pruned.filter = std::move(c.second);
    ScanResult rp;
    CHECK_OK(ex.ScanExtent(0, *r, pruned, &rp));

    // Recompute by reading every row with no filter, then applying the same
    // predicate in the test itself.
    ScanRequest full;
    full.projection = {0, 2, 3, 4};
    ScanResult rf;
    CHECK_OK(ex.ScanExtent(0, *r, full, &rf));

    size_t expect = 0;
    for (size_t i = 0; i < rf.rows.rows; i++) {
      const int64_t id = rf.rows.i64[0][i];
      const std::string& region = rf.rows.str[1][i];
      const std::string& status = rf.rows.str[2][i];
      const double amt = rf.rows.f64[3][i];
      bool m = false;
      if (c.first == "id>5000") m = id > 5000;
      else if (c.first == "id<=100") m = id <= 100;
      else if (c.first == "region!=eu") m = region != "eu-frankfurt-1";
      else if (c.first == "status=ACTIVE") m = status == "ACTIVE";
      else if (c.first == "amount>=900") m = amt >= 900.0;
      else if (c.first == "prefix us-") m = region.rfind("us-", 0) == 0;
      else if (c.first == "and") m = id > 2000 && region == "us-phoenix-1";
      else if (c.first == "in") m = (status == "PENDING" || status == "CLOSED");
      if (m) expect++;
    }
    if (rp.rows.rows != expect) {
      ::stest::Fail(__FILE__, __LINE__,
                    "predicate " + c.first + " returned " + std::to_string(rp.rows.rows) +
                        " rows, brute force says " + std::to_string(expect));
    }
  }
}

TEST(AggregatePushdownMatchesBruteForce) {
  std::string dir = TmpDir();
  std::string path = WriteOrders(dir, 4, 1000);
  auto r = OpenOrders(path);
  ScanExecutor ex(nullptr);

  ScanRequest agg;
  agg.filter = Expr::Cmp(Op::kEq, 3, Value::Str("ACTIVE"));
  agg.aggregates = {
      {AggKind::kCount, -1}, {AggKind::kSum, 4}, {AggKind::kMin, 4},
      {AggKind::kMax, 4},    {AggKind::kAvg, 4},
  };
  ScanResult ra;
  CHECK_OK(ex.ScanExtent(0, *r, agg, &ra));

  ScanRequest full;
  full.projection = {3, 4};
  ScanResult rf;
  CHECK_OK(ex.ScanExtent(0, *r, full, &rf));

  uint64_t n = 0;
  double sum = 0, mn = 1e300, mx = -1e300;
  for (size_t i = 0; i < rf.rows.rows; i++) {
    if (rf.rows.str[0][i] != "ACTIVE") continue;
    const double a = rf.rows.f64[1][i];
    n++; sum += a; mn = std::min(mn, a); mx = std::max(mx, a);
  }

  CHECK_EQ(ra.aggregates[0].Final().i, int64_t(n));
  CHECK_NEAR(ra.aggregates[1].Final().d, sum, 1e-6);
  CHECK_NEAR(ra.aggregates[2].Final().d, mn, 1e-9);
  CHECK_NEAR(ra.aggregates[3].Final().d, mx, 1e-9);
  CHECK_NEAR(ra.aggregates[4].Final().d, sum / double(n), 1e-9);

  // An aggregate ships a handful of bytes instead of the whole column.
  CHECK_TRUE(ra.stats.bytes_returned < 1024);
  CHECK_TRUE(ra.stats.OffloadEfficiency() > 0.99);
}

TEST(AggregatePartialsMergeAssociatively) {
  AggPartial a, b, c;
  a.kind = b.kind = c.kind = AggKind::kSum;
  for (int i = 0; i < 10; i++) a.Accumulate(Value::Int(i));
  for (int i = 10; i < 20; i++) b.Accumulate(Value::Int(i));
  for (int i = 20; i < 30; i++) c.Accumulate(Value::Int(i));

  AggPartial left; left.kind = AggKind::kSum;
  left.Merge(a); left.Merge(b); left.Merge(c);

  AggPartial right; right.kind = AggKind::kSum;
  right.Merge(c); right.Merge(b); right.Merge(a);

  CHECK_EQ(left.Final().i, int64_t(435));
  CHECK_EQ(right.Final().i, left.Final().i);
  CHECK_EQ(left.count, right.count);
}

TEST(LimitStopsTheScanEarly) {
  std::string dir = TmpDir();
  std::string path = WriteOrders(dir, 10, 2000);
  auto r = OpenOrders(path);
  ScanExecutor ex(nullptr);

  ScanRequest req;
  req.projection = {0};
  req.limit = 5;
  ScanResult res;
  CHECK_OK(ex.ScanExtent(0, *r, req, &res));
  CHECK_EQ(res.rows.rows, size_t(5));
  // Only the first unit should have been touched.
  CHECK_EQ(res.stats.units_total, uint64_t(1));
}

TEST(CorruptedChunkIsDetectedNotReturned) {
  std::string dir = TmpDir();
  std::string path = WriteOrders(dir, 2, 500);

  // Flip a byte inside the payload region of the first compression unit.
  {
    auto r = OpenOrders(path);
    CompressionUnit::Header h;
    std::vector<ChunkRef> refs;
    CHECK_OK(r->ReadDirectory(0, &h, &refs));
    const uint64_t payload_base = r->entry(0).offset + r->entry(0).dir_bytes;
    const uint64_t target = payload_base + refs[0].offset + refs[0].length / 2;

    int fd = ::open(path.c_str(), O_RDWR);
    CHECK_TRUE(fd >= 0);
    uint8_t b;
    CHECK_TRUE(::pread(fd, &b, 1, off_t(target)) == 1);
    b ^= 0x40;
    CHECK_TRUE(::pwrite(fd, &b, 1, off_t(target)) == 1);
    ::close(fd);
  }

  auto r = OpenOrders(path);
  ScanRequest req;
  req.projection = {0};
  ScanExecutor ex(nullptr);
  ScanResult res;
  Status s = ex.ScanExtent(0, *r, req, &res);
  CHECK_CODE(s, Code::kCorruption);
  CHECK_FALSE(s.retryable());  // retrying the same replica would loop forever
}

TEST(CorruptedIndexIsDetectedAtOpen) {
  std::string dir = TmpDir();
  std::string path = WriteOrders(dir, 2, 100);
  uint64_t size = 0;
  {
    File f;
    CHECK_OK(File::OpenRead(path, &f));
    CHECK_OK(f.Size(&size));
  }
  int fd = ::open(path.c_str(), O_RDWR);
  CHECK_TRUE(fd >= 0);
  uint8_t b = 0xAA;
  // Corrupt a byte inside the index region, just before the footer.
  CHECK_TRUE(::pwrite(fd, &b, 1, off_t(size - ExtentWriter::kFooterSize - 4)) == 1);
  ::close(fd);

  std::unique_ptr<ExtentReader> r;
  CHECK_CODE(ExtentReader::Open(path, &r), Code::kCorruption);
}

TEST(CacheServesRepeatScansAndRespectsBypass) {
  std::string dir = TmpDir();
  std::string path = WriteOrders(dir, 4, 1000);
  auto r = OpenOrders(path);

  FlashCache::Options o;
  o.flash_path = JoinPath(dir, "flash.cache");
  o.dram_bytes = 1 << 20;
  o.flash_bytes = 8 << 20;
  std::unique_ptr<FlashCache> cache;
  CHECK_OK(FlashCache::Open(o, &cache));

  ScanExecutor ex(cache.get());
  ScanRequest req;
  req.projection = {0, 4};

  ScanResult first;
  CHECK_OK(ex.ScanExtent(0, *r, req, &first));
  CHECK_EQ(first.stats.cache_hits, uint64_t(0));

  ScanResult second;
  CHECK_OK(ex.ScanExtent(0, *r, req, &second));
  CHECK_TRUE(second.stats.cache_hits > 0);
  CHECK_EQ(second.rows.rows, first.rows.rows);

  // A scan marked as non-cacheable must not displace what is already there.
  cache->Clear();
  const uint64_t admissions_before = cache->stats().admissions.load();
  ScanRequest streaming;
  streaming.projection = {0, 4};
  streaming.cache = CachePolicy::kNone;
  ScanResult third;
  CHECK_OK(ex.ScanExtent(0, *r, streaming, &third));
  CHECK_EQ(cache->stats().admissions.load(), admissions_before);
  CHECK_TRUE(cache->stats().bypassed.load() > 0);
}

TEST(CacheReturnsMissRatherThanStaleDataAfterClear) {
  std::string dir = TmpDir();
  FlashCache::Options o;
  o.flash_path = JoinPath(dir, "flash.cache");
  o.dram_bytes = 1024;
  o.flash_bytes = 1 << 20;
  std::unique_ptr<FlashCache> cache;
  CHECK_OK(FlashCache::Open(o, &cache));

  ChunkKey k{7, 1, 2};
  std::vector<uint8_t> data(4096, 0xAB);
  cache->Put(k, data, CachePolicy::kDefault);

  std::vector<uint8_t> got;
  CHECK_TRUE(cache->Get(k, &got));
  CHECK_TRUE(got == data);

  cache->Clear();
  CHECK_FALSE(cache->Get(k, &got));
}

TEST(KeptEntriesOutliveOrdinaryOnesUnderPressure) {
  std::string dir = TmpDir();
  FlashCache::Options o;
  o.flash_path = JoinPath(dir, "flash.cache");
  o.dram_bytes = 1;          // force everything past DRAM into the flash tier
  o.slab_bytes = 8 << 10;
  o.flash_bytes = 8 * (8 << 10);   // exactly eight slabs
  std::unique_ptr<FlashCache> cache;
  CHECK_OK(FlashCache::Open(o, &cache));

  std::vector<uint8_t> data(4096, 1);
  ChunkKey keep{999, 0, 0};
  cache->Put(keep, data, CachePolicy::kKeep);
  for (uint32_t i = 0; i < 32; i++) {
    cache->Put(ChunkKey{1, i, 0}, data, CachePolicy::kDefault);
  }
  std::vector<uint8_t> got;
  CHECK_TRUE(cache->Get(keep, &got));
}

TEST_MAIN("storage")
