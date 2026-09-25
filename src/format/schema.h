#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "../common/slice.h"

namespace strata {

enum class Type : uint8_t { kInt64 = 1, kDouble = 2, kString = 3 };

const char* TypeName(Type t);
bool ParseType(const std::string& s, Type* out);

struct Column {
  std::string name;
  Type type = Type::kInt64;
};

class Schema {
 public:
  Schema() = default;
  explicit Schema(std::vector<Column> cols) : cols_(std::move(cols)) {}

  size_t size() const { return cols_.size(); }
  const Column& at(size_t i) const { return cols_[i]; }
  const std::vector<Column>& columns() const { return cols_; }
  void Add(std::string name, Type t) { cols_.push_back({std::move(name), t}); }

  // Returns -1 when absent. Callers turn that into kInvalidArgument, which is
  // never retryable: a query naming a column that does not exist will not start
  // existing on the second attempt.
  int IndexOf(const std::string& name) const {
    for (size_t i = 0; i < cols_.size(); i++) {
      if (cols_[i].name == name) return int(i);
    }
    return -1;
  }

  void Encode(std::vector<uint8_t>* o) const;
  bool Decode(Reader* r);

 private:
  std::vector<Column> cols_;
};

// A single typed literal. Used for predicate constants and for aggregate
// results travelling back over the wire.
struct Value {
  Type type = Type::kInt64;
  int64_t i = 0;
  double d = 0;
  std::string s;

  static Value Int(int64_t v) { Value x; x.type = Type::kInt64; x.i = v; return x; }
  static Value Dbl(double v) { Value x; x.type = Type::kDouble; x.d = v; return x; }
  static Value Str(std::string v) { Value x; x.type = Type::kString; x.s = std::move(v); return x; }

  std::string ToString() const;
  void Encode(std::vector<uint8_t>* o) const;
  bool Decode(Reader* r);
};

// Three-way comparison within a type. Comparing across types is a planner bug,
// so it is rejected before it reaches here.
int CompareValues(const Value& a, const Value& b);

}  // namespace strata
