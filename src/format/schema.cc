#include "schema.h"

#include <cmath>
#include <cstdio>

namespace strata {

const char* TypeName(Type t) {
  switch (t) {
    case Type::kInt64: return "int64";
    case Type::kDouble: return "double";
    case Type::kString: return "string";
  }
  return "unknown";
}

bool ParseType(const std::string& s, Type* out) {
  if (s == "int64" || s == "int" || s == "bigint") { *out = Type::kInt64; return true; }
  if (s == "double" || s == "float") { *out = Type::kDouble; return true; }
  if (s == "string" || s == "varchar" || s == "text") { *out = Type::kString; return true; }
  return false;
}

void Schema::Encode(std::vector<uint8_t>* o) const {
  PutU32(o, uint32_t(cols_.size()));
  for (const auto& c : cols_) {
    PutString(o, c.name);
    PutU8(o, uint8_t(c.type));
  }
}

bool Schema::Decode(Reader* r) {
  uint32_t n;
  if (!r->GetU32(&n)) return false;
  if (n > 4096) return false;  // structural sanity bound on untrusted input
  cols_.clear();
  cols_.reserve(n);
  for (uint32_t i = 0; i < n; i++) {
    Column c;
    uint8_t t;
    if (!r->GetString(&c.name) || !r->GetU8(&t)) return false;
    if (t < 1 || t > 3) return false;
    c.type = Type(t);
    cols_.push_back(std::move(c));
  }
  return true;
}

std::string Value::ToString() const {
  char buf[64];
  switch (type) {
    case Type::kInt64: snprintf(buf, sizeof(buf), "%lld", (long long)i); return buf;
    case Type::kDouble: snprintf(buf, sizeof(buf), "%.10g", d); return buf;
    case Type::kString: return s;
  }
  return "";
}

void Value::Encode(std::vector<uint8_t>* o) const {
  PutU8(o, uint8_t(type));
  switch (type) {
    case Type::kInt64: PutI64(o, i); break;
    case Type::kDouble: PutDouble(o, d); break;
    case Type::kString: PutString(o, s); break;
  }
}

bool Value::Decode(Reader* r) {
  uint8_t t;
  if (!r->GetU8(&t) || t < 1 || t > 3) return false;
  type = Type(t);
  switch (type) {
    case Type::kInt64: return r->GetI64(&i);
    case Type::kDouble: return r->GetDouble(&d);
    case Type::kString: return r->GetString(&s);
  }
  return false;
}

int CompareValues(const Value& a, const Value& b) {
  switch (a.type) {
    case Type::kInt64: return a.i < b.i ? -1 : (a.i > b.i ? 1 : 0);
    case Type::kDouble:
      // NaN never compares equal or ordered; treat it as larger than everything
      // so that sorting stays a total order and zone maps stay conservative.
      if (std::isnan(a.d) && std::isnan(b.d)) return 0;
      if (std::isnan(a.d)) return 1;
      if (std::isnan(b.d)) return -1;
      return a.d < b.d ? -1 : (a.d > b.d ? 1 : 0);
    case Type::kString: return a.s.compare(b.s) < 0 ? -1 : (a.s == b.s ? 0 : 1);
  }
  return 0;
}

}  // namespace strata
