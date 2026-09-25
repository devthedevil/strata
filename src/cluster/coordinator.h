#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../net/transport.h"
#include "../scan/scan.h"
#include "placement.h"

namespace strata {

struct CellEndpoint {
  std::string id;
  std::string endpoint;   // host:port
};

// Health of one cell, as observed by this coordinator. Cells are not asked
// whether they are healthy; a cell that has just failed a request is rarely a
// reliable witness about itself.
class Membership {
 public:
  enum class Health { kUp, kSuspect, kDown };

  explicit Membership(std::vector<CellEndpoint> cells);

  const std::vector<CellEndpoint>& cells() const { return cells_; }
  const CellEndpoint* Find(const std::string& id) const;

  void RecordSuccess(const std::string& id);
  void RecordFailure(const std::string& id);
  Health HealthOf(const std::string& id) const;
  bool Usable(const std::string& id) const;
  std::string Describe() const;

 private:
  struct State {
    int consecutive_failures = 0;
    uint64_t successes = 0;
    uint64_t failures = 0;
  };
  mutable std::mutex mu_;
  std::vector<CellEndpoint> cells_;
  std::map<std::string, State> state_;
};

struct CoordStats {
  uint64_t cell_requests = 0;
  uint64_t cell_failures = 0;
  uint64_t partitions_failed_over = 0;
  uint64_t attempts = 0;
  std::vector<std::string> failed_cells;
};

// Fans a scan out across the cells that hold a segment, merges the partials,
// and re-drives any partition whose cell failed at that partition's mirror.
class Coordinator {
 public:
  struct Options {
    int timeout_ms = 5000;
    int max_attempts = 4;      // one per replica, plus a retry of the preferred
    bool parallel = true;
  };

  Coordinator(std::vector<CellEndpoint> cells, Options o);

  Membership& membership() { return members_; }

  // Creates the segment on every cell. A cell that already has it is not an
  // error; the operation is idempotent so a partially applied create can be
  // repeated.
  Status CreateSegment(const std::string& segment, const Schema& s);

  // Splits the batch into `partitions` pieces and writes each to `replication`
  // cells, returning the resulting map.
  Status Load(const std::string& segment, const Schema& s, const LoadBatch& batch,
              uint32_t partitions, uint32_t replication, ClusterMap* out);

  // Runs one distributed scan. `req.extents` is ignored and filled in per cell.
  Status Scan(const ClusterMap& map, const ScanRequest& req, ScanResult* out,
              CoordStats* cstats);

  Status PingAll(std::map<std::string, Status>* out);

 private:
  struct CellTask {
    std::string cell_id;
    std::vector<uint64_t> extents;
    std::vector<uint32_t> partitions;
  };

  Status CallCell(const std::string& cell_id, MsgType type,
                  const std::vector<uint8_t>& req, std::vector<uint8_t>* reply);

  Membership members_;
  Options opt_;
};

// Merges a per-cell result into the accumulating query result. Aggregate
// partials merge associatively and row blocks concatenate, so the order in
// which cells reply does not change the answer.
void MergeScanResult(ScanResult* into, const ScanResult& part);

}  // namespace strata
