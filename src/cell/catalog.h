#pragma once
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../common/status.h"
#include "../format/schema.h"
#include "../io/extent.h"

namespace strata {

struct ExtentMeta {
  uint64_t id = 0;
  uint64_t rows = 0;
  uint64_t bytes = 0;
  // Bumped every time the extent is written. Incremental backup ships the
  // extents whose version exceeds the one the last backup recorded, which is
  // the whole of the change-tracking mechanism.
  uint64_t version = 0;
};

struct SegmentMeta {
  std::string name;
  Schema schema;
  std::vector<ExtentMeta> extents;
  uint64_t next_extent_id = 0;
  uint64_t version = 0;   // monotonic per segment; the backup watermark

  uint64_t Rows() const {
    uint64_t n = 0;
    for (const auto& e : extents) n += e.rows;
    return n;
  }
  uint64_t Bytes() const {
    uint64_t n = 0;
    for (const auto& e : extents) n += e.bytes;
    return n;
  }
  const ExtentMeta* Find(uint64_t id) const {
    for (const auto& e : extents) {
      if (e.id == id) return &e;
    }
    return nullptr;
  }
};

// Per-cell metadata. Each segment has its own manifest file, written whole and
// published by rename, so a crash during a manifest update leaves the previous
// manifest intact rather than a truncated one.
class Catalog {
 public:
  static constexpr uint32_t kMagic = 0x534d414e;  // "SMAN"

  explicit Catalog(std::string data_dir) : dir_(std::move(data_dir)) {}

  Status Open();

  const std::string& data_dir() const { return dir_; }
  std::string SegmentDir(const std::string& name) const;
  std::string ExtentPath(const std::string& name, uint64_t extent_id) const;

  Status CreateSegment(const std::string& name, const Schema& s);
  Status DropSegment(const std::string& name);
  Status GetSegment(const std::string& name, SegmentMeta* out) const;
  std::vector<std::string> ListSegments() const;

  // Registers a freshly written extent, or updates one that was rewritten.
  Status PutExtent(const std::string& name, const ExtentMeta& e);

  // Allocates the next extent id without publishing anything, so that a failed
  // write never leaves a hole that a later write could reuse.
  Status AllocateExtentId(const std::string& name, uint64_t* id);

 private:
  Status LoadSegment(const std::string& name);
  Status SaveLocked(const SegmentMeta& m);

  mutable std::mutex mu_;
  std::string dir_;
  std::map<std::string, SegmentMeta> segs_;
};

}  // namespace strata
