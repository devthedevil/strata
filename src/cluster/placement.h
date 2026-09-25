#pragma once
#include <string>
#include <vector>

#include "../common/status.h"
#include "../format/schema.h"

namespace strata {

// Where one replica of a partition lives: a cell, and the extents on that cell
// that hold the partition's rows.
struct Replica {
  std::string cell_id;
  std::vector<uint64_t> extents;
};

// A partition is the unit of scan scheduling and of failover. Partitions are
// disjoint in rows, which is what makes re-driving one at a different replica
// safe: it contributes its rows exactly once regardless of how many times the
// coordinator has to ask for them.
struct Partition {
  uint32_t id = 0;
  std::vector<Replica> replicas;  // replicas[0] is the preferred copy
};

// The coordinator's view of a distributed segment. Persisted so that a later
// invocation of the client can scan a segment it did not load.
struct ClusterMap {
  std::string segment;
  Schema schema;
  std::vector<Partition> partitions;

  uint64_t TotalExtents() const {
    uint64_t n = 0;
    for (const auto& p : partitions) {
      if (!p.replicas.empty()) n += p.replicas[0].extents.size();
    }
    return n;
  }
  size_t ReplicationFactor() const {
    size_t m = 0;
    for (const auto& p : partitions) m = std::max(m, p.replicas.size());
    return m;
  }

  void Encode(std::vector<uint8_t>* o) const;
  static Status Decode(Slice in, ClusterMap* out);
  Status Save(const std::string& path) const;
  static Status Load(const std::string& path, ClusterMap* out);
};

// Deterministic replica placement. Replica k of partition p goes to
// cell[(p + k * stride) % n], with a stride coprime to n wherever possible so
// that the mirrors of one cell's partitions are spread across the others
// instead of all landing on its neighbour. That matters when a cell dies: the
// recovery load is shared rather than doubling one peer's work.
std::vector<size_t> PlaceReplicas(uint32_t partition, size_t cells, size_t replication);

}  // namespace strata
