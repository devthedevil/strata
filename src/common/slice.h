#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace strata {

// Non-owning view of bytes. Used everywhere on the read path so that decoding
// a column chunk out of a page-cache buffer copies nothing.
struct Slice {
  const uint8_t* data = nullptr;
  size_t size = 0;

  Slice() = default;
  Slice(const uint8_t* d, size_t n) : data(d), size(n) {}
  explicit Slice(const std::vector<uint8_t>& v) : data(v.data()), size(v.size()) {}
  explicit Slice(const std::string& s)
      : data(reinterpret_cast<const uint8_t*>(s.data())), size(s.size()) {}

  bool empty() const { return size == 0; }
  uint8_t operator[](size_t i) const { return data[i]; }
  Slice subspan(size_t off, size_t n) const { return {data + off, n}; }
  std::string ToString() const {
    return std::string(reinterpret_cast<const char*>(data), size);
  }
};

// Little-endian fixed-width appenders. The wire format and the on-disk format
// are both little-endian so that no byte swapping happens on x86 or ARM.
inline void PutU8(std::vector<uint8_t>* o, uint8_t v) { o->push_back(v); }

inline void PutU16(std::vector<uint8_t>* o, uint16_t v) {
  o->push_back(uint8_t(v)); o->push_back(uint8_t(v >> 8));
}

inline void PutU32(std::vector<uint8_t>* o, uint32_t v) {
  for (int i = 0; i < 4; i++) o->push_back(uint8_t(v >> (8 * i)));
}

inline void PutU64(std::vector<uint8_t>* o, uint64_t v) {
  for (int i = 0; i < 8; i++) o->push_back(uint8_t(v >> (8 * i)));
}

inline void PutI64(std::vector<uint8_t>* o, int64_t v) { PutU64(o, uint64_t(v)); }

inline void PutDouble(std::vector<uint8_t>* o, double v) {
  uint64_t b; std::memcpy(&b, &v, 8); PutU64(o, b);
}

inline void PutBytes(std::vector<uint8_t>* o, const void* p, size_t n) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  o->insert(o->end(), b, b + n);
}

inline void PutString(std::vector<uint8_t>* o, const std::string& s) {
  PutU32(o, uint32_t(s.size()));
  PutBytes(o, s.data(), s.size());
}

// Bounds-checked reader. Every Get* returns false rather than reading past the
// end, because these functions parse bytes that arrived from the network and
// from disk, and neither source is trusted to be well formed.
class Reader {
 public:
  explicit Reader(Slice s) : s_(s) {}
  Reader(const uint8_t* d, size_t n) : s_(d, n) {}

  size_t remaining() const { return s_.size - pos_; }
  size_t pos() const { return pos_; }
  bool bad() const { return bad_; }
  void Skip(size_t n) { if (Ensure(n)) pos_ += n; }

  bool GetU8(uint8_t* v) {
    if (!Ensure(1)) return false;
    *v = s_.data[pos_++]; return true;
  }
  bool GetU16(uint16_t* v) {
    if (!Ensure(2)) return false;
    *v = uint16_t(s_.data[pos_]) | uint16_t(s_.data[pos_ + 1]) << 8;
    pos_ += 2; return true;
  }
  bool GetU32(uint32_t* v) {
    if (!Ensure(4)) return false;
    uint32_t r = 0;
    for (int i = 0; i < 4; i++) r |= uint32_t(s_.data[pos_ + i]) << (8 * i);
    pos_ += 4; *v = r; return true;
  }
  bool GetU64(uint64_t* v) {
    if (!Ensure(8)) return false;
    uint64_t r = 0;
    for (int i = 0; i < 8; i++) r |= uint64_t(s_.data[pos_ + i]) << (8 * i);
    pos_ += 8; *v = r; return true;
  }
  bool GetI64(int64_t* v) {
    uint64_t u; if (!GetU64(&u)) return false;
    *v = int64_t(u); return true;
  }
  bool GetDouble(double* v) {
    uint64_t u; if (!GetU64(&u)) return false;
    std::memcpy(v, &u, 8); return true;
  }
  bool GetBytes(size_t n, Slice* out) {
    if (!Ensure(n)) return false;
    *out = Slice(s_.data + pos_, n); pos_ += n; return true;
  }
  bool GetString(std::string* out) {
    uint32_t n; if (!GetU32(&n)) return false;
    Slice b; if (!GetBytes(n, &b)) return false;
    *out = b.ToString(); return true;
  }

 private:
  bool Ensure(size_t n) {
    if (bad_ || pos_ + n > s_.size) { bad_ = true; return false; }
    return true;
  }
  Slice s_;
  size_t pos_ = 0;
  bool bad_ = false;
};

}  // namespace strata
