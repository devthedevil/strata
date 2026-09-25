#include "cu.h"

#include <algorithm>
#include <cstring>
#include <limits>

#include "../common/crc32c.h"

namespace strata {

// ----------------------------------------------------------------- zone map

void ZoneMap::Encode(std::vector<uint8_t>* o) const {
  PutU8(o, uint8_t(type));
  switch (type) {
    case Type::kInt64: PutI64(o, imin); PutI64(o, imax); break;
    case Type::kDouble: PutDouble(o, dmin); PutDouble(o, dmax); break;
    case Type::kString: PutString(o, smin); PutString(o, smax); break;
  }
}

bool ZoneMap::Decode(Reader* r) {
  uint8_t t;
  if (!r->GetU8(&t) || t < 1 || t > 3) return false;
  type = Type(t);
  switch (type) {
    case Type::kInt64: return r->GetI64(&imin) && r->GetI64(&imax);
    case Type::kDouble: return r->GetDouble(&dmin) && r->GetDouble(&dmax);
    case Type::kString: return r->GetString(&smin) && r->GetString(&smax);
  }
  return false;
}

Value ZoneMap::MinValue() const {
  switch (type) {
    case Type::kInt64: return Value::Int(imin);
    case Type::kDouble: return Value::Dbl(dmin);
    case Type::kString: return Value::Str(smin);
  }
  return Value::Int(0);
}

Value ZoneMap::MaxValue() const {
  switch (type) {
    case Type::kInt64: return Value::Int(imax);
    case Type::kDouble: return Value::Dbl(dmax);
    case Type::kString: return Value::Str(smax);
  }
  return Value::Int(0);
}

// -------------------------------------------------------- compression unit

Status CompressionUnit::ParseHeader(Slice in, Header* out) {
  if (in.size < kHeaderSize) return Status::Corruption("compression unit header short");
  Reader r(in);
  uint32_t magic; uint16_t version, flags; uint32_t reserved;
  if (!r.GetU32(&magic) || !r.GetU16(&version) || !r.GetU16(&flags) ||
      !r.GetU32(&out->row_count) || !r.GetU32(&out->ncols) ||
      !r.GetU32(&out->dir_bytes) || !r.GetU32(&out->payload_bytes) ||
      !r.GetU32(&out->dir_crc) || !r.GetU32(&reserved)) {
    return Status::Corruption("compression unit header truncated");
  }
  if (magic != kMagic) return Status::Corruption("compression unit bad magic");
  if (version != kVersion) {
    return Status::NotSupported("compression unit version " + std::to_string(version));
  }
  // Bound the structural fields before anyone allocates from them.
  if (out->ncols > 4096) return Status::Corruption("implausible column count");
  if (out->row_count > (1u << 24)) return Status::Corruption("implausible row count");
  return Status::Ok();
}

Status CompressionUnit::ParseDirectory(const Header& h, Slice dir,
                                       std::vector<ChunkRef>* out) {
  if (dir.size < h.dir_bytes) return Status::Corruption("directory short");
  if (Crc32c(dir.data, h.dir_bytes) != h.dir_crc) {
    return Status::Corruption("directory checksum mismatch");
  }
  Reader r(dir.subspan(0, h.dir_bytes));
  out->clear();
  out->reserve(h.ncols);
  for (uint32_t c = 0; c < h.ncols; c++) {
    ChunkRef ref;
    uint8_t enc;
    if (!r.GetU8(&enc) || !r.GetU32(&ref.offset) || !r.GetU32(&ref.length) ||
        !r.GetU32(&ref.crc) || !ref.zone.Decode(&r)) {
      return Status::Corruption("directory entry truncated");
    }
    ref.encoding = Encoding(enc);
    // Every chunk must lie wholly inside the declared payload region.
    if (uint64_t(ref.offset) + ref.length > h.payload_bytes) {
      return Status::Corruption("chunk extends past payload");
    }
    out->push_back(std::move(ref));
  }
  return Status::Ok();
}

Status CompressionUnit::DecodeChunk(const ChunkRef& ref, Slice chunk, size_t row_count,
                                    std::vector<int64_t>* i64,
                                    std::vector<double>* f64,
                                    std::vector<std::string>* str,
                                    Type type) {
  if (chunk.size != ref.length) return Status::Corruption("chunk length mismatch");
  if (Crc32c(chunk.data, chunk.size) != ref.crc) {
    return Status::Corruption("chunk checksum mismatch");
  }
  switch (type) {
    case Type::kInt64: return DecodeInt64(ref.encoding, chunk, row_count, i64);
    case Type::kDouble: return DecodeDouble(ref.encoding, chunk, row_count, f64);
    case Type::kString: return DecodeString(ref.encoding, chunk, row_count, str);
  }
  return Status::Internal("unhandled column type");
}

// -------------------------------------------------------------- the builder

CompressionUnitBuilder::CompressionUnitBuilder(Schema schema) : schema_(std::move(schema)) {
  i64_.resize(schema_.size());
  f64_.resize(schema_.size());
  str_.resize(schema_.size());
}

Status CompressionUnitBuilder::Append(size_t col, int64_t v) {
  if (col >= schema_.size()) return Status::InvalidArgument("column index out of range");
  if (schema_.at(col).type != Type::kInt64) {
    return Status::InvalidArgument("column " + schema_.at(col).name + " is not int64");
  }
  i64_[col].push_back(v);
  rows_ = std::max(rows_, i64_[col].size());
  return Status::Ok();
}

Status CompressionUnitBuilder::Append(size_t col, double v) {
  if (col >= schema_.size()) return Status::InvalidArgument("column index out of range");
  if (schema_.at(col).type != Type::kDouble) {
    return Status::InvalidArgument("column " + schema_.at(col).name + " is not double");
  }
  f64_[col].push_back(v);
  rows_ = std::max(rows_, f64_[col].size());
  return Status::Ok();
}

Status CompressionUnitBuilder::Append(size_t col, const std::string& v) {
  if (col >= schema_.size()) return Status::InvalidArgument("column index out of range");
  if (schema_.at(col).type != Type::kString) {
    return Status::InvalidArgument("column " + schema_.at(col).name + " is not string");
  }
  str_[col].push_back(v);
  rows_ = std::max(rows_, str_[col].size());
  return Status::Ok();
}

std::vector<uint8_t> CompressionUnitBuilder::Finish() {
  // Row count is the longest column; a short column means the writer skipped an
  // Append, which the extent writer checks for before calling Finish.
  size_t n = 0;
  for (size_t c = 0; c < schema_.size(); c++) {
    switch (schema_.at(c).type) {
      case Type::kInt64: n = std::max(n, i64_[c].size()); break;
      case Type::kDouble: n = std::max(n, f64_[c].size()); break;
      case Type::kString: n = std::max(n, str_[c].size()); break;
    }
  }

  std::vector<ChunkRef> refs(schema_.size());
  std::vector<uint8_t> payload;

  for (size_t c = 0; c < schema_.size(); c++) {
    Encoding enc;
    std::vector<uint8_t> chunk;
    ZoneMap z;
    z.type = schema_.at(c).type;

    switch (schema_.at(c).type) {
      case Type::kInt64: {
        auto& v = i64_[c];
        chunk = EncodeInt64(v, &enc);
        if (v.empty()) { z.imin = 0; z.imax = 0; }
        else {
          auto mm = std::minmax_element(v.begin(), v.end());
          z.imin = *mm.first; z.imax = *mm.second;
        }
        break;
      }
      case Type::kDouble: {
        auto& v = f64_[c];
        chunk = EncodeDouble(v, &enc);
        if (v.empty()) { z.dmin = 0; z.dmax = 0; }
        else {
          z.dmin = std::numeric_limits<double>::infinity();
          z.dmax = -std::numeric_limits<double>::infinity();
          for (double d : v) {
            // NaN is excluded from the zone map; a predicate can never be
            // satisfied by NaN under IEEE comparison, and folding it into the
            // bounds would widen them to infinity and defeat pruning.
            if (d != d) continue;
            z.dmin = std::min(z.dmin, d);
            z.dmax = std::max(z.dmax, d);
          }
          if (z.dmin > z.dmax) { z.dmin = 0; z.dmax = 0; }
        }
        break;
      }
      case Type::kString: {
        auto& v = str_[c];
        chunk = EncodeString(v, &enc);
        if (!v.empty()) {
          auto mm = std::minmax_element(v.begin(), v.end());
          z.smin = *mm.first; z.smax = *mm.second;
        }
        break;
      }
    }

    refs[c].encoding = enc;
    refs[c].offset = uint32_t(payload.size());
    refs[c].length = uint32_t(chunk.size());
    refs[c].crc = Crc32c(chunk.data(), chunk.size());
    refs[c].zone = std::move(z);
    payload.insert(payload.end(), chunk.begin(), chunk.end());
  }

  std::vector<uint8_t> dir;
  for (const auto& ref : refs) {
    PutU8(&dir, uint8_t(ref.encoding));
    PutU32(&dir, ref.offset);
    PutU32(&dir, ref.length);
    PutU32(&dir, ref.crc);
    ref.zone.Encode(&dir);
  }

  std::vector<uint8_t> out;
  out.reserve(CompressionUnit::kHeaderSize + dir.size() + payload.size());
  PutU32(&out, CompressionUnit::kMagic);
  PutU16(&out, CompressionUnit::kVersion);
  PutU16(&out, 0);                              // flags
  PutU32(&out, uint32_t(n));
  PutU32(&out, uint32_t(schema_.size()));
  PutU32(&out, uint32_t(dir.size()));
  PutU32(&out, uint32_t(payload.size()));
  PutU32(&out, Crc32c(dir.data(), dir.size()));
  PutU32(&out, 0);                              // reserved
  out.insert(out.end(), dir.begin(), dir.end());
  out.insert(out.end(), payload.begin(), payload.end());

  rows_ = 0;
  for (auto& v : i64_) v.clear();
  for (auto& v : f64_) v.clear();
  for (auto& v : str_) v.clear();
  return out;
}

}  // namespace strata
