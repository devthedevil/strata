#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "../common/slice.h"
#include "../common/status.h"
#include "../compress/codec.h"
#include "schema.h"

namespace strata {

// Per-column min/max for one compression unit. This is what lets a cell decide
// not to read a column chunk at all: if the predicate cannot be satisfied
// anywhere inside [min, max], the chunk is skipped before any IO is issued.
struct ZoneMap {
  Type type = Type::kInt64;
  int64_t imin = 0, imax = 0;
  double dmin = 0, dmax = 0;
  std::string smin, smax;

  void Encode(std::vector<uint8_t>* o) const;
  bool Decode(Reader* r);
  Value MinValue() const;
  Value MaxValue() const;
};

// Directory entry for one column inside a compression unit. The chunk carries
// its own CRC so that a single-column read can be verified without touching the
// other columns, which is the whole point of storing them separately.
struct ChunkRef {
  Encoding encoding = Encoding::kI64Raw;
  uint32_t offset = 0;   // relative to the start of the payload region
  uint32_t length = 0;
  uint32_t crc = 0;
  ZoneMap zone;
};

// Compression unit: a row group stored column-major.
//
//   [ header 32 bytes ][ directory ][ payload ]
//
// The header and directory are small and read together; payload chunks are then
// read individually, so a scan projecting two of twenty columns transfers two
// twentieths of the payload off the device.
class CompressionUnit {
 public:
  static constexpr uint32_t kMagic = 0x53435531;  // "SCU1"
  static constexpr uint16_t kVersion = 1;
  static constexpr size_t kHeaderSize = 32;

  struct Header {
    uint32_t row_count = 0;
    uint32_t ncols = 0;
    uint32_t dir_bytes = 0;
    uint32_t payload_bytes = 0;
    uint32_t dir_crc = 0;
  };

  // Parses just the fixed header. Callers use payload_bytes/dir_bytes to size
  // the follow-up read.
  static Status ParseHeader(Slice in, Header* out);

  // Parses the directory that follows the header, verifying its CRC.
  static Status ParseDirectory(const Header& h, Slice dir, std::vector<ChunkRef>* out);

  // Decodes one column chunk, verifying its CRC first.
  static Status DecodeChunk(const ChunkRef& ref, Slice chunk, size_t row_count,
                            std::vector<int64_t>* i64,
                            std::vector<double>* f64,
                            std::vector<std::string>* str,
                            Type type);
};

// Accumulates rows and emits an encoded compression unit.
class CompressionUnitBuilder {
 public:
  explicit CompressionUnitBuilder(Schema schema);

  size_t rows() const { return rows_; }
  const Schema& schema() const { return schema_; }

  // One AppendX per column, in schema order, then EndRow(). The builder checks
  // the ordering rather than trusting it, because a mis-ordered append would
  // silently produce a segment whose columns are shuffled.
  Status Append(size_t col, int64_t v);
  Status Append(size_t col, double v);
  Status Append(size_t col, const std::string& v);

  // Serialises the accumulated rows into a complete compression unit and
  // resets the builder.
  std::vector<uint8_t> Finish();

 private:
  Schema schema_;
  size_t rows_ = 0;
  std::vector<std::vector<int64_t>> i64_;
  std::vector<std::vector<double>> f64_;
  std::vector<std::vector<std::string>> str_;
};

}  // namespace strata
