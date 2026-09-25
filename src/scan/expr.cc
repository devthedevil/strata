#include "expr.h"

#include <algorithm>

namespace strata {

const char* OpName(Op o) {
  switch (o) {
    case Op::kEq: return "=";
    case Op::kNe: return "!=";
    case Op::kLt: return "<";
    case Op::kLe: return "<=";
    case Op::kGt: return ">";
    case Op::kGe: return ">=";
    case Op::kAnd: return "AND";
    case Op::kOr: return "OR";
    case Op::kNot: return "NOT";
    case Op::kTrue: return "TRUE";
    case Op::kIn: return "IN";
    case Op::kPrefix: return "PREFIX";
  }
  return "?";
}

namespace {
bool IsCompare(Op o) {
  return o == Op::kEq || o == Op::kNe || o == Op::kLt || o == Op::kLe ||
         o == Op::kGt || o == Op::kGe;
}
}  // namespace

std::unique_ptr<Expr> Expr::True() {
  auto e = std::make_unique<Expr>();
  e->op = Op::kTrue;
  return e;
}

std::unique_ptr<Expr> Expr::Cmp(Op o, int column, Value v) {
  auto e = std::make_unique<Expr>();
  e->op = o; e->column = column; e->literal = std::move(v);
  return e;
}

std::unique_ptr<Expr> Expr::In(int column, std::vector<Value> vals) {
  auto e = std::make_unique<Expr>();
  e->op = Op::kIn; e->column = column; e->set = std::move(vals);
  return e;
}

std::unique_ptr<Expr> Expr::Prefix(int column, std::string p) {
  auto e = std::make_unique<Expr>();
  e->op = Op::kPrefix; e->column = column; e->literal = Value::Str(std::move(p));
  return e;
}

std::unique_ptr<Expr> Expr::And(std::vector<std::unique_ptr<Expr>> kids) {
  auto e = std::make_unique<Expr>();
  e->op = Op::kAnd; e->children = std::move(kids);
  return e;
}

std::unique_ptr<Expr> Expr::Or(std::vector<std::unique_ptr<Expr>> kids) {
  auto e = std::make_unique<Expr>();
  e->op = Op::kOr; e->children = std::move(kids);
  return e;
}

std::unique_ptr<Expr> Expr::Not(std::unique_ptr<Expr> kid) {
  auto e = std::make_unique<Expr>();
  e->op = Op::kNot;
  e->children.push_back(std::move(kid));
  return e;
}

std::string Expr::ToString(const Schema& s) const {
  auto col = [&](int c) {
    return (c >= 0 && size_t(c) < s.size()) ? s.at(size_t(c)).name : ("c" + std::to_string(c));
  };
  switch (op) {
    case Op::kTrue: return "TRUE";
    case Op::kPrefix: return col(column) + " PREFIX '" + literal.s + "'";
    case Op::kIn: {
      std::string r = col(column) + " IN (";
      for (size_t i = 0; i < set.size(); i++) {
        if (i) r += ", ";
        r += set[i].ToString();
      }
      return r + ")";
    }
    case Op::kNot: return "NOT (" + children[0]->ToString(s) + ")";
    case Op::kAnd:
    case Op::kOr: {
      std::string r = "(";
      for (size_t i = 0; i < children.size(); i++) {
        if (i) { r += " "; r += OpName(op); r += " "; }
        r += children[i]->ToString(s);
      }
      return r + ")";
    }
    default:
      return col(column) + " " + OpName(op) + " " + literal.ToString();
  }
}

void Expr::CollectColumns(std::vector<int>* out) const {
  if (column >= 0) out->push_back(column);
  for (const auto& c : children) c->CollectColumns(out);
}

Status Expr::Validate(const Schema& s) const {
  switch (op) {
    case Op::kTrue:
      return Status::Ok();
    case Op::kAnd:
    case Op::kOr:
      if (children.empty()) return Status::InvalidArgument("AND/OR with no operands");
      for (const auto& c : children) STRATA_RETURN_IF_ERROR(c->Validate(s));
      return Status::Ok();
    case Op::kNot:
      if (children.size() != 1) return Status::InvalidArgument("NOT takes one operand");
      return children[0]->Validate(s);
    default: break;
  }
  if (column < 0 || size_t(column) >= s.size()) {
    return Status::InvalidArgument("predicate references unknown column");
  }
  const Type ct = s.at(size_t(column)).type;
  if (op == Op::kPrefix) {
    if (ct != Type::kString) {
      return Status::NotSupported("prefix match applies to string columns only");
    }
    return Status::Ok();
  }
  if (op == Op::kIn) {
    if (set.empty()) return Status::InvalidArgument("IN with an empty set");
    for (const auto& v : set) {
      if (v.type != ct) return Status::InvalidArgument("IN list type does not match column");
    }
    return Status::Ok();
  }
  if (!IsCompare(op)) return Status::InvalidArgument("unknown predicate operator");
  if (literal.type != ct) {
    return Status::InvalidArgument("literal type does not match column type");
  }
  return Status::Ok();
}

void Expr::Encode(std::vector<uint8_t>* o) const {
  PutU8(o, uint8_t(op));
  switch (op) {
    case Op::kTrue:
      break;
    case Op::kAnd:
    case Op::kOr:
      PutU32(o, uint32_t(children.size()));
      for (const auto& c : children) c->Encode(o);
      break;
    case Op::kNot:
      children[0]->Encode(o);
      break;
    case Op::kIn:
      PutU32(o, uint32_t(column));
      PutU32(o, uint32_t(set.size()));
      for (const auto& v : set) v.Encode(o);
      break;
    default:
      PutU32(o, uint32_t(column));
      literal.Encode(o);
      break;
  }
}

Status Expr::Decode(Reader* r, const Schema& s, std::unique_ptr<Expr>* out) {
  uint8_t raw;
  if (!r->GetU8(&raw)) return Status::Corruption("predicate truncated");
  Op op = Op(raw);
  auto e = std::make_unique<Expr>();
  e->op = op;

  switch (op) {
    case Op::kTrue:
      break;
    case Op::kAnd:
    case Op::kOr: {
      uint32_t n;
      if (!r->GetU32(&n)) return Status::Corruption("predicate child count");
      if (n == 0 || n > 1024) return Status::InvalidArgument("implausible operand count");
      for (uint32_t i = 0; i < n; i++) {
        std::unique_ptr<Expr> c;
        STRATA_RETURN_IF_ERROR(Decode(r, s, &c));
        e->children.push_back(std::move(c));
      }
      break;
    }
    case Op::kNot: {
      std::unique_ptr<Expr> c;
      STRATA_RETURN_IF_ERROR(Decode(r, s, &c));
      e->children.push_back(std::move(c));
      break;
    }
    case Op::kIn: {
      uint32_t c, n;
      if (!r->GetU32(&c) || !r->GetU32(&n)) return Status::Corruption("IN header");
      if (n == 0 || n > 65536) return Status::InvalidArgument("implausible IN list size");
      e->column = int(c);
      e->set.resize(n);
      for (uint32_t i = 0; i < n; i++) {
        if (!e->set[i].Decode(r)) return Status::Corruption("IN literal");
      }
      break;
    }
    case Op::kEq: case Op::kNe: case Op::kLt:
    case Op::kLe: case Op::kGt: case Op::kGe: case Op::kPrefix: {
      uint32_t c;
      if (!r->GetU32(&c)) return Status::Corruption("comparison column");
      e->column = int(c);
      if (!e->literal.Decode(r)) return Status::Corruption("comparison literal");
      break;
    }
    default:
      return Status::InvalidArgument("unknown predicate operator on the wire");
  }
  *out = std::move(e);
  return Status::Ok();
}

// ----------------------------------------------------------- zone-map pruning

namespace {

// Can any value in [lo, hi] satisfy "value <op> lit"?
bool RangeMightSatisfy(Op op, const Value& lo, const Value& hi, const Value& lit) {
  const int cl = CompareValues(lo, lit);
  const int ch = CompareValues(hi, lit);
  switch (op) {
    case Op::kEq: return cl <= 0 && ch >= 0;
    case Op::kLt: return cl < 0;
    case Op::kLe: return cl <= 0;
    case Op::kGt: return ch > 0;
    case Op::kGe: return ch >= 0;
    case Op::kNe:
      // Only prunable when the whole unit is the single excluded value.
      return !(cl == 0 && ch == 0);
    default: return true;
  }
}

bool PrefixMightMatch(const std::string& lo, const std::string& hi, const std::string& p) {
  if (p.empty()) return true;
  // Any string with prefix p lies in [p, p_upper). If that window does not
  // intersect [lo, hi], no row in the unit can match.
  if (hi < p) return false;
  std::string upper = p;
  // Advance the last byte that is not 0xFF to form the exclusive upper bound.
  while (!upper.empty() && uint8_t(upper.back()) == 0xFF) upper.pop_back();
  if (upper.empty()) return true;  // prefix is all 0xFF; no usable bound
  upper.back() = char(uint8_t(upper.back()) + 1);
  return lo < upper;
}

bool MightMatch(const Expr& e, const std::vector<ChunkRef>& refs);

bool LeafMightMatch(const Expr& e, const std::vector<ChunkRef>& refs) {
  if (e.column < 0 || size_t(e.column) >= refs.size()) return true;
  const ZoneMap& z = refs[size_t(e.column)].zone;
  const Value lo = z.MinValue();
  const Value hi = z.MaxValue();

  if (e.op == Op::kPrefix) {
    if (z.type != Type::kString) return true;
    return PrefixMightMatch(z.smin, z.smax, e.literal.s);
  }
  if (e.op == Op::kIn) {
    for (const auto& v : e.set) {
      if (RangeMightSatisfy(Op::kEq, lo, hi, v)) return true;
    }
    return false;
  }
  if (e.literal.type != z.type) return true;  // cannot reason; stay conservative
  return RangeMightSatisfy(e.op, lo, hi, e.literal);
}

bool MightMatch(const Expr& e, const std::vector<ChunkRef>& refs) {
  switch (e.op) {
    case Op::kTrue: return true;
    case Op::kAnd:
      // Skippable as soon as one conjunct is impossible.
      for (const auto& c : e.children) {
        if (!MightMatch(*c, refs)) return false;
      }
      return true;
    case Op::kOr:
      for (const auto& c : e.children) {
        if (MightMatch(*c, refs)) return true;
      }
      return false;
    case Op::kNot:
      // Negation inverts the bounds reasoning in a way this pruner does not
      // model, so it never prunes under NOT. Conservative, and correct.
      return true;
    default:
      return LeafMightMatch(e, refs);
  }
}

}  // namespace

bool CanSkipUnit(const Expr& e, const std::vector<ChunkRef>& refs) {
  return !MightMatch(e, refs);
}

// -------------------------------------------------------- vectorized evaluate

namespace {

template <typename T, typename Cmp>
void ApplyTyped(const std::vector<T>& col, const T& lit, Cmp cmp, std::vector<char>* out) {
  const size_t n = col.size();
  out->resize(n);
  for (size_t i = 0; i < n; i++) (*out)[i] = cmp(col[i], lit) ? 1 : 0;
}

Status EvalLeaf(const Expr& e, const Schema& s, const Batch& b, std::vector<char>* out) {
  if (e.column < 0 || size_t(e.column) >= s.size()) {
    return Status::InvalidArgument("predicate column out of range");
  }
  const size_t c = size_t(e.column);
  if (!b.loaded[c]) return Status::Internal("predicate column was not loaded");
  out->assign(b.rows, 0);

  const Type t = s.at(c).type;
  if (e.op == Op::kPrefix) {
    const std::string& p = e.literal.s;
    const auto& col = b.str[c];
    for (size_t i = 0; i < b.rows; i++) {
      (*out)[i] = (col[i].size() >= p.size() && col[i].compare(0, p.size(), p) == 0) ? 1 : 0;
    }
    return Status::Ok();
  }

  if (e.op == Op::kIn) {
    for (const auto& v : e.set) {
      switch (t) {
        case Type::kInt64:
          for (size_t i = 0; i < b.rows; i++) {
            if (b.i64[c][i] == v.i) (*out)[i] = 1;
          }
          break;
        case Type::kDouble:
          for (size_t i = 0; i < b.rows; i++) {
            if (b.f64[c][i] == v.d) (*out)[i] = 1;
          }
          break;
        case Type::kString:
          for (size_t i = 0; i < b.rows; i++) {
            if (b.str[c][i] == v.s) (*out)[i] = 1;
          }
          break;
      }
    }
    return Status::Ok();
  }

#define STRATA_CMP_BLOCK(VEC, LIT)                                            \
  switch (e.op) {                                                             \
    case Op::kEq: ApplyTyped(VEC, LIT, [](const auto& a, const auto& b2) { return a == b2; }, out); break; \
    case Op::kNe: ApplyTyped(VEC, LIT, [](const auto& a, const auto& b2) { return a != b2; }, out); break; \
    case Op::kLt: ApplyTyped(VEC, LIT, [](const auto& a, const auto& b2) { return a <  b2; }, out); break; \
    case Op::kLe: ApplyTyped(VEC, LIT, [](const auto& a, const auto& b2) { return a <= b2; }, out); break; \
    case Op::kGt: ApplyTyped(VEC, LIT, [](const auto& a, const auto& b2) { return a >  b2; }, out); break; \
    case Op::kGe: ApplyTyped(VEC, LIT, [](const auto& a, const auto& b2) { return a >= b2; }, out); break; \
    default: return Status::InvalidArgument("unsupported comparison");        \
  }

  switch (t) {
    case Type::kInt64: { const int64_t lit = e.literal.i; STRATA_CMP_BLOCK(b.i64[c], lit); break; }
    case Type::kDouble: { const double lit = e.literal.d; STRATA_CMP_BLOCK(b.f64[c], lit); break; }
    case Type::kString: { const std::string lit = e.literal.s; STRATA_CMP_BLOCK(b.str[c], lit); break; }
  }
#undef STRATA_CMP_BLOCK
  return Status::Ok();
}

}  // namespace

Status Evaluate(const Expr& e, const Schema& s, const Batch& b, std::vector<char>* sel) {
  switch (e.op) {
    case Op::kTrue:
      sel->assign(b.rows, 1);
      return Status::Ok();

    case Op::kAnd: {
      sel->assign(b.rows, 1);
      std::vector<char> tmp;
      for (const auto& c : e.children) {
        STRATA_RETURN_IF_ERROR(Evaluate(*c, s, b, &tmp));
        for (size_t i = 0; i < b.rows; i++) (*sel)[i] = char((*sel)[i] & tmp[i]);
      }
      return Status::Ok();
    }

    case Op::kOr: {
      sel->assign(b.rows, 0);
      std::vector<char> tmp;
      for (const auto& c : e.children) {
        STRATA_RETURN_IF_ERROR(Evaluate(*c, s, b, &tmp));
        for (size_t i = 0; i < b.rows; i++) (*sel)[i] = char((*sel)[i] | tmp[i]);
      }
      return Status::Ok();
    }

    case Op::kNot: {
      STRATA_RETURN_IF_ERROR(Evaluate(*e.children[0], s, b, sel));
      for (size_t i = 0; i < b.rows; i++) (*sel)[i] = char(!(*sel)[i]);
      return Status::Ok();
    }

    default:
      return EvalLeaf(e, s, b, sel);
  }
}

}  // namespace strata
