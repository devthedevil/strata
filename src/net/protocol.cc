#include "protocol.h"

namespace strata {

const char* MsgTypeName(MsgType t) {
  switch (t) {
    case MsgType::kPing: return "ping";
    case MsgType::kStatus: return "status";
    case MsgType::kListSegments: return "list_segments";
    case MsgType::kCreateSegment: return "create_segment";
    case MsgType::kDropSegment: return "drop_segment";
    case MsgType::kDescribeSegment: return "describe_segment";
    case MsgType::kLoad: return "load";
    case MsgType::kCreateFile: return "create_file";
    case MsgType::kScan: return "scan";
    case MsgType::kBackupPlan: return "backup_plan";
    case MsgType::kFetchExtent: return "fetch_extent";
    case MsgType::kMetrics: return "metrics";
    case MsgType::kFailpoint: return "failpoint";
    case MsgType::kLogLevel: return "log_level";
  }
  return "unknown";
}

void EncodeStatus(std::vector<uint8_t>* o, const Status& s) {
  PutU8(o, uint8_t(s.code()));
  PutString(o, s.message());
}

Status DecodeStatus(Reader* r) {
  uint8_t c;
  std::string m;
  if (!r->GetU8(&c) || !r->GetString(&m)) {
    return Status::Corruption("reply status truncated");
  }
  if (c == 0) return Status::Ok();
  if (c > uint8_t(Code::kInternal)) return Status::Internal("unknown status code: " + m);
  return Status(Code(c), m);
}

void EncodeScanRequest(std::vector<uint8_t>* o, const ScanRequest& req) {
  PutString(o, req.table);
  PutString(o, req.request_id);
  PutU32(o, uint32_t(req.projection.size()));
  for (int c : req.projection) PutU32(o, uint32_t(c));
  PutU32(o, uint32_t(req.aggregates.size()));
  for (const auto& a : req.aggregates) {
    PutU8(o, uint8_t(a.kind));
    PutI64(o, a.column);
  }
  PutU32(o, uint32_t(req.extents.size()));
  for (uint64_t e : req.extents) PutU64(o, e);
  PutU64(o, req.limit);
  PutU8(o, uint8_t(req.cache));
  PutU8(o, req.filter ? 1 : 0);
  if (req.filter) req.filter->Encode(o);
}

Status DecodeScanRequest(Reader* r, ScanRequest* out) {
  uint32_t n;
  if (!r->GetString(&out->table) || !r->GetString(&out->request_id)) {
    return Status::Corruption("scan request header");
  }
  if (!r->GetU32(&n) || n > 4096) return Status::Corruption("projection count");
  for (uint32_t i = 0; i < n; i++) {
    uint32_t c;
    if (!r->GetU32(&c)) return Status::Corruption("projection entry");
    out->projection.push_back(int(c));
  }
  if (!r->GetU32(&n) || n > 256) return Status::Corruption("aggregate count");
  for (uint32_t i = 0; i < n; i++) {
    Aggregate a;
    uint8_t k;
    int64_t col;
    if (!r->GetU8(&k) || k < 1 || k > 5 || !r->GetI64(&col)) {
      return Status::Corruption("aggregate entry");
    }
    a.kind = AggKind(k);
    a.column = int(col);
    out->aggregates.push_back(a);
  }
  if (!r->GetU32(&n) || n > (1u << 22)) return Status::Corruption("extent count");
  for (uint32_t i = 0; i < n; i++) {
    uint64_t e;
    if (!r->GetU64(&e)) return Status::Corruption("extent entry");
    out->extents.push_back(e);
  }
  uint8_t cache, has_filter;
  if (!r->GetU64(&out->limit) || !r->GetU8(&cache) || !r->GetU8(&has_filter)) {
    return Status::Corruption("scan request tail");
  }
  out->cache = CachePolicy(cache > 2 ? 0 : cache);
  if (has_filter) {
    Schema dummy;
    STRATA_RETURN_IF_ERROR(Expr::Decode(r, dummy, &out->filter));
  }
  return Status::Ok();
}

namespace {

void EncodeColumnar(std::vector<uint8_t>* o, const ColumnarResult& c) {
  c.schema.Encode(o);
  PutU64(o, uint64_t(c.rows));
  for (size_t i = 0; i < c.schema.size(); i++) {
    switch (c.schema.at(i).type) {
      case Type::kInt64:
        for (size_t k = 0; k < c.rows; k++) PutI64(o, c.i64[i][k]);
        break;
      case Type::kDouble:
        for (size_t k = 0; k < c.rows; k++) PutDouble(o, c.f64[i][k]);
        break;
      case Type::kString:
        for (size_t k = 0; k < c.rows; k++) PutString(o, c.str[i][k]);
        break;
    }
  }
}

Status DecodeColumnar(Reader* r, ColumnarResult* c) {
  Schema s;
  if (!s.Decode(r)) return Status::Corruption("result schema");
  uint64_t rows;
  if (!r->GetU64(&rows)) return Status::Corruption("result row count");
  c->Init(s);
  c->rows = size_t(rows);
  for (size_t i = 0; i < s.size(); i++) {
    switch (s.at(i).type) {
      case Type::kInt64:
        c->i64[i].resize(c->rows);
        for (size_t k = 0; k < c->rows; k++) {
          if (!r->GetI64(&c->i64[i][k])) return Status::Corruption("result int column");
        }
        break;
      case Type::kDouble:
        c->f64[i].resize(c->rows);
        for (size_t k = 0; k < c->rows; k++) {
          if (!r->GetDouble(&c->f64[i][k])) return Status::Corruption("result double column");
        }
        break;
      case Type::kString:
        c->str[i].resize(c->rows);
        for (size_t k = 0; k < c->rows; k++) {
          if (!r->GetString(&c->str[i][k])) return Status::Corruption("result string column");
        }
        break;
    }
  }
  return Status::Ok();
}

}  // namespace

void EncodeScanResult(std::vector<uint8_t>* o, const ScanResult& res) {
  EncodeColumnar(o, res.rows);
  PutU32(o, uint32_t(res.aggregates.size()));
  for (const auto& a : res.aggregates) a.Encode(o);
  res.stats.Encode(o);
  PutU32(o, uint32_t(res.extents_completed.size()));
  for (uint64_t e : res.extents_completed) PutU64(o, e);
}

Status DecodeScanResult(Reader* r, ScanResult* out) {
  STRATA_RETURN_IF_ERROR(DecodeColumnar(r, &out->rows));
  uint32_t n;
  if (!r->GetU32(&n) || n > 256) return Status::Corruption("aggregate partial count");
  out->aggregates.resize(n);
  for (uint32_t i = 0; i < n; i++) {
    if (!out->aggregates[i].Decode(r)) return Status::Corruption("aggregate partial");
  }
  if (!out->stats.Decode(r)) return Status::Corruption("scan stats");
  if (!r->GetU32(&n) || n > (1u << 22)) return Status::Corruption("completed extent count");
  for (uint32_t i = 0; i < n; i++) {
    uint64_t e;
    if (!r->GetU64(&e)) return Status::Corruption("completed extent");
    out->extents_completed.push_back(e);
  }
  return Status::Ok();
}

void EncodeLoadBatch(std::vector<uint8_t>* o, const std::string& segment,
                     const Schema& s, const LoadBatch& b) {
  PutString(o, segment);
  s.Encode(o);
  PutU64(o, uint64_t(b.rows));
  for (size_t c = 0; c < s.size(); c++) {
    switch (s.at(c).type) {
      case Type::kInt64: for (size_t i = 0; i < b.rows; i++) PutI64(o, b.i64[c][i]); break;
      case Type::kDouble: for (size_t i = 0; i < b.rows; i++) PutDouble(o, b.f64[c][i]); break;
      case Type::kString: for (size_t i = 0; i < b.rows; i++) PutString(o, b.str[c][i]); break;
    }
  }
}

Status DecodeLoadBatch(Reader* r, std::string* segment, Schema* s, LoadBatch* b) {
  if (!r->GetString(segment) || !s->Decode(r)) return Status::Corruption("load header");
  uint64_t rows;
  if (!r->GetU64(&rows) || rows > (1ull << 32)) return Status::Corruption("load row count");
  b->rows = size_t(rows);
  b->i64.assign(s->size(), {});
  b->f64.assign(s->size(), {});
  b->str.assign(s->size(), {});
  for (size_t c = 0; c < s->size(); c++) {
    switch (s->at(c).type) {
      case Type::kInt64:
        b->i64[c].resize(b->rows);
        for (size_t i = 0; i < b->rows; i++) {
          if (!r->GetI64(&b->i64[c][i])) return Status::Corruption("load int column");
        }
        break;
      case Type::kDouble:
        b->f64[c].resize(b->rows);
        for (size_t i = 0; i < b->rows; i++) {
          if (!r->GetDouble(&b->f64[c][i])) return Status::Corruption("load double column");
        }
        break;
      case Type::kString:
        b->str[c].resize(b->rows);
        for (size_t i = 0; i < b->rows; i++) {
          if (!r->GetString(&b->str[c][i])) return Status::Corruption("load string column");
        }
        break;
    }
  }
  return Status::Ok();
}

void EncodeSegmentMeta(std::vector<uint8_t>* o, const SegmentMeta& m) {
  PutString(o, m.name);
  m.schema.Encode(o);
  PutU64(o, m.version);
  PutU64(o, m.next_extent_id);
  PutU32(o, uint32_t(m.extents.size()));
  for (const auto& e : m.extents) {
    PutU64(o, e.id); PutU64(o, e.rows); PutU64(o, e.bytes); PutU64(o, e.version);
  }
}

Status DecodeSegmentMeta(Reader* r, SegmentMeta* out) {
  uint32_t n;
  if (!r->GetString(&out->name) || !out->schema.Decode(r) ||
      !r->GetU64(&out->version) || !r->GetU64(&out->next_extent_id) || !r->GetU32(&n)) {
    return Status::Corruption("segment metadata");
  }
  if (n > (1u << 22)) return Status::Corruption("implausible extent count");
  for (uint32_t i = 0; i < n; i++) {
    ExtentMeta e;
    if (!r->GetU64(&e.id) || !r->GetU64(&e.rows) || !r->GetU64(&e.bytes) ||
        !r->GetU64(&e.version)) {
      return Status::Corruption("segment extent entry");
    }
    out->extents.push_back(e);
  }
  return Status::Ok();
}

}  // namespace strata
