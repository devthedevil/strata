#pragma once
#include <memory>
#include <string>
#include <vector>

#include "../cache/flash_cache.h"
#include "../format/schema.h"
#include "../io/extent.h"
#include "expr.h"

namespace strata {

enum class AggKind : uint8_t { kCount = 1, kSum = 2, kMin = 3, kMax = 4, kAvg = 5 };
const char* AggName(AggKind k);

struct Aggregate {
  AggKind kind = AggKind::kCount;
  int column = -1;  // -1 means COUNT(*)
  std::string ToString(const Schema& s) const;
};

// Partial aggregate state produced by one cell. The coordinator merges partials
// from every cell; the merge is associative and commutative, so cells may
// finish in any order and a re-driven extent can be discarded without affecting
// the result.
struct AggPartial {
  AggKind kind = AggKind::kCount;
  uint64_t count = 0;    // rows contributing; also the denominator for AVG
  bool has_acc = false;
  Value acc;             // running sum, min or max

  void Accumulate(const Value& v);
  void Merge(const AggPartial& o);
  Value Final() const;
  void Encode(std::vector<uint8_t>* o) const;
  bool Decode(Reader* r);
};

struct ScanStats {
  uint64_t units_total = 0;
  uint64_t units_pruned = 0;       // skipped entirely on zone maps
  uint64_t rows_scanned = 0;
  uint64_t rows_qualified = 0;
  uint64_t bytes_eligible = 0;     // what a block-mode read would have shipped
  uint64_t bytes_read = 0;         // fetched from device or cache
  uint64_t bytes_returned = 0;     // actually shipped to the client
  uint64_t cache_hits = 0;
  uint64_t cache_misses = 0;

  void Merge(const ScanStats& o);

  // The fraction of the block-mode byte count that never had to cross the
  // storage interconnect.
  //
  // This is deliberately not clamped at zero. bytes_eligible counts compressed
  // blocks, which is what a block-mode read would have shipped; bytes_returned
  // counts the decoded rows that smart scan actually ships. A non-selective
  // scan that projects every column therefore comes out negative, because
  // hybrid columnar compression makes the raw blocks smaller than the rows
  // inside them. That is a true statement about the workload and the planner
  // needs to see it: those are exactly the queries that should run in block
  // mode instead. Hiding it behind a max(0, ...) would train the planner to
  // offload work that costs more than it saves.
  double OffloadEfficiency() const {
    if (bytes_eligible == 0) return 0.0;
    return 1.0 - double(bytes_returned) / double(bytes_eligible);
  }

  // True when offloading this scan shipped less than reading the blocks would
  // have. The Java planner uses the same comparison ahead of time on estimates.
  bool OffloadPaidOff() const { return bytes_returned < bytes_eligible; }
  void Encode(std::vector<uint8_t>* o) const;
  bool Decode(Reader* r);
};

struct ScanRequest {
  std::string table;
  std::vector<int> projection;               // column indices, in output order
  std::unique_ptr<Expr> filter;              // null means no filter
  std::vector<Aggregate> aggregates;         // non-empty means aggregate here
  std::vector<uint64_t> extents;             // the extents this cell must scan
  uint64_t limit = 0;                        // 0 means unlimited
  CachePolicy cache = CachePolicy::kDefault;
  std::string request_id;

  Status Validate(const Schema& s) const;
};

// Column-major result block.
struct ColumnarResult {
  Schema schema;                             // the projected schema
  size_t rows = 0;
  std::vector<std::vector<int64_t>> i64;
  std::vector<std::vector<double>> f64;
  std::vector<std::vector<std::string>> str;

  void Init(const Schema& s);
  size_t EstimateBytes() const;

  // Drops all but the first n rows. A distributed LIMIT has to be re-applied
  // after the merge: each cell honours the limit over its own extents, so the
  // union can hold up to limit rows per cell.
  void Truncate(size_t n);
};

struct ScanResult {
  ColumnarResult rows;
  std::vector<AggPartial> aggregates;
  ScanStats stats;
  std::vector<uint64_t> extents_completed;   // for idempotent retry accounting
};

// Executes a scan against one extent at a time. Per-extent granularity is what
// makes retry safe: an extent either contributes its rows exactly once or not
// at all, so the coordinator can re-drive a failed extent at a mirror without
// risking a double count.
class ScanExecutor {
 public:
  explicit ScanExecutor(FlashCache* cache) : cache_(cache) {}

  Status ScanExtent(uint64_t extent_id, const ExtentReader& reader,
                    const ScanRequest& req, ScanResult* acc);

 private:
  Status LoadColumn(uint64_t extent_id, size_t cu, const ExtentReader& reader,
                    const ChunkRef& ref, size_t col, Type type, size_t rows,
                    CachePolicy policy, Batch* batch, ScanStats* stats);

  FlashCache* cache_;
};

}  // namespace strata
