#include "coordinator.h"

#include <algorithm>
#include <sstream>
#include <thread>

#include "../common/logging.h"

namespace strata {

Membership::Membership(std::vector<CellEndpoint> cells) : cells_(std::move(cells)) {
  for (const auto& c : cells_) state_[c.id] = State{};
}

const CellEndpoint* Membership::Find(const std::string& id) const {
  for (const auto& c : cells_) {
    if (c.id == id) return &c;
  }
  return nullptr;
}

void Membership::RecordSuccess(const std::string& id) {
  std::lock_guard<std::mutex> g(mu_);
  State& s = state_[id];
  s.consecutive_failures = 0;
  s.successes++;
}

void Membership::RecordFailure(const std::string& id) {
  std::lock_guard<std::mutex> g(mu_);
  State& s = state_[id];
  s.consecutive_failures++;
  s.failures++;
}

Membership::Health Membership::HealthOf(const std::string& id) const {
  std::lock_guard<std::mutex> g(mu_);
  auto it = state_.find(id);
  if (it == state_.end()) return Health::kDown;
  if (it->second.consecutive_failures == 0) return Health::kUp;
  // One failure is a suspicion, not a verdict: a single timeout during a
  // garbage-collection pause should not take a healthy cell out of rotation.
  return it->second.consecutive_failures < 3 ? Health::kSuspect : Health::kDown;
}

bool Membership::Usable(const std::string& id) const {
  return HealthOf(id) != Health::kDown;
}

std::string Membership::Describe() const {
  std::lock_guard<std::mutex> g(mu_);
  std::ostringstream os;
  for (size_t i = 0; i < cells_.size(); i++) {
    auto it = state_.find(cells_[i].id);
    const int cf = (it == state_.end()) ? 0 : it->second.consecutive_failures;
    const char* h = cf == 0 ? "up" : (cf < 3 ? "suspect" : "down");
    if (i) os << ", ";
    os << cells_[i].id << "=" << h;
  }
  return os.str();
}

// ---------------------------------------------------------------- coordinator

Coordinator::Coordinator(std::vector<CellEndpoint> cells, Options o)
    : members_(std::move(cells)), opt_(o) {}

Status Coordinator::CallCell(const std::string& cell_id, MsgType type,
                             const std::vector<uint8_t>& req,
                             std::vector<uint8_t>* reply) {
  const CellEndpoint* ep = members_.Find(cell_id);
  if (!ep) return Status::NotFound("unknown cell " + cell_id);

  CellClient c;
  Status s = CellClient::Connect(ep->endpoint, opt_.timeout_ms, &c);
  if (!s.ok()) { members_.RecordFailure(cell_id); return s; }
  s = c.Call(type, req, reply);
  if (!s.ok()) { members_.RecordFailure(cell_id); return s; }
  members_.RecordSuccess(cell_id);
  return Status::Ok();
}

Status Coordinator::PingAll(std::map<std::string, Status>* out) {
  for (const auto& c : members_.cells()) {
    std::vector<uint8_t> reply;
    Status s = CallCell(c.id, MsgType::kPing, {}, &reply);
    if (s.ok()) {
      Reader r{Slice(reply)};
      s = DecodeStatus(&r);
    }
    (*out)[c.id] = s;
  }
  return Status::Ok();
}

Status Coordinator::CreateSegment(const std::string& segment, const Schema& s) {
  std::vector<uint8_t> req;
  PutString(&req, segment);
  s.Encode(&req);

  int created = 0;
  std::string last_error;
  for (const auto& c : members_.cells()) {
    std::vector<uint8_t> reply;
    Status st = CallCell(c.id, MsgType::kCreateSegment, req, &reply);
    if (st.ok()) {
      Reader r{Slice(reply)};
      st = DecodeStatus(&r);
    }
    // "Already exists" makes the operation idempotent, which matters because a
    // create that half applied must be safe to repeat.
    if (st.ok() || st.message().find("already exists") != std::string::npos) {
      created++;
      continue;
    }
    last_error = c.id + ": " + st.ToString();
    LOG_WARN << "create segment failed on " << c.id << ": " << st.ToString();
  }
  if (created == 0) {
    return Status::Unavailable("no cell accepted the segment; last error: " + last_error);
  }
  return Status::Ok();
}

Status Coordinator::Load(const std::string& segment, const Schema& s,
                         const LoadBatch& batch, uint32_t partitions,
                         uint32_t replication, ClusterMap* out) {
  const size_t ncells = members_.cells().size();
  if (ncells == 0) return Status::InvalidArgument("no cells configured");
  if (partitions == 0) return Status::InvalidArgument("partition count must be positive");
  if (replication == 0 || replication > ncells) {
    return Status::InvalidArgument("replication must be between 1 and the cell count");
  }

  out->segment = segment;
  out->schema = s;
  out->partitions.clear();

  const size_t rows_per = (batch.rows + partitions - 1) / std::max<uint32_t>(partitions, 1);

  for (uint32_t p = 0; p < partitions; p++) {
    const size_t begin = std::min(batch.rows, size_t(p) * rows_per);
    const size_t end = std::min(batch.rows, begin + rows_per);
    if (begin >= end) continue;

    // Slice the batch for this partition.
    LoadBatch slice;
    slice.rows = end - begin;
    slice.i64.resize(s.size());
    slice.f64.resize(s.size());
    slice.str.resize(s.size());
    for (size_t c = 0; c < s.size(); c++) {
      switch (s.at(c).type) {
        case Type::kInt64:
          slice.i64[c].assign(batch.i64[c].begin() + long(begin), batch.i64[c].begin() + long(end));
          break;
        case Type::kDouble:
          slice.f64[c].assign(batch.f64[c].begin() + long(begin), batch.f64[c].begin() + long(end));
          break;
        case Type::kString:
          slice.str[c].assign(batch.str[c].begin() + long(begin), batch.str[c].begin() + long(end));
          break;
      }
    }

    std::vector<uint8_t> req;
    EncodeLoadBatch(&req, segment, s, slice);

    Partition part;
    part.id = p;
    const std::vector<size_t> targets = PlaceReplicas(p, ncells, replication);
    for (size_t t : targets) {
      const CellEndpoint& cell = members_.cells()[t];
      std::vector<uint8_t> reply;
      Status st = CallCell(cell.id, MsgType::kLoad, req, &reply);
      if (st.ok()) {
        Reader r{Slice(reply)};
        st = DecodeStatus(&r);
        if (st.ok()) {
          uint32_t n = 0;
          Replica rep;
          rep.cell_id = cell.id;
          if (!r.GetU32(&n)) return Status::Corruption("load reply extent count");
          for (uint32_t i = 0; i < n; i++) {
            uint64_t id;
            if (!r.GetU64(&id)) return Status::Corruption("load reply extent");
            rep.extents.push_back(id);
          }
          part.replicas.push_back(std::move(rep));
          continue;
        }
      }
      LOG_WARN << "load of partition " << p << " to " << cell.id << " failed: "
               << st.ToString();
    }
    if (part.replicas.empty()) {
      return Status::Unavailable("partition " + std::to_string(p) +
                                 " could not be written to any cell");
    }
    out->partitions.push_back(std::move(part));
  }
  return Status::Ok();
}

void MergeScanResult(ScanResult* into, const ScanResult& part) {
  if (into->rows.schema.size() == 0 && part.rows.schema.size() > 0) {
    into->rows.Init(part.rows.schema);
  }
  for (size_t c = 0; c < part.rows.schema.size(); c++) {
    switch (part.rows.schema.at(c).type) {
      case Type::kInt64:
        into->rows.i64[c].insert(into->rows.i64[c].end(), part.rows.i64[c].begin(),
                                 part.rows.i64[c].end());
        break;
      case Type::kDouble:
        into->rows.f64[c].insert(into->rows.f64[c].end(), part.rows.f64[c].begin(),
                                 part.rows.f64[c].end());
        break;
      case Type::kString:
        into->rows.str[c].insert(into->rows.str[c].end(), part.rows.str[c].begin(),
                                 part.rows.str[c].end());
        break;
    }
  }
  into->rows.rows += part.rows.rows;

  if (into->aggregates.empty() && !part.aggregates.empty()) {
    into->aggregates.resize(part.aggregates.size());
    for (size_t i = 0; i < part.aggregates.size(); i++) {
      into->aggregates[i].kind = part.aggregates[i].kind;
    }
  }
  for (size_t i = 0; i < part.aggregates.size() && i < into->aggregates.size(); i++) {
    into->aggregates[i].Merge(part.aggregates[i]);
  }
  into->stats.Merge(part.stats);
  into->extents_completed.insert(into->extents_completed.end(),
                                 part.extents_completed.begin(),
                                 part.extents_completed.end());
}

Status Coordinator::Scan(const ClusterMap& map, const ScanRequest& req,
                         ScanResult* out, CoordStats* cstats) {
  // Which replica each partition should currently be read from. A partition
  // advances to its next replica only when the one it was using failed.
  std::vector<size_t> choice(map.partitions.size(), 0);
  std::vector<bool> done(map.partitions.size(), false);
  size_t remaining = map.partitions.size();

  for (int attempt = 0; attempt < opt_.max_attempts && remaining > 0; attempt++) {
    if (cstats) cstats->attempts++;

    // Group the outstanding partitions by the cell they are currently assigned
    // to, so each cell gets one request covering all of its work.
    std::map<std::string, CellTask> tasks;
    for (size_t i = 0; i < map.partitions.size(); i++) {
      if (done[i]) continue;
      const Partition& p = map.partitions[i];
      if (choice[i] >= p.replicas.size()) {
        return Status::Unavailable("partition " + std::to_string(p.id) +
                                   " has no reachable replica left");
      }
      const Replica& r = p.replicas[choice[i]];
      if (!members_.Usable(r.cell_id) && choice[i] + 1 < p.replicas.size()) {
        // Skip a cell already known to be down rather than spending a timeout
        // rediscovering it.
        choice[i]++;
        if (cstats) cstats->partitions_failed_over++;
      }
      const Replica& use = p.replicas[choice[i]];
      CellTask& t = tasks[use.cell_id];
      t.cell_id = use.cell_id;
      t.extents.insert(t.extents.end(), use.extents.begin(), use.extents.end());
      t.partitions.push_back(uint32_t(i));
    }
    if (tasks.empty()) break;

    struct Outcome {
      std::string cell_id;
      Status status;
      ScanResult result;
      std::vector<uint32_t> partitions;
    };
    std::vector<Outcome> outcomes(tasks.size());

    auto run = [&](size_t idx, const CellTask& t) {
      Outcome& o = outcomes[idx];
      o.cell_id = t.cell_id;
      o.partitions = t.partitions;

      ScanRequest sub;
      sub.table = req.table;
      sub.projection = req.projection;
      sub.aggregates = req.aggregates;
      sub.limit = req.limit;
      sub.cache = req.cache;
      sub.request_id = req.request_id;
      sub.extents = t.extents;
      if (req.filter) {
        // Re-encode and re-decode so each cell gets an independent tree; Expr
        // is move-only and is consumed by the encoder otherwise.
        std::vector<uint8_t> tmp;
        req.filter->Encode(&tmp);
        Reader rr{Slice(tmp)};
        Schema dummy;
        Status ds = Expr::Decode(&rr, dummy, &sub.filter);
        if (!ds.ok()) { o.status = ds; return; }
      }

      std::vector<uint8_t> payload;
      EncodeScanRequest(&payload, sub);
      std::vector<uint8_t> reply;
      Status s = CallCell(t.cell_id, MsgType::kScan, payload, &reply);
      if (!s.ok()) { o.status = s; return; }
      Reader r{Slice(reply)};
      s = DecodeStatus(&r);
      if (!s.ok()) { o.status = s; return; }
      o.status = DecodeScanResult(&r, &o.result);
    };

    std::vector<CellTask> list;
    for (auto& kv : tasks) list.push_back(kv.second);

    if (opt_.parallel && list.size() > 1) {
      std::vector<std::thread> threads;
      threads.reserve(list.size());
      for (size_t i = 0; i < list.size(); i++) {
        threads.emplace_back([&, i] { run(i, list[i]); });
      }
      for (auto& t : threads) t.join();
    } else {
      for (size_t i = 0; i < list.size(); i++) run(i, list[i]);
    }

    for (auto& o : outcomes) {
      if (cstats) cstats->cell_requests++;
      if (o.status.ok()) {
        MergeScanResult(out, o.result);
        for (uint32_t pi : o.partitions) {
          if (!done[pi]) { done[pi] = true; remaining--; }
        }
        continue;
      }

      if (cstats) {
        cstats->cell_failures++;
        cstats->failed_cells.push_back(o.cell_id + ": " + o.status.ToString());
      }

      // A caller error will fail identically everywhere, so failing over would
      // just multiply the same error by the replication factor.
      const bool worth_retrying = o.status.retryable() ||
                                  o.status.code() == Code::kCorruption ||
                                  o.status.code() == Code::kNotFound;
      if (!worth_retrying) {
        return Status(o.status.code(),
                      "cell " + o.cell_id + ": " + o.status.message());
      }

      LOG_WARN << "cell " << o.cell_id << " failed (" << o.status.ToString()
               << "); failing " << o.partitions.size() << " partition(s) over to a mirror";
      for (uint32_t pi : o.partitions) {
        if (!done[pi]) {
          choice[pi]++;
          if (cstats) cstats->partitions_failed_over++;
        }
      }
    }
  }

  if (remaining > 0) {
    return Status::Unavailable(std::to_string(remaining) +
                               " partition(s) could not be scanned at any replica");
  }

  // Each cell applied the limit to its own extents, so the merged result can
  // hold up to limit rows per cell. The query asked for limit rows in total.
  if (req.limit > 0 && out->rows.rows > req.limit) {
    out->rows.Truncate(size_t(req.limit));
  }
  return Status::Ok();
}

}  // namespace strata
