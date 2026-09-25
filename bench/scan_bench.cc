// Storage-level benchmark: measures what smart scan actually saves against the
// same data read in block mode, on one cell, with no network in the way.
#include <cstdio>
#include <chrono>

#include "../src/cell/cell.h"
#include "../src/common/logging.h"
#include "../src/cmd/dataset.h"

using namespace strata;

namespace {

double Now() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

struct Row {
  const char* name;
  double secs;
  uint64_t bytes_eligible, bytes_read, bytes_returned, rows_out;
  uint64_t units_total, units_pruned;
  uint64_t cache_hits, cache_misses;
};

void Print(const Row& r) {
  const double eff =
      r.bytes_eligible ? 100.0 * (1.0 - double(r.bytes_returned) / double(r.bytes_eligible))
                       : 0.0;
  printf("%-30s %7.3f %11llu %11llu %11llu %8.1f%% %7llu/%-4llu %5llu/%llu\n", r.name, r.secs,
         (unsigned long long)r.bytes_eligible, (unsigned long long)r.bytes_read,
         (unsigned long long)r.bytes_returned, eff,
         (unsigned long long)r.units_pruned, (unsigned long long)r.units_total,
         (unsigned long long)r.cache_hits,
         (unsigned long long)(r.cache_hits + r.cache_misses));
}

}  // namespace

int main(int argc, char** argv) {
  SetLogLevel(LogLevel::kWarn);
  const uint64_t rows = (argc > 1) ? strtoull(argv[1], nullptr, 10) : 2'000'000;
  const std::string dir = "/tmp/strata_bench";

  Cell::Options o;
  o.data_dir = dir;
  o.cell_id = "bench";
  o.flash_cache_bytes = 256ull << 20;
  std::unique_ptr<Cell> cell;
  Status s = Cell::Open(o, &cell);
  if (!s.ok()) { fprintf(stderr, "open: %s\n", s.ToString().c_str()); return 1; }

  const Schema schema = OrdersSchema();
  cell->DropSegment("bench");
  s = cell->CreateSegment("bench", schema);
  if (!s.ok()) { fprintf(stderr, "create: %s\n", s.ToString().c_str()); return 1; }

  printf("generating %llu rows...\n", (unsigned long long)rows);
  LoadBatch b = GenerateOrders(rows);
  double t0 = Now();
  std::vector<uint64_t> extents;
  s = cell->Load("bench", b, &extents);
  if (!s.ok()) { fprintf(stderr, "load: %s\n", s.ToString().c_str()); return 1; }
  const double load_secs = Now() - t0;

  SegmentMeta meta;
  cell->DescribeSegment("bench", &meta);
  const uint64_t raw = rows * (3 * 8 + 8 + 12 + 8);  // rough uncompressed row width
  printf("loaded %llu rows into %zu extent(s), %llu bytes on disk in %.2f s (%.0f rows/s)\n",
         (unsigned long long)rows, extents.size(), (unsigned long long)meta.Bytes(),
         load_secs, rows / load_secs);
  printf("compression: %.2fx versus %llu bytes of fixed-width rows\n\n",
         meta.Bytes() ? double(raw) / double(meta.Bytes()) : 0.0, (unsigned long long)raw);

  printf("%-30s %7s %11s %11s %11s %9s %12s %11s\n", "query", "secs", "eligible",
         "dev read", "returned", "offload", "pruned", "cache hits");

  auto run = [&](const char* name, ScanRequest req) {
    req.table = "bench";
    req.extents = extents;
    ScanResult res;
    const double a = Now();
    Status st = cell->Scan(req, &res);
    const double dt = Now() - a;
    if (!st.ok()) { printf("%-30s FAILED: %s\n", name, st.ToString().c_str()); return; }
    Print({name, dt, res.stats.bytes_eligible, res.stats.bytes_read,
           res.stats.bytes_returned, res.stats.rows_qualified, res.stats.units_total,
           res.stats.units_pruned, res.stats.cache_hits, res.stats.cache_misses});
  };

  {  // Block mode: every column, every row. The baseline.
    ScanRequest r;
    for (size_t i = 0; i < schema.size(); i++) r.projection.push_back(int(i));
    r.cache = CachePolicy::kNone;
    run("full scan, all columns", std::move(r));
  }
  {  // Column projection alone.
    ScanRequest r;
    r.projection = {0, 5};
    r.cache = CachePolicy::kNone;
    run("projection, 2 of 6 columns", std::move(r));
  }
  {  // Predicate that zone maps can prune.
    ScanRequest r;
    r.projection = {0, 5};
    r.filter = Expr::Cmp(Op::kEq, 3, Value::Str("eu-frankfurt-1"));
    r.cache = CachePolicy::kNone;
    run("filter on clustered column", std::move(r));
  }
  {  // Selective predicate that zone maps cannot prune.
    ScanRequest r;
    r.projection = {0, 5};
    r.filter = Expr::Cmp(Op::kGt, 5, Value::Dbl(9990.0));
    r.cache = CachePolicy::kNone;
    run("selective filter, no pruning", std::move(r));
  }
  {  // Aggregation pushdown: the cell returns a handful of bytes.
    ScanRequest r;
    r.aggregates = {{AggKind::kCount, -1}, {AggKind::kSum, 5}, {AggKind::kAvg, 5}};
    r.cache = CachePolicy::kNone;
    run("aggregate pushdown", std::move(r));
  }
  {  // Aggregation with a prunable predicate: both savings compound.
    ScanRequest r;
    r.aggregates = {{AggKind::kSum, 5}};
    r.filter = Expr::Cmp(Op::kEq, 3, Value::Str("ap-tokyo-1"));
    r.cache = CachePolicy::kNone;
    run("aggregate + pruned filter", std::move(r));
  }
  {  // Warm cache, to show the flash tier doing its job.
    ScanRequest warm;
    warm.projection = {0, 5};
    warm.table = "bench";
    warm.extents = extents;
    ScanResult tmp;
    cell->Scan(warm, &tmp);
    ScanRequest r;
    r.projection = {0, 5};
    run("projection, warm cache", std::move(r));
  }

  printf("\n%s", cell->MetricsText().c_str());
  return 0;
}
