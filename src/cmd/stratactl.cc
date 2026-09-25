// stratactl: operator and client CLI for a Strata cluster.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <map>
#include <string>

#include "../cluster/coordinator.h"
#include "../common/logging.h"
#include "dataset.h"

using namespace strata;

namespace {

void Usage() {
  fprintf(stderr,
      "usage: stratactl --cells LIST <command> [options]\n"
      "\n"
      "  --cells LIST     comma separated id=host:port, e.g. c0=127.0.0.1:7001,c1=...\n"
      "  --timeout-ms N   per-cell deadline (default 5000)\n"
      "\n"
      "commands:\n"
      "  ping                                     probe every cell\n"
      "  status                                   per-cell segment summary\n"
      "  create   --segment S [--columns SPEC]    create a segment on every cell\n"
      "  load     --segment S --rows N [--partitions P] [--replication R] --map FILE\n"
      "  scan     --map FILE [--select COLS] [--agg LIST] [--where EXPR]\n"
      "           [--limit N] [--no-cache] [--repeat N]\n"
      "  createfile --segment S --cell ID --extents N [--rows-hint R]\n"
      "  backup   --segment S --cell ID [--since V]\n"
      "  failpoint --cell ID --name NAME --prob P\n"
      "  metrics  --cell ID\n"
      "  loglevel --cell ID --level L\n"
      "\n"
      "  COLS  comma separated column names, or * for all\n"
      "  LIST  comma separated aggregates: count(*), sum(c), min(c), max(c), avg(c)\n"
      "  EXPR  terms joined by AND or OR, each 'col OP literal';\n"
      "        OP is one of = != < <= > >= ~   (~ is a string prefix match)\n");
}

std::vector<std::string> Split(const std::string& s, char sep) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == sep) { out.push_back(cur); cur.clear(); }
    else cur.push_back(c);
  }
  if (!cur.empty() || !s.empty()) out.push_back(cur);
  return out;
}

std::string Trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t");
  if (a == std::string::npos) return "";
  size_t b = s.find_last_not_of(" \t");
  return s.substr(a, b - a + 1);
}

bool ParseCells(const std::string& spec, std::vector<CellEndpoint>* out) {
  for (const auto& part : Split(spec, ',')) {
    const std::string p = Trim(part);
    if (p.empty()) continue;
    const size_t eq = p.find('=');
    if (eq == std::string::npos) return false;
    out->push_back({p.substr(0, eq), p.substr(eq + 1)});
  }
  return !out->empty();
}

bool ParseColumnSpec(const std::string& spec, Schema* s) {
  for (const auto& part : Split(spec, ',')) {
    const std::string p = Trim(part);
    if (p.empty()) continue;
    const size_t colon = p.find(':');
    if (colon == std::string::npos) return false;
    Type t;
    if (!ParseType(p.substr(colon + 1), &t)) return false;
    s->Add(p.substr(0, colon), t);
  }
  return s->size() > 0;
}

// Minimal predicate syntax. The full SQL surface lives in the Java tier; this
// exists so an operator can reproduce a query by hand without one.
Status ParseWhere(const std::string& expr, const Schema& schema,
                  std::unique_ptr<Expr>* out) {
  const std::string e = Trim(expr);
  if (e.empty()) { *out = Expr::True(); return Status::Ok(); }

  // Split on the top-level connective. Mixing AND and OR without parentheses is
  // rejected rather than guessing a precedence the user did not write.
  auto find_conn = [&](const std::string& word, std::vector<std::string>* parts) {
    size_t pos = 0, last = 0;
    const std::string pat = " " + word + " ";
    bool found = false;
    while ((pos = e.find(pat, last)) != std::string::npos) {
      parts->push_back(e.substr(last, pos - last));
      last = pos + pat.size();
      found = true;
    }
    if (found) parts->push_back(e.substr(last));
    return found;
  };

  std::vector<std::string> ands, ors;
  const bool has_and = find_conn("AND", &ands);
  const bool has_or = find_conn("OR", &ors);
  if (has_and && has_or) {
    return Status::NotSupported("mixing AND and OR needs parentheses, which this "
                                "CLI parser does not implement; use the Java client");
  }

  if (has_and || has_or) {
    const std::vector<std::string>& parts = has_and ? ands : ors;
    std::vector<std::unique_ptr<Expr>> kids;
    for (const auto& p : parts) {
      std::unique_ptr<Expr> k;
      STRATA_RETURN_IF_ERROR(ParseWhere(p, schema, &k));
      kids.push_back(std::move(k));
    }
    *out = has_and ? Expr::And(std::move(kids)) : Expr::Or(std::move(kids));
    return Status::Ok();
  }

  static const std::pair<const char*, Op> kOps[] = {
      {"!=", Op::kNe}, {"<=", Op::kLe}, {">=", Op::kGe},
      {"=", Op::kEq},  {"<", Op::kLt},  {">", Op::kGt}, {"~", Op::kPrefix},
  };
  for (const auto& kv : kOps) {
    const size_t pos = e.find(kv.first);
    if (pos == std::string::npos) continue;
    const std::string col = Trim(e.substr(0, pos));
    const std::string lit = Trim(e.substr(pos + strlen(kv.first)));
    const int idx = schema.IndexOf(col);
    if (idx < 0) return Status::InvalidArgument("unknown column in predicate: " + col);
    if (kv.second == Op::kPrefix) {
      *out = Expr::Prefix(idx, lit);
      return Status::Ok();
    }
    Value v;
    switch (schema.at(size_t(idx)).type) {
      case Type::kInt64: v = Value::Int(strtoll(lit.c_str(), nullptr, 10)); break;
      case Type::kDouble: v = Value::Dbl(strtod(lit.c_str(), nullptr)); break;
      case Type::kString: v = Value::Str(lit); break;
    }
    *out = Expr::Cmp(kv.second, idx, std::move(v));
    return Status::Ok();
  }
  return Status::InvalidArgument("cannot parse predicate term: " + e);
}

Status ParseAggregates(const std::string& spec, const Schema& s,
                       std::vector<Aggregate>* out) {
  for (const auto& part : Split(spec, ',')) {
    const std::string p = Trim(part);
    if (p.empty()) continue;
    const size_t open = p.find('(');
    const size_t close = p.find(')');
    if (open == std::string::npos || close == std::string::npos || close < open) {
      return Status::InvalidArgument("malformed aggregate: " + p);
    }
    std::string fn = p.substr(0, open);
    const std::string arg = Trim(p.substr(open + 1, close - open - 1));
    for (auto& c : fn) c = char(toupper(c));

    Aggregate a;
    if (fn == "COUNT") a.kind = AggKind::kCount;
    else if (fn == "SUM") a.kind = AggKind::kSum;
    else if (fn == "MIN") a.kind = AggKind::kMin;
    else if (fn == "MAX") a.kind = AggKind::kMax;
    else if (fn == "AVG") a.kind = AggKind::kAvg;
    else return Status::InvalidArgument("unknown aggregate: " + fn);

    if (arg == "*") {
      if (a.kind != AggKind::kCount) {
        return Status::InvalidArgument(fn + "(*) is not meaningful");
      }
      a.column = -1;
    } else {
      a.column = s.IndexOf(arg);
      if (a.column < 0) return Status::InvalidArgument("unknown column: " + arg);
    }
    out->push_back(a);
  }
  return Status::Ok();
}

double Now() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void PrintRows(const ColumnarResult& c, size_t max_rows) {
  for (size_t i = 0; i < c.schema.size(); i++) {
    printf("%s%s", i ? "\t" : "", c.schema.at(i).name.c_str());
  }
  printf("\n");
  const size_t n = std::min(c.rows, max_rows);
  for (size_t r = 0; r < n; r++) {
    for (size_t i = 0; i < c.schema.size(); i++) {
      if (i) printf("\t");
      switch (c.schema.at(i).type) {
        case Type::kInt64: printf("%lld", (long long)c.i64[i][r]); break;
        case Type::kDouble: printf("%.2f", c.f64[i][r]); break;
        case Type::kString: printf("%s", c.str[i][r].c_str()); break;
      }
    }
    printf("\n");
  }
  if (c.rows > n) printf("... %zu more row(s)\n", c.rows - n);
}

void PrintScanStats(const ScanStats& s, const CoordStats& cs, double secs) {
  printf("\n");
  printf("  elapsed            %.3f s\n", secs);
  printf("  units              %llu scanned, %llu pruned by zone maps (%.1f%%)\n",
         (unsigned long long)s.units_total, (unsigned long long)s.units_pruned,
         s.units_total ? 100.0 * double(s.units_pruned) / double(s.units_total) : 0.0);
  printf("  rows               %llu scanned, %llu qualified\n",
         (unsigned long long)s.rows_scanned, (unsigned long long)s.rows_qualified);
  printf("  bytes eligible     %llu\n", (unsigned long long)s.bytes_eligible);
  printf("  bytes read         %llu\n", (unsigned long long)s.bytes_read);
  printf("  bytes returned     %llu\n", (unsigned long long)s.bytes_returned);
  printf("  offload efficiency %.2f%%\n", 100.0 * s.OffloadEfficiency());
  printf("  cache              %llu hits, %llu misses\n",
         (unsigned long long)s.cache_hits, (unsigned long long)s.cache_misses);
  printf("  cell requests      %llu (%llu failed, %llu partition failovers, %llu attempts)\n",
         (unsigned long long)cs.cell_requests, (unsigned long long)cs.cell_failures,
         (unsigned long long)cs.partitions_failed_over, (unsigned long long)cs.attempts);
  for (const auto& f : cs.failed_cells) printf("    failure: %s\n", f.c_str());
}

int Fail(const Status& s) {
  fprintf(stderr, "error: %s\n", s.ToString().c_str());
  return 1;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) { Usage(); return 2; }

  std::string cells_spec, cmd, segment, columns, map_path, select, agg_spec, where;
  std::string cell_id, fp_name, level;
  uint64_t rows = 0, extents = 0, rows_hint = 1000, since = 0, limit = 0;
  uint32_t partitions = 0, replication = 2, repeat = 1;
  int timeout_ms = 5000;
  double prob = 1.0;
  bool no_cache = false;

  for (int i = 1; i < argc; i++) {
    const std::string a = argv[i];
    auto next = [&](const char* n) -> std::string {
      if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", n); exit(2); }
      return argv[++i];
    };
    if (a == "--cells") cells_spec = next("--cells");
    else if (a == "--timeout-ms") timeout_ms = atoi(next("--timeout-ms").c_str());
    else if (a == "--segment") segment = next("--segment");
    else if (a == "--columns") columns = next("--columns");
    else if (a == "--map") map_path = next("--map");
    else if (a == "--select") select = next("--select");
    else if (a == "--agg") agg_spec = next("--agg");
    else if (a == "--where") where = next("--where");
    else if (a == "--limit") limit = strtoull(next("--limit").c_str(), nullptr, 10);
    else if (a == "--rows") rows = strtoull(next("--rows").c_str(), nullptr, 10);
    else if (a == "--partitions") partitions = uint32_t(atoi(next("--partitions").c_str()));
    else if (a == "--replication") replication = uint32_t(atoi(next("--replication").c_str()));
    else if (a == "--extents") extents = strtoull(next("--extents").c_str(), nullptr, 10);
    else if (a == "--rows-hint") rows_hint = strtoull(next("--rows-hint").c_str(), nullptr, 10);
    else if (a == "--since") since = strtoull(next("--since").c_str(), nullptr, 10);
    else if (a == "--cell") cell_id = next("--cell");
    else if (a == "--name") fp_name = next("--name");
    else if (a == "--prob") prob = strtod(next("--prob").c_str(), nullptr);
    else if (a == "--level") level = next("--level");
    else if (a == "--repeat") repeat = uint32_t(atoi(next("--repeat").c_str()));
    else if (a == "--no-cache") no_cache = true;
    else if (a == "-h" || a == "--help") { Usage(); return 0; }
    else if (a[0] == '-') { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    else if (cmd.empty()) cmd = a;
    else { fprintf(stderr, "unexpected argument %s\n", a.c_str()); return 2; }
  }

  if (cmd.empty()) { Usage(); return 2; }
  std::vector<CellEndpoint> cells;
  if (!ParseCells(cells_spec, &cells)) {
    fprintf(stderr, "--cells is required, e.g. --cells c0=127.0.0.1:7001\n");
    return 2;
  }

  Coordinator::Options co;
  co.timeout_ms = timeout_ms;
  Coordinator coord(cells, co);

  auto call_one = [&](const std::string& id, MsgType t, const std::vector<uint8_t>& req,
                      std::vector<uint8_t>* reply) -> Status {
    const CellEndpoint* ep = coord.membership().Find(id);
    if (!ep) return Status::NotFound("unknown cell " + id);
    CellClient c;
    STRATA_RETURN_IF_ERROR(CellClient::Connect(ep->endpoint, timeout_ms, &c));
    return c.Call(t, req, reply);
  };

  if (cmd == "ping") {
    std::map<std::string, Status> res;
    coord.PingAll(&res);
    int bad = 0;
    for (const auto& kv : res) {
      printf("%-12s %s\n", kv.first.c_str(), kv.second.ok() ? "up" : kv.second.ToString().c_str());
      if (!kv.second.ok()) bad++;
    }
    return bad == 0 ? 0 : 1;
  }

  if (cmd == "status") {
    for (const auto& c : cells) {
      std::vector<uint8_t> reply;
      Status s = call_one(c.id, MsgType::kStatus, {}, &reply);
      if (!s.ok()) { printf("%-12s unreachable: %s\n", c.id.c_str(), s.ToString().c_str()); continue; }
      Reader r{Slice(reply)};
      s = DecodeStatus(&r);
      if (!s.ok()) { printf("%-12s %s\n", c.id.c_str(), s.ToString().c_str()); continue; }
      std::string id;
      uint32_t n;
      r.GetString(&id);
      r.GetU32(&n);
      printf("%s (%s)\n", c.id.c_str(), id.c_str());
      for (uint32_t i = 0; i < n; i++) {
        std::string name;
        uint64_t rws = 0, byts = 0;
        uint32_t ext = 0;
        r.GetString(&name); r.GetU64(&rws); r.GetU64(&byts); r.GetU32(&ext);
        printf("   segment %-16s %10llu rows  %10llu bytes  %5u extents\n",
               name.c_str(), (unsigned long long)rws, (unsigned long long)byts, ext);
      }
      std::string fp;
      if (r.GetString(&fp)) printf("   failpoints: %s\n", fp.c_str());
    }
    return 0;
  }

  if (cmd == "create") {
    if (segment.empty()) { fprintf(stderr, "--segment is required\n"); return 2; }
    Schema s;
    if (columns.empty()) s = OrdersSchema();
    else if (!ParseColumnSpec(columns, &s)) {
      fprintf(stderr, "--columns must look like name:type,name:type\n");
      return 2;
    }
    Status st = coord.CreateSegment(segment, s);
    if (!st.ok()) return Fail(st);
    printf("created segment %s with %zu column(s) on %zu cell(s)\n",
           segment.c_str(), s.size(), cells.size());
    return 0;
  }

  if (cmd == "load") {
    if (segment.empty() || rows == 0 || map_path.empty()) {
      fprintf(stderr, "load needs --segment, --rows and --map\n");
      return 2;
    }
    if (partitions == 0) partitions = uint32_t(cells.size() * 2);
    const Schema s = OrdersSchema();
    printf("generating %llu rows...\n", (unsigned long long)rows);
    LoadBatch b = GenerateOrders(rows);
    const double t0 = Now();
    ClusterMap map;
    Status st = coord.Load(segment, s, b, partitions, replication, &map);
    if (!st.ok()) return Fail(st);
    const double dt = Now() - t0;
    st = map.Save(map_path);
    if (!st.ok()) return Fail(st);
    printf("loaded %llu rows into %zu partition(s), replication %zu, in %.2f s (%.0f rows/s)\n",
           (unsigned long long)rows, map.partitions.size(), map.ReplicationFactor(), dt,
           dt > 0 ? double(rows) / dt : 0.0);
    printf("cluster map written to %s\n", map_path.c_str());
    return 0;
  }

  if (cmd == "scan") {
    if (map_path.empty()) { fprintf(stderr, "--map is required\n"); return 2; }
    ClusterMap map;
    Status st = ClusterMap::Load(map_path, &map);
    if (!st.ok()) return Fail(st);

    ScanRequest req;
    req.table = map.segment;
    req.limit = limit;
    req.cache = no_cache ? CachePolicy::kNone : CachePolicy::kDefault;

    if (!agg_spec.empty()) {
      st = ParseAggregates(agg_spec, map.schema, &req.aggregates);
      if (!st.ok()) return Fail(st);
    } else {
      if (select.empty() || select == "*") {
        for (size_t i = 0; i < map.schema.size(); i++) req.projection.push_back(int(i));
      } else {
        for (const auto& c : Split(select, ',')) {
          const int idx = map.schema.IndexOf(Trim(c));
          if (idx < 0) return Fail(Status::InvalidArgument("unknown column: " + Trim(c)));
          req.projection.push_back(idx);
        }
      }
    }
    if (!where.empty()) {
      st = ParseWhere(where, map.schema, &req.filter);
      if (!st.ok()) return Fail(st);
      printf("predicate: %s\n", req.filter->ToString(map.schema).c_str());
    }

    for (uint32_t k = 0; k < std::max<uint32_t>(repeat, 1); k++) {
      ScanResult res;
      CoordStats cs;
      const double t0 = Now();
      st = coord.Scan(map, req, &res, &cs);
      const double dt = Now() - t0;
      if (!st.ok()) return Fail(st);

      if (repeat > 1) printf("\n--- run %u ---\n", k + 1);
      if (!res.aggregates.empty()) {
        for (size_t i = 0; i < res.aggregates.size(); i++) {
          printf("%-24s %s\n", req.aggregates[i].ToString(map.schema).c_str(),
                 res.aggregates[i].Final().ToString().c_str());
        }
      } else {
        PrintRows(res.rows, limit ? limit : 20);
      }
      PrintScanStats(res.stats, cs, dt);
    }
    return 0;
  }

  if (cmd == "createfile") {
    if (segment.empty() || cell_id.empty() || extents == 0) {
      fprintf(stderr, "createfile needs --segment, --cell and --extents\n");
      return 2;
    }
    std::vector<uint8_t> req;
    PutString(&req, segment);
    PutU64(&req, extents);
    PutU64(&req, rows_hint);
    std::vector<uint8_t> reply;
    Status s = call_one(cell_id, MsgType::kCreateFile, req, &reply);
    if (!s.ok()) return Fail(s);
    Reader r{Slice(reply)};
    s = DecodeStatus(&r);
    if (!s.ok()) return Fail(s);
    uint64_t saved;
    uint32_t n;
    r.GetU64(&saved);
    r.GetU32(&n);
    printf("formatted %u extent(s) at %s without shipping %llu bytes over the interconnect\n",
           n, cell_id.c_str(), (unsigned long long)saved);
    return 0;
  }

  if (cmd == "backup") {
    if (segment.empty() || cell_id.empty()) {
      fprintf(stderr, "backup needs --segment and --cell\n");
      return 2;
    }
    std::vector<uint8_t> req;
    PutString(&req, segment);
    PutU64(&req, since);
    std::vector<uint8_t> reply;
    Status s = call_one(cell_id, MsgType::kBackupPlan, req, &reply);
    if (!s.ok()) return Fail(s);
    Reader r{Slice(reply)};
    s = DecodeStatus(&r);
    if (!s.ok()) return Fail(s);
    uint64_t ver, changed_bytes, total_bytes;
    uint32_t n;
    r.GetU64(&ver); r.GetU64(&changed_bytes); r.GetU64(&total_bytes); r.GetU32(&n);
    printf("segment %s at version %llu on %s\n", segment.c_str(),
           (unsigned long long)ver, cell_id.c_str());
    printf("  %u extent(s) changed since version %llu\n", n, (unsigned long long)since);
    printf("  %llu of %llu bytes need shipping (%.1f%% avoided)\n",
           (unsigned long long)changed_bytes, (unsigned long long)total_bytes,
           total_bytes ? 100.0 * (1.0 - double(changed_bytes) / double(total_bytes)) : 0.0);
    for (uint32_t i = 0; i < n; i++) {
      uint64_t id = 0, rws = 0, byts = 0, v = 0;
      r.GetU64(&id); r.GetU64(&rws); r.GetU64(&byts); r.GetU64(&v);
      printf("    extent %-6llu rows %-10llu bytes %-10llu version %llu\n",
             (unsigned long long)id, (unsigned long long)rws,
             (unsigned long long)byts, (unsigned long long)v);
    }
    printf("  next incremental backup should pass --since %llu\n", (unsigned long long)ver);
    return 0;
  }

  if (cmd == "failpoint") {
    if (cell_id.empty() || fp_name.empty()) {
      fprintf(stderr, "failpoint needs --cell and --name (use --name disarm_all to clear)\n");
      return 2;
    }
    std::vector<uint8_t> req;
    PutString(&req, fp_name);
    uint64_t bits;
    memcpy(&bits, &prob, 8);
    PutU64(&req, bits);
    std::vector<uint8_t> reply;
    Status s = call_one(cell_id, MsgType::kFailpoint, req, &reply);
    if (!s.ok()) return Fail(s);
    Reader r{Slice(reply)};
    s = DecodeStatus(&r);
    if (!s.ok()) return Fail(s);
    printf("failpoint %s set to %.3f on %s\n", fp_name.c_str(), prob, cell_id.c_str());
    return 0;
  }

  if (cmd == "metrics") {
    if (cell_id.empty()) { fprintf(stderr, "--cell is required\n"); return 2; }
    std::vector<uint8_t> reply;
    Status s = call_one(cell_id, MsgType::kMetrics, {}, &reply);
    if (!s.ok()) return Fail(s);
    Reader r{Slice(reply)};
    s = DecodeStatus(&r);
    if (!s.ok()) return Fail(s);
    std::string text;
    r.GetString(&text);
    fputs(text.c_str(), stdout);
    return 0;
  }

  if (cmd == "loglevel") {
    if (cell_id.empty() || level.empty()) {
      fprintf(stderr, "loglevel needs --cell and --level\n");
      return 2;
    }
    std::vector<uint8_t> req;
    PutString(&req, level);
    std::vector<uint8_t> reply;
    Status s = call_one(cell_id, MsgType::kLogLevel, req, &reply);
    if (!s.ok()) return Fail(s);
    Reader r{Slice(reply)};
    s = DecodeStatus(&r);
    if (!s.ok()) return Fail(s);
    printf("log level on %s set to %s\n", cell_id.c_str(), level.c_str());
    return 0;
  }

  fprintf(stderr, "unknown command: %s\n", cmd.c_str());
  Usage();
  return 2;
}
