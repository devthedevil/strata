#pragma once
#include <memory>
#include <string>
#include <vector>

#include "../common/slice.h"
#include "../common/status.h"
#include "../format/cu.h"
#include "../format/schema.h"

namespace strata {

enum class Op : uint8_t {
  kEq = 1, kNe = 2, kLt = 3, kLe = 4, kGt = 5, kGe = 6,
  kAnd = 20, kOr = 21, kNot = 22,
  kTrue = 30,           // an empty predicate: everything qualifies
  kIn = 31,             // column IN (constants)
  kPrefix = 32,         // string prefix match, the pushdown-able part of LIKE
};

const char* OpName(Op o);

// Predicate tree. Deliberately a closed set of operators: anything a cell
// cannot evaluate is rejected at plan time with kNotSupported so the client
// falls back to block mode, rather than being silently mis-evaluated here.
struct Expr {
  Op op = Op::kTrue;

  // Leaf comparison: column <op> literal.
  int column = -1;
  Value literal;
  std::vector<Value> set;   // for kIn

  // Interior nodes.
  std::vector<std::unique_ptr<Expr>> children;

  static std::unique_ptr<Expr> True();
  static std::unique_ptr<Expr> Cmp(Op o, int column, Value v);
  static std::unique_ptr<Expr> In(int column, std::vector<Value> vals);
  static std::unique_ptr<Expr> Prefix(int column, std::string p);
  static std::unique_ptr<Expr> And(std::vector<std::unique_ptr<Expr>> kids);
  static std::unique_ptr<Expr> Or(std::vector<std::unique_ptr<Expr>> kids);
  static std::unique_ptr<Expr> Not(std::unique_ptr<Expr> kid);

  std::string ToString(const Schema& s) const;

  // Which columns the predicate touches. The scan reads exactly these plus the
  // projected ones, and nothing else.
  void CollectColumns(std::vector<int>* out) const;

  void Encode(std::vector<uint8_t>* o) const;
  static Status Decode(Reader* r, const Schema& s, std::unique_ptr<Expr>* out);

  // Type check against a schema. Returns kInvalidArgument for a column that
  // does not exist and kNotSupported for a comparison the cell cannot do.
  Status Validate(const Schema& s) const;
};

// Zone-map pruning. Returns true when no row in a compression unit with these
// bounds can possibly satisfy the predicate, so the unit can be skipped without
// reading any of its payload.
//
// The answer is allowed to be conservative (say "cannot skip" when in fact
// nothing matches) but never optimistic, because an optimistic skip silently
// drops qualifying rows.
bool CanSkipUnit(const Expr& e, const std::vector<ChunkRef>& refs);

// Decoded column batch for one compression unit.
struct Batch {
  size_t rows = 0;
  std::vector<bool> loaded;                        // per column
  std::vector<std::vector<int64_t>> i64;
  std::vector<std::vector<double>> f64;
  std::vector<std::vector<std::string>> str;

  void Init(size_t ncols, size_t nrows) {
    rows = nrows;
    loaded.assign(ncols, false);
    i64.resize(ncols); f64.resize(ncols); str.resize(ncols);
  }
};

// Vectorized predicate evaluation. Writes a selection bitmap over the batch.
// Evaluation is done a column at a time rather than a row at a time so the
// inner loop is a tight typed comparison the compiler can vectorize.
Status Evaluate(const Expr& e, const Schema& s, const Batch& b, std::vector<char>* sel);

}  // namespace strata
