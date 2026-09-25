#pragma once
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../common/status.h"
#include "../io/file.h"

namespace strata {

// Cache key: one column chunk of one compression unit of one extent.
struct ChunkKey {
  uint64_t extent = 0;
  uint32_t unit = 0;
  uint32_t column = 0;

  bool operator==(const ChunkKey& o) const {
    return extent == o.extent && unit == o.unit && column == o.column;
  }
};

struct ChunkKeyHash {
  size_t operator()(const ChunkKey& k) const {
    uint64_t h = k.extent * 0x9e3779b97f4a7c15ull;
    h ^= (uint64_t(k.unit) << 32) | k.column;
    h *= 0xff51afd7ed558ccdull;
    return size_t(h ^ (h >> 33));
  }
};

// What a reader wants the cache to do with the data it is about to fetch.
//
// kDefault  admit, ordinary priority.
// kNone     do not admit. A large table scan streams once and would evict the
//           entire working set for no benefit, so the planner marks it.
// kKeep     admit with priority; evicted only after every ordinary entry.
enum class CachePolicy : uint8_t { kDefault = 0, kNone = 1, kKeep = 2 };

struct CacheStats {
  std::atomic<uint64_t> dram_hits{0};
  std::atomic<uint64_t> flash_hits{0};
  std::atomic<uint64_t> misses{0};
  std::atomic<uint64_t> admissions{0};
  std::atomic<uint64_t> bypassed{0};
  std::atomic<uint64_t> evictions{0};
  std::atomic<uint64_t> flash_bytes_read{0};
  std::atomic<uint64_t> flash_bytes_written{0};
  std::atomic<uint64_t> corrupt_slabs{0};

  double HitRate() const {
    const uint64_t h = dram_hits + flash_hits;
    const uint64_t t = h + misses;
    return t ? double(h) / double(t) : 0.0;
  }
};

// Two-tier cache in front of the storage device.
//
//   DRAM tier   byte-bounded LRU of decoded-size chunks, no syscalls on a hit.
//   flash tier  a real file divided into fixed slabs, with an in-memory index.
//
// The flash tier is a cache, not storage: its index is rebuilt empty on
// restart, so losing the file loses no data. Every slab carries a checksum and
// its key, so a stale or torn slab is detected and treated as a miss rather
// than returned as data.
class FlashCache {
 public:
  struct Options {
    std::string flash_path;                 // empty disables the flash tier
    uint64_t dram_bytes = 32ull << 20;
    uint64_t flash_bytes = 256ull << 20;
    uint32_t slab_bytes = 64 << 10;         // chunks larger than this bypass
  };

  static Status Open(const Options& o, std::unique_ptr<FlashCache>* out);
  ~FlashCache();

  // Returns true on a hit, filling *out.
  bool Get(const ChunkKey& k, std::vector<uint8_t>* out);

  // Offers data to the cache. Honours the policy and the slab size limit.
  void Put(const ChunkKey& k, const std::vector<uint8_t>& data, CachePolicy policy);

  const CacheStats& stats() const { return stats_; }
  uint64_t dram_used() const;
  uint64_t slabs_used() const;
  uint64_t slabs_total() const { return slab_count_; }
  void Clear();

 private:
  FlashCache() = default;

  struct DramEntry {
    std::vector<uint8_t> data;
    CachePolicy policy = CachePolicy::kDefault;
  };
  struct SlabEntry {
    uint64_t slab = 0;
    uint32_t length = 0;
    CachePolicy policy = CachePolicy::kDefault;
  };

  // Slab header written in front of every cached chunk, so that a slab read
  // back after a restart or a partial write can be validated before use.
  static constexpr uint32_t kSlabMagic = 0x53534c42;  // "SSLB"
  static constexpr size_t kSlabHeader = 32;

  void EvictDramLocked(uint64_t need);
  uint64_t AllocateSlabLocked(CachePolicy policy);

  mutable std::mutex mu_;
  Options opt_;
  File flash_;
  uint64_t slab_count_ = 0;

  // DRAM tier: LRU list plus an index into it.
  std::list<ChunkKey> dram_lru_;                    // front = most recent
  std::unordered_map<ChunkKey, std::pair<DramEntry, std::list<ChunkKey>::iterator>,
                     ChunkKeyHash> dram_;
  uint64_t dram_used_ = 0;

  // Flash tier: slab index plus separate LRU orders for ordinary and kept
  // entries, so that kept entries are only reclaimed once ordinary ones run out.
  std::unordered_map<ChunkKey, SlabEntry, ChunkKeyHash> flash_index_;
  std::list<ChunkKey> flash_lru_;
  std::list<ChunkKey> flash_keep_lru_;
  std::unordered_map<ChunkKey, std::list<ChunkKey>::iterator, ChunkKeyHash> flash_pos_;
  std::vector<uint64_t> free_slabs_;

  CacheStats stats_;
};

}  // namespace strata
