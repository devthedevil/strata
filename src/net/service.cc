#include "service.h"

#include <cstring>

#include "../common/logging.h"
#include "protocol.h"

namespace strata {

namespace {
std::vector<uint8_t> Reply(const Status& s) {
  std::vector<uint8_t> o;
  EncodeStatus(&o, s);
  return o;
}
}  // namespace

RequestHandler MakeCellHandler(Cell* cell) {
  return [cell](MsgType type, Reader* r) -> std::vector<uint8_t> {

    switch (type) {
      case MsgType::kPing: {
        std::vector<uint8_t> o = Reply(Status::Ok());
        PutString(&o, cell->id());
        return o;
      }

      case MsgType::kStatus: {
        std::vector<uint8_t> o = Reply(Status::Ok());
        PutString(&o, cell->id());
        const auto segs = cell->ListSegments();
        PutU32(&o, uint32_t(segs.size()));
        for (const auto& n : segs) {
          SegmentMeta m;
          if (!cell->DescribeSegment(n, &m).ok()) continue;
          PutString(&o, n);
          PutU64(&o, m.Rows());
          PutU64(&o, m.Bytes());
          PutU32(&o, uint32_t(m.extents.size()));
        }
        PutString(&o, cell->failpoints().Describe());
        return o;
      }

      case MsgType::kListSegments: {
        std::vector<uint8_t> o = Reply(Status::Ok());
        const auto segs = cell->ListSegments();
        PutU32(&o, uint32_t(segs.size()));
        for (const auto& n : segs) PutString(&o, n);
        return o;
      }

      case MsgType::kCreateSegment: {
        std::string name;
        Schema sc;
        if (!r->GetString(&name) || !sc.Decode(r)) {
          return Reply(Status::Corruption("malformed create-segment request"));
        }
        return Reply(cell->CreateSegment(name, sc));
      }

      case MsgType::kDropSegment: {
        std::string name;
        if (!r->GetString(&name)) return Reply(Status::Corruption("malformed drop request"));
        return Reply(cell->DropSegment(name));
      }

      case MsgType::kDescribeSegment: {
        std::string name;
        if (!r->GetString(&name)) return Reply(Status::Corruption("malformed describe request"));
        SegmentMeta m;
        Status st = cell->DescribeSegment(name, &m);
        std::vector<uint8_t> o = Reply(st);
        if (st.ok()) EncodeSegmentMeta(&o, m);
        return o;
      }

      case MsgType::kLoad: {
        std::string seg;
        Schema sc;
        LoadBatch b;
        Status st = DecodeLoadBatch(r, &seg, &sc, &b);
        if (!st.ok()) return Reply(st);
        std::vector<uint64_t> written;
        st = cell->Load(seg, b, &written);
        std::vector<uint8_t> o = Reply(st);
        if (st.ok()) {
          PutU32(&o, uint32_t(written.size()));
          for (uint64_t e : written) PutU64(&o, e);
        }
        return o;
      }

      case MsgType::kCreateFile: {
        std::string seg;
        uint64_t count, rows_hint;
        if (!r->GetString(&seg) || !r->GetU64(&count) || !r->GetU64(&rows_hint)) {
          return Reply(Status::Corruption("malformed create-file request"));
        }
        uint64_t saved = 0;
        std::vector<uint64_t> extents;
        Status st = cell->CreateFile(seg, count, rows_hint, &saved, &extents);
        std::vector<uint8_t> o = Reply(st);
        if (st.ok()) {
          PutU64(&o, saved);
          PutU32(&o, uint32_t(extents.size()));
          for (uint64_t e : extents) PutU64(&o, e);
        }
        return o;
      }

      case MsgType::kScan: {
        ScanRequest req;
        Status st = DecodeScanRequest(r, &req);
        if (!st.ok()) return Reply(st);
        ScanResult res;
        st = cell->Scan(req, &res);
        std::vector<uint8_t> o = Reply(st);
        if (st.ok()) EncodeScanResult(&o, res);
        return o;
      }

      case MsgType::kBackupPlan: {
        std::string seg;
        uint64_t since;
        if (!r->GetString(&seg) || !r->GetU64(&since)) {
          return Reply(Status::Corruption("malformed backup request"));
        }
        Cell::BackupPlan plan;
        Status st = cell->PlanBackup(seg, since, &plan);
        std::vector<uint8_t> o = Reply(st);
        if (st.ok()) {
          PutU64(&o, plan.segment_version);
          PutU64(&o, plan.bytes_changed);
          PutU64(&o, plan.bytes_total);
          PutU32(&o, uint32_t(plan.changed.size()));
          for (const auto& e : plan.changed) {
            PutU64(&o, e.id); PutU64(&o, e.rows); PutU64(&o, e.bytes); PutU64(&o, e.version);
          }
        }
        return o;
      }

      case MsgType::kFetchExtent: {
        std::string seg;
        uint64_t id;
        if (!r->GetString(&seg) || !r->GetU64(&id)) {
          return Reply(Status::Corruption("malformed fetch request"));
        }
        std::vector<uint8_t> raw;
        Status st = cell->ReadExtentRaw(seg, id, &raw);
        std::vector<uint8_t> o = Reply(st);
        if (st.ok()) {
          PutU32(&o, uint32_t(raw.size()));
          PutBytes(&o, raw.data(), raw.size());
        }
        return o;
      }

      case MsgType::kMetrics: {
        std::vector<uint8_t> o = Reply(Status::Ok());
        PutString(&o, cell->MetricsText());
        return o;
      }

      case MsgType::kFailpoint: {
        std::string name;
        double p = 0;
        uint64_t bits;
        if (!r->GetString(&name) || !r->GetU64(&bits)) {
          return Reply(Status::Corruption("malformed failpoint request"));
        }
        memcpy(&p, &bits, 8);
        if (name == "disarm_all") {
          cell->failpoints().DisarmAll();
          LOG_WARN << "all failpoints disarmed";
          return Reply(Status::Ok());
        }
        Failpoint f;
        if (!ParseFailpoint(name, &f)) {
          return Reply(Status::InvalidArgument("unknown failpoint " + name));
        }
        cell->failpoints().Arm(f, p);
        LOG_WARN << "failpoint " << name << " armed at probability " << p;
        return Reply(Status::Ok());
      }

      case MsgType::kLogLevel: {
        std::string l;
        if (!r->GetString(&l)) return Reply(Status::Corruption("malformed log-level request"));
        if (l == "debug") SetLogLevel(LogLevel::kDebug);
        else if (l == "info") SetLogLevel(LogLevel::kInfo);
        else if (l == "warn") SetLogLevel(LogLevel::kWarn);
        else if (l == "error") SetLogLevel(LogLevel::kError);
        else return Reply(Status::InvalidArgument("unknown log level " + l));
        return Reply(Status::Ok());
      }
    }
    return Reply(Status::InvalidArgument("unknown message type"));
    };
}

}  // namespace strata
