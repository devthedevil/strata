#include "scan.h"

#include <algorithm>
#include <cmath>

namespace strata {

const char* AggName(AggKind k) {
  switch (k) {
    case AggKind::kCount: return "COUNT";
    case AggKind::kSum: return "SUM";
    case AggKind::kMin: return "MIN";
    case AggKind::kMax: return "MAX";
    case AggKind::kAvg: return "AVG";
  }
  return "?";
}

std::string Aggregate::ToString(const Schema& s) const {
  const std::string arg =
      (column < 0) ? "*"
                   : (size_t(column) < s.size() ? s.at(size_t(column)).name
                                                : "c" + std::to_string(column));
  return std::string(AggName(kind)) + "(" + arg + ")";
}

// ------------------------------------------------------------- agg partials

void AggPartial::Accumulate(const Value& v) {
  count++;
  switch (kind) {
    case AggKind::kCount:
      return;
    case AggKind::kSum:
    case AggKind::kAvg:
      if (!has_acc) { acc = v; has_acc = true; return; }
      if (acc.type == Type::kInt64) acc.i += v.i;
      else acc.d += v.d;
      return;
    case AggKind::kMin:
      if (!has_acc || CompareValues(v, acc) < 0) { acc = v; has_acc = true; }
      return;
    case AggKind::kMax:
      if (!has_acc || CompareValues(v, acc) > 0) { acc = v; has_acc = true; }
      return;
  }
}

void AggPartial::Merge(const AggPartial& o) {
  if (o.count == 0 && !o.has_acc) return;
  count += o.count;
  if (!o.has_acc) return;
  if (!has_acc) { acc = o.acc; has_acc = true; return; }
  switch (kind) {
    case AggKind::kCount: break;
    case AggKind::kSum:
    case AggKind::kAvg:
      if (acc.type == Type::kInt64) acc.i += o.acc.i;
      else acc.d += o.acc.d;
      break;
    case AggKind::kMin:
      if (CompareValues(o.acc, acc) < 0) acc = o.acc;
      break;
    case AggKind::kMax:
      if (CompareValues(o.acc, acc) > 0) acc = o.acc;
      break;
  }
}

Value AggPartial::Final() const {
  switch (kind) {
    case AggKind::kCount:
      return Value::Int(int64_t(count));
    case AggKind::kAvg: {
      if (count == 0 || !has_acc) return Value::Dbl(0);
      const double sum = (acc.type == Type::kInt64) ? double(acc.i) : acc.d;
      return Value::Dbl(sum / double(count));
    }
    default:
      return has_acc ? acc : Value::Int(0);
  }
}

void AggPartial::Encode(std::vector<uint8_t>* o) const {
  PutU8(o, uint8_t(kind));
  PutU64(o, count);
  PutU8(o, has_acc ? 1 : 0);
  if (has_acc) acc.Encode(o);
}

bool AggPartial::Decode(Reader* r) {
  uint8_t k, h;
  if (!r->GetU8(&k) || k < 1 || k > 5) return false;
  kind = AggKind(k);
  if (!r->GetU64(&count) || !r->GetU8(&h)) return false;
  has_acc = (h != 0);
  if (has_acc && !acc.Decode(r)) return false;
  return true;
}

// ------------------------------------------------------------------- stats

void ScanStats::Merge(const ScanStats& o) {
  units_total += o.units_total;
  units_pruned += o.units_pruned;
  rows_scanned += o.rows_scanned;
  rows_qualified += o.rows_qualified;
  bytes_eligible += o.bytes_eligible;
  bytes_read += o.bytes_read;
  bytes_returned += o.bytes_returned;
  cache_hits += o.cache_hits;
  cache_misses += o.cache_misses;
}

void ScanStats::Encode(std::vector<uint8_t>* o) const {
  PutU64(o, units_total); PutU64(o, units_pruned);
  PutU64(o, rows_scanned); PutU64(o, rows_qualified);
  PutU64(o, bytes_eligible); PutU64(o, bytes_read); PutU64(o, bytes_returned);
  PutU64(o, cache_hits); PutU64(o, cache_misses);
}

bool ScanStats::Decode(Reader* r) {
  return r->GetU64(&units_total) && r->GetU64(&units_pruned) &&
         r->GetU64(&rows_scanned) && r->GetU64(&rows_qualified) &&
         r->GetU64(&bytes_eligible) && r->GetU64(&bytes_read) &&
         r->GetU64(&bytes_returned) && r->GetU64(&cache_hits) &&
         r->GetU64(&cache_misses);
}

// ----------------------------------------------------------------- request

Status ScanRequest::Validate(const Schema& s) const {
  for (int c : projection) {
    if (c < 0 || size_t(c) >= s.size()) {
      return Status::InvalidArgument("projection references unknown column");
    }
  }
  for (const auto& a : aggregates) {
    if (a.kind == AggKind::kCount && a.column < 0) continue;
    if (a.column < 0 || size_t(a.column) >= s.size()) {
      return Status::InvalidArgument("aggregate references unknown column");
    }
    const Type t = s.at(size_t(a.column)).type;
    if ((a.kind == AggKind::kSum || a.kind == AggKind::kAvg) && t == Type::kString) {
      return Status::NotSupported("SUM and AVG do not apply to string columns");
    }
  }
  if (filter) STRATA_RETURN_IF_ERROR(filter->Validate(s));
  if (!projection.empty() && !aggregates.empty()) {
    // Mixing the two would require grouping semantics the cell does not offer.
    return Status::NotSupported("projection and aggregation in one scan");
  }
  return Status::Ok();
}

void ColumnarResult::Init(const Schema& s) {
  schema = s;
  rows = 0;
  i64.assign(s.size(), {});
  f64.assign(s.size(), {});
  str.assign(s.size(), {});
}

void ColumnarResult::Truncate(size_t n) {
  if (n >= rows) return;
  for (size_t c = 0; c < schema.size(); c++) {
    switch (schema.at(c).type) {
      case Type::kInt64: i64[c].resize(n); break;
      case Type::kDouble: f64[c].resize(n); break;
      case Type::kString: str[c].resize(n); break;
    }
  }
  rows = n;
}

size_t ColumnarResult::EstimateBytes() const {
  size_t n = 0;
  for (size_t c = 0; c < schema.size(); c++) {
    switch (schema.at(c).type) {
      case Type::kInt64: n += i64[c].size() * 8; break;
      case Type::kDouble: n += f64[c].size() * 8; break;
      case Type::kString:
        for (const auto& s : str[c]) n += s.size() + 4;
        break;
    }
  }
  return n;
}

// ---------------------------------------------------------------- executor

Status ScanExecutor::LoadColumn(uint64_t extent_id, size_t cu,
                                const ExtentReader& reader, const ChunkRef& ref,
                                size_t col, Type type, size_t rows,
                                CachePolicy policy, Batch* batch, ScanStats* stats) {
  if (batch->loaded[col]) return Status::Ok();

  ChunkKey key;
  key.extent = extent_id;
  key.unit = uint32_t(cu);
  key.column = uint32_t(col);

  std::vector<uint8_t> chunk;
  if (cache_ && cache_->Get(key, &chunk) && chunk.size() == ref.length) {
    stats->cache_hits++;
  } else {
    chunk.clear();
    STRATA_RETURN_IF_ERROR(reader.ReadChunk(cu, ref, &chunk));
    stats->cache_misses++;
    // bytes_read counts device traffic only. Counting a cache hit here would
    // make a fully cached scan look identical to a cold one, which is the one
    // thing this counter exists to distinguish.
    stats->bytes_read += chunk.size();
    if (cache_) cache_->Put(key, chunk, policy);
  }

  STRATA_RETURN_IF_ERROR(CompressionUnit::DecodeChunk(
      ref, Slice(chunk), rows, &batch->i64[col], &batch->f64[col], &batch->str[col], type));
  batch->loaded[col] = true;
  return Status::Ok();
}

Status ScanExecutor::ScanExtent(uint64_t extent_id, const ExtentReader& reader,
                                const ScanRequest& req, ScanResult* acc) {
  const Schema& schema = reader.schema();
  STRATA_RETURN_IF_ERROR(req.Validate(schema));

  // Output schema and aggregate state are set up on first use so that an
  // accumulator can span many extents.
  if (acc->rows.schema.size() == 0 && !req.projection.empty()) {
    Schema out;
    for (int c : req.projection) out.Add(schema.at(size_t(c)).name, schema.at(size_t(c)).type);
    acc->rows.Init(out);
  }
  if (acc->aggregates.empty() && !req.aggregates.empty()) {
    acc->aggregates.resize(req.aggregates.size());
    for (size_t i = 0; i < req.aggregates.size(); i++) {
      acc->aggregates[i].kind = req.aggregates[i].kind;
    }
  }

  // Exactly the columns the scan needs: those it must return, plus those the
  // predicate reads. Everything else is never fetched off the device.
  std::vector<int> needed = req.projection;
  if (req.filter) req.filter->CollectColumns(&needed);
  for (const auto& a : req.aggregates) {
    if (a.column >= 0) needed.push_back(a.column);
  }
  std::sort(needed.begin(), needed.end());
  needed.erase(std::unique(needed.begin(), needed.end()), needed.end());

  ScanStats st;
  const Expr* filter = req.filter.get();

  for (size_t cu = 0; cu < reader.cu_count(); cu++) {
    const ExtentEntry& entry = reader.entry(cu);
    st.units_total++;
    // The baseline is what a storage server without offload would have had to
    // ship: the whole compression unit.
    st.bytes_eligible += entry.length;

    CompressionUnit::Header h;
    std::vector<ChunkRef> refs;
    STRATA_RETURN_IF_ERROR(reader.ReadDirectory(cu, &h, &refs));
    st.bytes_read += entry.dir_bytes;

    if (filter && CanSkipUnit(*filter, refs)) {
      st.units_pruned++;
      continue;
    }

    Batch batch;
    batch.Init(schema.size(), h.row_count);
    for (int c : needed) {
      STRATA_RETURN_IF_ERROR(LoadColumn(extent_id, cu, reader, refs[size_t(c)],
                                        size_t(c), schema.at(size_t(c)).type,
                                        h.row_count, req.cache, &batch, &st));
    }

    std::vector<char> sel;
    if (filter) {
      STRATA_RETURN_IF_ERROR(Evaluate(*filter, schema, batch, &sel));
    } else {
      sel.assign(h.row_count, 1);
    }

    st.rows_scanned += h.row_count;

    if (!req.aggregates.empty()) {
      for (size_t ai = 0; ai < req.aggregates.size(); ai++) {
        const Aggregate& a = req.aggregates[ai];
        AggPartial& p = acc->aggregates[ai];
        if (a.column < 0) {
          for (size_t i = 0; i < h.row_count; i++) {
            if (sel[i]) p.count++;
          }
          continue;
        }
        const size_t c = size_t(a.column);
        switch (schema.at(c).type) {
          case Type::kInt64:
            for (size_t i = 0; i < h.row_count; i++) {
              if (sel[i]) p.Accumulate(Value::Int(batch.i64[c][i]));
            }
            break;
          case Type::kDouble:
            for (size_t i = 0; i < h.row_count; i++) {
              if (sel[i]) p.Accumulate(Value::Dbl(batch.f64[c][i]));
            }
            break;
          case Type::kString:
            for (size_t i = 0; i < h.row_count; i++) {
              if (sel[i]) p.Accumulate(Value::Str(batch.str[c][i]));
            }
            break;
        }
      }
      for (size_t i = 0; i < h.row_count; i++) {
        if (sel[i]) st.rows_qualified++;
      }
      continue;
    }

    // Projection path: copy only the qualifying rows of the projected columns.
    for (size_t i = 0; i < h.row_count; i++) {
      if (!sel[i]) continue;
      if (req.limit && acc->rows.rows >= req.limit) break;
      for (size_t pi = 0; pi < req.projection.size(); pi++) {
        const size_t c = size_t(req.projection[pi]);
        switch (schema.at(c).type) {
          case Type::kInt64: acc->rows.i64[pi].push_back(batch.i64[c][i]); break;
          case Type::kDouble: acc->rows.f64[pi].push_back(batch.f64[c][i]); break;
          case Type::kString: acc->rows.str[pi].push_back(batch.str[c][i]); break;
        }
      }
      acc->rows.rows++;
      st.rows_qualified++;
    }
    if (req.limit && acc->rows.rows >= req.limit) {
      // Stop reading further units entirely; the remaining ones are not even
      // opened, which is the point of pushing the limit down.
      acc->stats.Merge(st);
      acc->extents_completed.push_back(extent_id);
      acc->stats.bytes_returned = acc->rows.EstimateBytes();
      return Status::Ok();
    }
  }

  acc->stats.Merge(st);
  acc->extents_completed.push_back(extent_id);
  acc->stats.bytes_returned =
      req.aggregates.empty() ? acc->rows.EstimateBytes()
                             : acc->aggregates.size() * 32;  // partials are tiny
  return Status::Ok();
}

}  // namespace strata
