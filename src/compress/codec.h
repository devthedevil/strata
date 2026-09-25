#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "../common/slice.h"
#include "../common/status.h"

namespace strata {

// Column-chunk encodings. The value is persisted in the compression-unit
// header, so these numbers are a format contract and must never be reused.
enum class Encoding : uint8_t {
  kI64Raw   = 1,   // 8 bytes per value
  kI64For   = 2,   // frame of reference: min + bit-packed (v - min)
  kI64Rle   = 3,   // (value, run length) pairs
  kI64Delta = 4,   // first value + frame-of-reference over successive deltas
  kStrRaw   = 10,  // length-prefixed bytes
  kStrDict  = 11,  // dictionary + bit-packed codes
  kF64Raw   = 20,
  kF64Rle   = 21,
};

const char* EncodingName(Encoding e);

// --- bit packing -----------------------------------------------------------
// Values are packed LSB-first at a fixed width. Width 0 is legal and encodes
// "every value is zero after the frame-of-reference subtraction", which is the
// common case for a constant column and costs no payload bytes at all.

int BitWidth(uint64_t max_value);
void BitPack(std::vector<uint8_t>* out, const uint64_t* v, size_t n, int width);
bool BitUnpack(Slice in, uint64_t* v, size_t n, int width);
size_t BitPackedSize(size_t n, int width);

// --- encode ----------------------------------------------------------------
// Each Encode* tries every candidate codec for the type and keeps the smallest
// result. Compression units are small (8192 rows by default) so trying all of
// them costs far less than shipping the wrong one to every scan for the life of
// the segment.

std::vector<uint8_t> EncodeInt64(const std::vector<int64_t>& v, Encoding* chosen);
std::vector<uint8_t> EncodeString(const std::vector<std::string>& v, Encoding* chosen);
std::vector<uint8_t> EncodeDouble(const std::vector<double>& v, Encoding* chosen);

// --- decode ----------------------------------------------------------------
// Every decoder is bounds checked against a truncated or corrupt payload and
// returns kCorruption rather than reading out of bounds.

Status DecodeInt64(Encoding e, Slice in, size_t count, std::vector<int64_t>* out);
Status DecodeString(Encoding e, Slice in, size_t count, std::vector<std::string>* out);
Status DecodeDouble(Encoding e, Slice in, size_t count, std::vector<double>* out);

}  // namespace strata
