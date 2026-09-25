#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../cache/flash_cache.h"
#include "../scan/scan.h"
#include "catalog.h"

namespace strata {

// Deliberate fault injection points. A storage cell has to behave sanely when
// something unanticipated happens below it, and the only way to know whether it
// does is to cause those things on purpose. Failpoints are compiled in and
// armed at runtime by the operator CLI, so the chaos suite exercises the same
// binary that ships.
enum class Failpoint : int {
  kNone = 0,
  kScanIoError,       // the device fails mid-scan
  kScanCorruption,    // a block reads back with a bad checksum
  kScanSlow,          // the cell answers, but far too late
  kScanCrash,         // the request handler dies
  kRejectAll,         // the cell is up but refusing work
  kCount
};

const char* FailpointName(Failpoint f);
bool ParseFailpoint(const std::string& s, Failpoint* out);

class FailpointTable {
 public:
  // Probability in [0, 1] that the named failure fires on each opportunity.
  void Arm(Failpoint f, double probability);
  void DisarmAll();
  bool ShouldFire(Failpoint f);
  std::string Describe() const;

 private:
  mutable std::mutex mu_;
  double p_[int(Failpoint::kCount)] = {0};
  uint64_t seed_ = 0x243f6a8885a308d3ull;
};

struct CellStats {
  std::atomic<uint64_t> scans{0};
  std::atomic<uint64_t> scan_errors{0};
  std::atomic<uint64_t> rows_scanned{0};
  std::atomic<uint64_t> rows_returned{0};
  std::atomic<uint64_t> bytes_eligible{0};
  std::atomic<uint64_t> bytes_returned{0};
  std::atomic<uint64_t> units_pruned{0};
  std::atomic<uint64_t> loads{0};
  std::atomic<uint64_t> extents_formatted{0};
  std::atomic<uint64_t> format_bytes_not_shipped{0};
  std::atomic<uint64_t> backup_extents_shipped{0};
  std::atomic<uint64_t> backup_extents_skipped{0};
};

// Rows arriving for ingest, column-major.
struct LoadBatch {
  size_t rows = 0;
  std::vector<std::vector<int64_t>> i64;
  std::vector<std::vector<double>> f64;
  std::vector<std::vector<std::string>> str;
};

// One storage cell: a data directory, a cache, and the offload engine.
//
// The cell knows nothing about the cluster. Which extents it owns is decided by
// the coordinator and arrives inside each request, so a cell can be handed any
// subset of its extents at any time, including the subset a failed peer was
// meant to be scanning.
class Cell {
 public:
  struct Options {
    std::string data_dir;
    std::string cell_id = "cell-0";
    uint64_t dram_cache_bytes = 64ull << 20;
    uint64_t flash_cache_bytes = 512ull << 20;
    uint32_t cu_rows = 8192;       // rows per compression unit
    uint64_t extent_bytes = 8ull << 20;  // soft cap before rolling to a new extent
  };

  static Status Open(const Options& o, std::unique_ptr<Cell>* out);

  const std::string& id() const { return opt_.cell_id; }
  Catalog& catalog() { return *catalog_; }
  FlashCache* cache() { return cache_.get(); }
  FailpointTable& failpoints() { return fp_; }
  const CellStats& stats() const { return stats_; }

  Status CreateSegment(const std::string& name, const Schema& s);
  Status DropSegment(const std::string& name);
  Status DescribeSegment(const std::string& name, SegmentMeta* out) const;
  std::vector<std::string> ListSegments() const { return catalog_->ListSegments(); }

  // Ingest. Splits the batch into compression units and extents.
  Status Load(const std::string& segment, const LoadBatch& batch,
              std::vector<uint64_t>* extents_written);

  // Smart file creation. The caller asks for capacity; the cell formats the
  // extents locally. Nothing but the request crosses the interconnect, where a
  // naive client would have shipped every formatted block.
  Status CreateFile(const std::string& segment, uint64_t extent_count,
                    uint64_t rows_hint, uint64_t* bytes_not_shipped,
                    std::vector<uint64_t>* extents);

  // Smart scan.
  Status Scan(const ScanRequest& req, ScanResult* out);

  // Incremental backup: report which extents changed after `since_version`.
  struct BackupPlan {
    uint64_t segment_version = 0;
    std::vector<ExtentMeta> changed;
    uint64_t bytes_changed = 0;
    uint64_t bytes_total = 0;
  };
  Status PlanBackup(const std::string& segment, uint64_t since_version,
                    BackupPlan* out);
  Status ReadExtentRaw(const std::string& segment, uint64_t extent_id,
                       std::vector<uint8_t>* out);

  std::string MetricsText() const;

 private:
  Cell() = default;
  Status OpenExtentReader(const std::string& segment, uint64_t id,
                          std::shared_ptr<ExtentReader>* out);

  Options opt_;
  std::unique_ptr<Catalog> catalog_;
  std::unique_ptr<FlashCache> cache_;
  FailpointTable fp_;
  CellStats stats_;

  // Open extents are shared; a scan holds a shared_ptr so a concurrent reload
  // of the same extent cannot close the file underneath it.
  mutable std::mutex readers_mu_;
  std::unordered_map<std::string, std::shared_ptr<ExtentReader>> readers_;
};

}  // namespace strata
