#pragma once
#include <memory>
#include <string>
#include <vector>

#include "../format/cu.h"
#include "../format/schema.h"
#include "file.h"

namespace strata {

// An extent is the unit of storage allocation, replication and recovery. It
// holds a sequence of compression units plus a trailing index:
//
//   [ CU 0 ][ CU 1 ] ... [ CU n-1 ][ index ][ footer 32 bytes ]
//
// The footer is at a fixed offset from the end, so opening an extent costs one
// small read regardless of its size.
struct ExtentEntry {
  uint64_t offset = 0;     // byte offset of the compression unit
  uint32_t length = 0;     // total bytes of the compression unit
  uint32_t rows = 0;
  uint32_t dir_bytes = 0;  // header + directory prefix, for the first read
};

class ExtentWriter {
 public:
  static constexpr uint32_t kFooterMagic = 0x53585431;  // "SXT1"
  static constexpr size_t kFooterSize = 32;

  // Buffers the extent in memory and publishes it atomically on Finish. An
  // extent is bounded (64 MiB by default) so this is a known, small cost, and
  // it means a crash never leaves a partially indexed extent behind.
  ExtentWriter(std::string path, Schema schema);

  const Schema& schema() const { return schema_; }
  uint64_t rows() const { return rows_; }
  size_t cu_count() const { return index_.size(); }
  uint64_t bytes() const { return body_.size(); }

  Status AddCompressionUnit(const std::vector<uint8_t>& cu);
  Status Finish();

 private:
  std::string path_;
  Schema schema_;
  std::vector<uint8_t> body_;
  std::vector<ExtentEntry> index_;
  uint64_t rows_ = 0;
};

// Read side of an extent. Reads are column-granular on purpose: the scan asks
// for the header and directory of a compression unit, prunes with the zone
// maps, and only then reads the chunks of the columns it still needs.
class ExtentReader {
 public:
  static Status Open(const std::string& path, std::unique_ptr<ExtentReader>* out);

  const Schema& schema() const { return schema_; }
  size_t cu_count() const { return index_.size(); }
  uint64_t rows() const { return rows_; }
  const ExtentEntry& entry(size_t i) const { return index_[i]; }
  const std::string& path() const { return path_; }

  // One read covering the fixed header plus the directory.
  Status ReadDirectory(size_t cu, CompressionUnit::Header* h,
                       std::vector<ChunkRef>* refs) const;

  // One read covering exactly one column chunk.
  Status ReadChunk(size_t cu, const ChunkRef& ref, std::vector<uint8_t>* out) const;

  // Whole compression unit, used by backup and by the block-mode fallback path.
  Status ReadRaw(size_t cu, std::vector<uint8_t>* out) const;

 private:
  std::string path_;
  File file_;
  Schema schema_;
  std::vector<ExtentEntry> index_;
  uint64_t rows_ = 0;
};

}  // namespace strata
