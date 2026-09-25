#include "codec.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace strata {

const char* EncodingName(Encoding e) {
  switch (e) {
    case Encoding::kI64Raw: return "i64.raw";
    case Encoding::kI64For: return "i64.for";
    case Encoding::kI64Rle: return "i64.rle";
    case Encoding::kI64Delta: return "i64.delta";
    case Encoding::kStrRaw: return "str.raw";
    case Encoding::kStrDict: return "str.dict";
    case Encoding::kF64Raw: return "f64.raw";
    case Encoding::kF64Rle: return "f64.rle";
  }
  return "unknown";
}

// ---------------------------------------------------------------- bit packing

int BitWidth(uint64_t max_value) {
  if (max_value == 0) return 0;
  return 64 - __builtin_clzll(max_value);
}

size_t BitPackedSize(size_t n, int width) {
  return (n * size_t(width) + 7) / 8;
}

void BitPack(std::vector<uint8_t>* out, const uint64_t* v, size_t n, int width) {
  if (width == 0 || n == 0) return;  // width 0 means every value is zero
  const size_t base = out->size();
  out->resize(base + BitPackedSize(n, width), 0);
  uint8_t* p = out->data() + base;

  size_t bitpos = 0;
  for (size_t i = 0; i < n; i++) {
    uint64_t val = (width == 64) ? v[i] : (v[i] & ((1ull << width) - 1));
    int left = width;
    size_t bp = bitpos;
    while (left > 0) {
      const int off = int(bp & 7);
      const int take = std::min(8 - off, left);
      p[bp >> 3] |= uint8_t((val & ((1u << take) - 1)) << off);
      val >>= take;
      left -= take;
      bp += size_t(take);
    }
    bitpos += size_t(width);
  }
}

bool BitUnpack(Slice in, uint64_t* v, size_t n, int width) {
  if (width == 0) { std::fill(v, v + n, 0ull); return true; }
  if (in.size < BitPackedSize(n, width)) return false;

  size_t bitpos = 0;
  for (size_t i = 0; i < n; i++) {
    uint64_t val = 0;
    int got = 0;
    size_t bp = bitpos;
    while (got < width) {
      const int off = int(bp & 7);
      const int take = std::min(8 - off, width - got);
      const uint8_t chunk = uint8_t((in.data[bp >> 3] >> off) & ((1u << take) - 1));
      val |= uint64_t(chunk) << got;
      got += take;
      bp += size_t(take);
    }
    v[i] = val;
    bitpos += size_t(width);
  }
  return true;
}

// ------------------------------------------------------------------- int64

namespace {

// Zig-zag maps signed deltas onto unsigned so that a small negative delta packs
// into a few bits instead of sixty-four.
inline uint64_t ZigZag(int64_t v) { return (uint64_t(v) << 1) ^ uint64_t(v >> 63); }
inline int64_t UnZigZag(uint64_t v) { return int64_t(v >> 1) ^ -int64_t(v & 1); }

std::vector<uint8_t> EncI64Raw(const std::vector<int64_t>& v) {
  std::vector<uint8_t> o;
  o.reserve(v.size() * 8);
  for (int64_t x : v) PutI64(&o, x);
  return o;
}

std::vector<uint8_t> EncI64For(const std::vector<int64_t>& v) {
  int64_t mn = *std::min_element(v.begin(), v.end());
  uint64_t range = 0;
  for (int64_t x : v) range = std::max(range, uint64_t(x) - uint64_t(mn));
  int w = BitWidth(range);
  std::vector<uint8_t> o;
  PutI64(&o, mn);
  PutU8(&o, uint8_t(w));
  std::vector<uint64_t> tmp(v.size());
  for (size_t i = 0; i < v.size(); i++) tmp[i] = uint64_t(v[i]) - uint64_t(mn);
  BitPack(&o, tmp.data(), tmp.size(), w);
  return o;
}

std::vector<uint8_t> EncI64Rle(const std::vector<int64_t>& v) {
  std::vector<uint8_t> o;
  size_t i = 0;
  uint32_t runs = 0;
  std::vector<uint8_t> body;
  while (i < v.size()) {
    size_t j = i + 1;
    while (j < v.size() && v[j] == v[i]) j++;
    PutI64(&body, v[i]);
    PutU32(&body, uint32_t(j - i));
    runs++;
    i = j;
  }
  PutU32(&o, runs);
  o.insert(o.end(), body.begin(), body.end());
  return o;
}

std::vector<uint8_t> EncI64Delta(const std::vector<int64_t>& v) {
  std::vector<uint8_t> o;
  PutI64(&o, v[0]);
  std::vector<uint64_t> d(v.size() - 1);
  uint64_t mx = 0;
  for (size_t i = 1; i < v.size(); i++) {
    // Wrapping subtraction is intentional and symmetric with the decoder.
    d[i - 1] = ZigZag(int64_t(uint64_t(v[i]) - uint64_t(v[i - 1])));
    mx = std::max(mx, d[i - 1]);
  }
  int w = BitWidth(mx);
  PutU8(&o, uint8_t(w));
  BitPack(&o, d.data(), d.size(), w);
  return o;
}

}  // namespace

std::vector<uint8_t> EncodeInt64(const std::vector<int64_t>& v, Encoding* chosen) {
  if (v.empty()) { *chosen = Encoding::kI64Raw; return {}; }

  std::vector<uint8_t> best = EncI64Raw(v);
  *chosen = Encoding::kI64Raw;

  auto consider = [&](std::vector<uint8_t> cand, Encoding e) {
    if (cand.size() < best.size()) { best = std::move(cand); *chosen = e; }
  };
  consider(EncI64For(v), Encoding::kI64For);
  consider(EncI64Rle(v), Encoding::kI64Rle);
  if (v.size() > 1) consider(EncI64Delta(v), Encoding::kI64Delta);
  return best;
}

Status DecodeInt64(Encoding e, Slice in, size_t count, std::vector<int64_t>* out) {
  out->clear();
  out->resize(count);
  Reader r(in);
  switch (e) {
    case Encoding::kI64Raw: {
      for (size_t i = 0; i < count; i++) {
        if (!r.GetI64(&(*out)[i])) return Status::Corruption("i64.raw truncated");
      }
      return Status::Ok();
    }
    case Encoding::kI64For: {
      int64_t mn; uint8_t w;
      if (!r.GetI64(&mn) || !r.GetU8(&w) || w > 64) {
        return Status::Corruption("i64.for header");
      }
      Slice rest;
      if (!r.GetBytes(BitPackedSize(count, w), &rest)) {
        return Status::Corruption("i64.for payload truncated");
      }
      std::vector<uint64_t> tmp(count);
      if (!BitUnpack(rest, tmp.data(), count, w)) {
        return Status::Corruption("i64.for unpack");
      }
      for (size_t i = 0; i < count; i++) (*out)[i] = int64_t(uint64_t(mn) + tmp[i]);
      return Status::Ok();
    }
    case Encoding::kI64Rle: {
      uint32_t runs;
      if (!r.GetU32(&runs)) return Status::Corruption("i64.rle header");
      size_t w = 0;
      for (uint32_t k = 0; k < runs; k++) {
        int64_t val; uint32_t len;
        if (!r.GetI64(&val) || !r.GetU32(&len)) return Status::Corruption("i64.rle run");
        if (len == 0 || w + len > count) return Status::Corruption("i64.rle overflow");
        std::fill(out->begin() + long(w), out->begin() + long(w + len), val);
        w += len;
      }
      if (w != count) return Status::Corruption("i64.rle count mismatch");
      return Status::Ok();
    }
    case Encoding::kI64Delta: {
      int64_t first; uint8_t w;
      if (!r.GetI64(&first) || !r.GetU8(&w) || w > 64) {
        return Status::Corruption("i64.delta header");
      }
      (*out)[0] = first;
      if (count > 1) {
        Slice rest;
        if (!r.GetBytes(BitPackedSize(count - 1, w), &rest)) {
          return Status::Corruption("i64.delta payload truncated");
        }
        std::vector<uint64_t> d(count - 1);
        if (!BitUnpack(rest, d.data(), count - 1, w)) {
          return Status::Corruption("i64.delta unpack");
        }
        for (size_t i = 1; i < count; i++) {
          (*out)[i] = int64_t(uint64_t((*out)[i - 1]) + uint64_t(UnZigZag(d[i - 1])));
        }
      }
      return Status::Ok();
    }
    default:
      return Status::Corruption("encoding is not an int64 encoding");
  }
}

// ------------------------------------------------------------------- string

std::vector<uint8_t> EncodeString(const std::vector<std::string>& v, Encoding* chosen) {
  if (v.empty()) { *chosen = Encoding::kStrRaw; return {}; }

  std::vector<uint8_t> raw;
  for (const auto& s : v) PutString(&raw, s);

  // Dictionary: worth it whenever the distinct count is well under the row
  // count, which is the normal shape of a status / region / category column.
  std::unordered_map<std::string, uint32_t> ids;
  std::vector<const std::string*> dict;
  std::vector<uint64_t> codes(v.size());
  for (size_t i = 0; i < v.size(); i++) {
    auto it = ids.find(v[i]);
    if (it == ids.end()) {
      uint32_t id = uint32_t(dict.size());
      ids.emplace(v[i], id);
      dict.push_back(&v[i]);
      codes[i] = id;
    } else {
      codes[i] = it->second;
    }
  }

  std::vector<uint8_t> dic;
  PutU32(&dic, uint32_t(dict.size()));
  for (const std::string* s : dict) PutString(&dic, *s);
  int w = BitWidth(dict.empty() ? 0 : uint64_t(dict.size() - 1));
  PutU8(&dic, uint8_t(w));
  BitPack(&dic, codes.data(), codes.size(), w);

  if (dic.size() < raw.size()) { *chosen = Encoding::kStrDict; return dic; }
  *chosen = Encoding::kStrRaw;
  return raw;
}

Status DecodeString(Encoding e, Slice in, size_t count, std::vector<std::string>* out) {
  out->clear();
  Reader r(in);
  if (e == Encoding::kStrRaw) {
    out->resize(count);
    for (size_t i = 0; i < count; i++) {
      if (!r.GetString(&(*out)[i])) return Status::Corruption("str.raw truncated");
    }
    return Status::Ok();
  }
  if (e == Encoding::kStrDict) {
    uint32_t n;
    if (!r.GetU32(&n)) return Status::Corruption("str.dict header");
    std::vector<std::string> dict(n);
    for (uint32_t i = 0; i < n; i++) {
      if (!r.GetString(&dict[i])) return Status::Corruption("str.dict entry");
    }
    uint8_t w;
    if (!r.GetU8(&w) || w > 64) return Status::Corruption("str.dict width");
    Slice rest;
    if (!r.GetBytes(BitPackedSize(count, w), &rest)) {
      return Status::Corruption("str.dict codes truncated");
    }
    std::vector<uint64_t> codes(count);
    if (!BitUnpack(rest, codes.data(), count, w)) {
      return Status::Corruption("str.dict unpack");
    }
    out->resize(count);
    for (size_t i = 0; i < count; i++) {
      if (codes[i] >= n) return Status::Corruption("str.dict code out of range");
      (*out)[i] = dict[codes[i]];
    }
    return Status::Ok();
  }
  return Status::Corruption("encoding is not a string encoding");
}

// ------------------------------------------------------------------- double

std::vector<uint8_t> EncodeDouble(const std::vector<double>& v, Encoding* chosen) {
  if (v.empty()) { *chosen = Encoding::kF64Raw; return {}; }
  std::vector<uint8_t> raw;
  for (double d : v) PutDouble(&raw, d);

  std::vector<uint8_t> rle;
  {
    std::vector<uint8_t> body;
    uint32_t runs = 0;
    size_t i = 0;
    while (i < v.size()) {
      size_t j = i + 1;
      // Bitwise comparison, not ==, so that NaN runs compress and -0.0 is not
      // silently folded into +0.0 on the round trip.
      uint64_t a; std::memcpy(&a, &v[i], 8);
      while (j < v.size()) {
        uint64_t b; std::memcpy(&b, &v[j], 8);
        if (b != a) break;
        j++;
      }
      PutDouble(&body, v[i]);
      PutU32(&body, uint32_t(j - i));
      runs++;
      i = j;
    }
    PutU32(&rle, runs);
    rle.insert(rle.end(), body.begin(), body.end());
  }

  if (rle.size() < raw.size()) { *chosen = Encoding::kF64Rle; return rle; }
  *chosen = Encoding::kF64Raw;
  return raw;
}

Status DecodeDouble(Encoding e, Slice in, size_t count, std::vector<double>* out) {
  out->clear();
  out->resize(count);
  Reader r(in);
  if (e == Encoding::kF64Raw) {
    for (size_t i = 0; i < count; i++) {
      if (!r.GetDouble(&(*out)[i])) return Status::Corruption("f64.raw truncated");
    }
    return Status::Ok();
  }
  if (e == Encoding::kF64Rle) {
    uint32_t runs;
    if (!r.GetU32(&runs)) return Status::Corruption("f64.rle header");
    size_t w = 0;
    for (uint32_t k = 0; k < runs; k++) {
      double val; uint32_t len;
      if (!r.GetDouble(&val) || !r.GetU32(&len)) return Status::Corruption("f64.rle run");
      if (len == 0 || w + len > count) return Status::Corruption("f64.rle overflow");
      std::fill(out->begin() + long(w), out->begin() + long(w + len), val);
      w += len;
    }
    if (w != count) return Status::Corruption("f64.rle count mismatch");
    return Status::Ok();
  }
  return Status::Corruption("encoding is not a double encoding");
}

}  // namespace strata
