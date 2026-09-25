#include "cell.h"

#include <unistd.h>

#include <cstdio>
#include <sstream>

#include "../common/logging.h"

namespace strata {

const char* FailpointName(Failpoint f) {
  switch (f) {
    case Failpoint::kNone: return "none";
    case Failpoint::kScanIoError: return "scan_io_error";
    case Failpoint::kScanCorruption: return "scan_corruption";
    case Failpoint::kScanSlow: return "scan_slow";
    case Failpoint::kScanCrash: return "scan_crash";
    case Failpoint::kRejectAll: return "reject_all";
    default: return "unknown";
  }
}

bool ParseFailpoint(const std::string& s, Failpoint* out) {
  for (int i = 0; i < int(Failpoint::kCount); i++) {
    if (s == FailpointName(Failpoint(i))) { *out = Failpoint(i); return true; }
  }
  return false;
}

void FailpointTable::Arm(Failpoint f, double p) {
  std::lock_guard<std::mutex> g(mu_);
  if (int(f) >= 0 && int(f) < int(Failpoint::kCount)) p_[int(f)] = p;
}

void FailpointTable::DisarmAll() {
  std::lock_guard<std::mutex> g(mu_);
  for (int i = 0; i < int(Failpoint::kCount); i++) p_[i] = 0;
}

bool FailpointTable::ShouldFire(Failpoint f) {
  std::lock_guard<std::mutex> g(mu_);
  const double p = p_[int(f)];
  if (p <= 0) return false;
  if (p >= 1) return true;
  // xorshift, so injection is reproducible from a seed and does not disturb the
  // process-wide RNG that the workload generator uses.
  seed_ ^= seed_ << 13; seed_ ^= seed_ >> 7; seed_ ^= seed_ << 17;
  return double(seed_ >> 11) / double(1ull << 53) < p;
}

std::string FailpointTable::Describe() const {
  std::lock_guard<std::mutex> g(mu_);
  std::ostringstream os;
  bool any = false;
  for (int i = 1; i < int(Failpoint::kCount); i++) {
    if (p_[i] > 0) {
      if (any) os << ", ";
      os << FailpointName(Failpoint(i)) << "=" << p_[i];
      any = true;
    }
  }
  return any ? os.str() : "none armed";
}

// --------------------------------------------------------------------- cell

Status Cell::Open(const Options& o, std::unique_ptr<Cell>* out) {
  auto c = std::unique_ptr<Cell>(new Cell());
  c->opt_ = o;
  if (o.cu_rows == 0) return Status::InvalidArgument("cu_rows must be positive");

  STRATA_RETURN_IF_ERROR(EnsureDirectory(o.data_dir));
  c->catalog_ = std::make_unique<Catalog>(o.data_dir);
  STRATA_RETURN_IF_ERROR(c->catalog_->Open());

  FlashCache::Options co;
  co.dram_bytes = o.dram_cache_bytes;
  co.flash_bytes = o.flash_cache_bytes;
  if (o.flash_cache_bytes > 0) {
    co.flash_path = JoinPath(o.data_dir, "flash.cache");
  }
  STRATA_RETURN_IF_ERROR(FlashCache::Open(co, &c->cache_));

  LOG_INFO << "cell " << o.cell_id << " open at " << o.data_dir;
  *out = std::move(c);
  return Status::Ok();
}

Status Cell::CreateSegment(const std::string& name, const Schema& s) {
  return catalog_->CreateSegment(name, s);
}

Status Cell::DropSegment(const std::string& name) {
  {
    std::lock_guard<std::mutex> g(readers_mu_);
    for (auto it = readers_.begin(); it != readers_.end();) {
      it = (it->first.rfind(name + "/", 0) == 0) ? readers_.erase(it) : std::next(it);
    }
  }
  return catalog_->DropSegment(name);
}

Status Cell::DescribeSegment(const std::string& name, SegmentMeta* out) const {
  return catalog_->GetSegment(name, out);
}

Status Cell::OpenExtentReader(const std::string& segment, uint64_t id,
                              std::shared_ptr<ExtentReader>* out) {
  const std::string key = segment + "/" + std::to_string(id);
  {
    std::lock_guard<std::mutex> g(readers_mu_);
    auto it = readers_.find(key);
    if (it != readers_.end()) { *out = it->second; return Status::Ok(); }
  }
  std::unique_ptr<ExtentReader> r;
  STRATA_RETURN_IF_ERROR(ExtentReader::Open(catalog_->ExtentPath(segment, id), &r));
  std::shared_ptr<ExtentReader> sp(std::move(r));
  {
    std::lock_guard<std::mutex> g(readers_mu_);
    auto it = readers_.find(key);
    if (it != readers_.end()) { *out = it->second; return Status::Ok(); }
    readers_[key] = sp;
  }
  *out = sp;
  return Status::Ok();
}

Status Cell::Load(const std::string& segment, const LoadBatch& batch,
                  std::vector<uint64_t>* extents_written) {
  SegmentMeta meta;
  STRATA_RETURN_IF_ERROR(catalog_->GetSegment(segment, &meta));
  const Schema& s = meta.schema;
  if (batch.i64.size() != s.size() || batch.f64.size() != s.size() ||
      batch.str.size() != s.size()) {
    return Status::InvalidArgument("load batch column count does not match schema");
  }

  size_t row = 0;
  while (row < batch.rows) {
    uint64_t extent_id = 0;
    STRATA_RETURN_IF_ERROR(catalog_->AllocateExtentId(segment, &extent_id));
    const std::string path = catalog_->ExtentPath(segment, extent_id);
    ExtentWriter w(path, s);

    uint64_t rows_here = 0;
    while (row < batch.rows && w.bytes() < opt_.extent_bytes) {
      CompressionUnitBuilder b(s);
      const size_t end = std::min(batch.rows, row + opt_.cu_rows);
      for (size_t i = row; i < end; i++) {
        for (size_t c = 0; c < s.size(); c++) {
          switch (s.at(c).type) {
            case Type::kInt64: STRATA_RETURN_IF_ERROR(b.Append(c, batch.i64[c][i])); break;
            case Type::kDouble: STRATA_RETURN_IF_ERROR(b.Append(c, batch.f64[c][i])); break;
            case Type::kString: STRATA_RETURN_IF_ERROR(b.Append(c, batch.str[c][i])); break;
          }
        }
      }
      rows_here += end - row;
      row = end;
      STRATA_RETURN_IF_ERROR(w.AddCompressionUnit(b.Finish()));
    }

    const uint64_t bytes = w.bytes();
    STRATA_RETURN_IF_ERROR(w.Finish());

    ExtentMeta em;
    em.id = extent_id;
    em.rows = rows_here;
    em.bytes = bytes;
    STRATA_RETURN_IF_ERROR(catalog_->PutExtent(segment, em));
    if (extents_written) extents_written->push_back(extent_id);

    // Drop any cached reader for this id: the file underneath it has changed.
    std::lock_guard<std::mutex> g(readers_mu_);
    readers_.erase(segment + "/" + std::to_string(extent_id));
  }

  stats_.loads.fetch_add(1, std::memory_order_relaxed);
  return Status::Ok();
}

Status Cell::CreateFile(const std::string& segment, uint64_t extent_count,
                        uint64_t rows_hint, uint64_t* bytes_not_shipped,
                        std::vector<uint64_t>* extents) {
  SegmentMeta meta;
  STRATA_RETURN_IF_ERROR(catalog_->GetSegment(segment, &meta));
  if (extent_count == 0 || extent_count > 4096) {
    return Status::InvalidArgument("extent count must be between 1 and 4096");
  }

  uint64_t formatted = 0;
  for (uint64_t k = 0; k < extent_count; k++) {
    uint64_t id = 0;
    STRATA_RETURN_IF_ERROR(catalog_->AllocateExtentId(segment, &id));
    ExtentWriter w(catalog_->ExtentPath(segment, id), meta.schema);
    // A formatted-but-empty extent: valid structure, valid checksums, no rows.
    // The client never sees these bytes; it only learns that the capacity now
    // exists, which is the entire saving.
    CompressionUnitBuilder b(meta.schema);
    STRATA_RETURN_IF_ERROR(w.AddCompressionUnit(b.Finish()));
    const uint64_t bytes = w.bytes();
    STRATA_RETURN_IF_ERROR(w.Finish());

    ExtentMeta em;
    em.id = id;
    em.rows = 0;
    em.bytes = bytes;
    STRATA_RETURN_IF_ERROR(catalog_->PutExtent(segment, em));
    if (extents) extents->push_back(id);
    formatted++;
  }

  // What a client without this feature would have had to write across the
  // interconnect to achieve the same result.
  const uint64_t est = extent_count * std::max<uint64_t>(rows_hint, 1) * meta.schema.size() * 8;
  if (bytes_not_shipped) *bytes_not_shipped = est;
  stats_.extents_formatted.fetch_add(formatted, std::memory_order_relaxed);
  stats_.format_bytes_not_shipped.fetch_add(est, std::memory_order_relaxed);
  LOG_INFO << "smart file creation: formatted " << formatted << " extent(s) for "
           << segment << " locally, " << est << " bytes not shipped";
  return Status::Ok();
}

Status Cell::Scan(const ScanRequest& req, ScanResult* out) {
  if (fp_.ShouldFire(Failpoint::kRejectAll)) {
    stats_.scan_errors.fetch_add(1, std::memory_order_relaxed);
    return Status::Unavailable("cell " + opt_.cell_id + " is refusing work (failpoint)");
  }
  if (fp_.ShouldFire(Failpoint::kScanCrash)) {
    LOG_ERROR << "failpoint scan_crash fired; aborting the process deliberately";
    _exit(97);
  }
  if (fp_.ShouldFire(Failpoint::kScanSlow)) {
    ::usleep(3'000'000);
  }

  SegmentMeta meta;
  STRATA_RETURN_IF_ERROR(catalog_->GetSegment(req.table, &meta));
  STRATA_RETURN_IF_ERROR(req.Validate(meta.schema));

  ScanExecutor ex(cache_.get());
  for (uint64_t id : req.extents) {
    if (meta.Find(id) == nullptr) {
      // The coordinator asked for an extent this cell does not hold. That is a
      // routing error, and it must be visible rather than silently returning
      // fewer rows than the query needed.
      stats_.scan_errors.fetch_add(1, std::memory_order_relaxed);
      return Status::NotFound("cell " + opt_.cell_id + " does not hold extent " +
                              std::to_string(id) + " of " + req.table);
    }
    if (fp_.ShouldFire(Failpoint::kScanIoError)) {
      stats_.scan_errors.fetch_add(1, std::memory_order_relaxed);
      return Status::IoError("injected device error on extent " + std::to_string(id));
    }
    if (fp_.ShouldFire(Failpoint::kScanCorruption)) {
      stats_.scan_errors.fetch_add(1, std::memory_order_relaxed);
      return Status::Corruption("injected checksum failure on extent " + std::to_string(id));
    }

    std::shared_ptr<ExtentReader> r;
    STRATA_RETURN_IF_ERROR(OpenExtentReader(req.table, id, &r));
    Status s = ex.ScanExtent(id, *r, req, out);
    if (!s.ok()) {
      stats_.scan_errors.fetch_add(1, std::memory_order_relaxed);
      return s;
    }
    if (req.limit && out->rows.rows >= req.limit) break;
  }

  stats_.scans.fetch_add(1, std::memory_order_relaxed);
  stats_.rows_scanned.fetch_add(out->stats.rows_scanned, std::memory_order_relaxed);
  stats_.rows_returned.fetch_add(out->stats.rows_qualified, std::memory_order_relaxed);
  stats_.bytes_eligible.fetch_add(out->stats.bytes_eligible, std::memory_order_relaxed);
  stats_.bytes_returned.fetch_add(out->stats.bytes_returned, std::memory_order_relaxed);
  stats_.units_pruned.fetch_add(out->stats.units_pruned, std::memory_order_relaxed);
  return Status::Ok();
}

Status Cell::PlanBackup(const std::string& segment, uint64_t since_version,
                        BackupPlan* out) {
  SegmentMeta meta;
  STRATA_RETURN_IF_ERROR(catalog_->GetSegment(segment, &meta));
  out->segment_version = meta.version;
  out->bytes_total = meta.Bytes();
  for (const auto& e : meta.extents) {
    if (e.version > since_version) {
      out->changed.push_back(e);
      out->bytes_changed += e.bytes;
    }
  }
  stats_.backup_extents_shipped.fetch_add(out->changed.size(), std::memory_order_relaxed);
  stats_.backup_extents_skipped.fetch_add(meta.extents.size() - out->changed.size(),
                                          std::memory_order_relaxed);
  return Status::Ok();
}

Status Cell::ReadExtentRaw(const std::string& segment, uint64_t extent_id,
                           std::vector<uint8_t>* out) {
  SegmentMeta meta;
  STRATA_RETURN_IF_ERROR(catalog_->GetSegment(segment, &meta));
  if (!meta.Find(extent_id)) {
    return Status::NotFound("no such extent " + std::to_string(extent_id));
  }
  File f;
  STRATA_RETURN_IF_ERROR(File::OpenRead(catalog_->ExtentPath(segment, extent_id), &f));
  uint64_t size = 0;
  STRATA_RETURN_IF_ERROR(f.Size(&size));
  return f.ReadAt(0, size, out);
}

std::string Cell::MetricsText() const {
  std::ostringstream os;
  auto line = [&](const char* name, const char* help, uint64_t v) {
    os << "# HELP strata_" << name << " " << help << "\n";
    os << "# TYPE strata_" << name << " counter\n";
    os << "strata_" << name << "{cell=\"" << opt_.cell_id << "\"} " << v << "\n";
  };
  line("scans_total", "Smart scan requests served.", stats_.scans.load());
  line("scan_errors_total", "Smart scan requests that failed.", stats_.scan_errors.load());
  line("rows_scanned_total", "Rows read from storage.", stats_.rows_scanned.load());
  line("rows_returned_total", "Rows that satisfied the predicate.", stats_.rows_returned.load());
  line("bytes_eligible_total", "Bytes a block-mode read would have shipped.",
       stats_.bytes_eligible.load());
  line("bytes_returned_total", "Bytes actually shipped to clients.",
       stats_.bytes_returned.load());
  line("units_pruned_total", "Compression units skipped on zone maps.",
       stats_.units_pruned.load());
  line("extents_formatted_total", "Extents formatted by smart file creation.",
       stats_.extents_formatted.load());
  line("format_bytes_not_shipped_total", "Bytes avoided by formatting at the cell.",
       stats_.format_bytes_not_shipped.load());
  line("backup_extents_shipped_total", "Extents included in incremental backups.",
       stats_.backup_extents_shipped.load());
  line("backup_extents_skipped_total", "Unchanged extents skipped by backup.",
       stats_.backup_extents_skipped.load());
  line("io_reads_total", "Device read calls.", GlobalIoStats().reads.load());
  line("io_bytes_read_total", "Bytes read from the device.", GlobalIoStats().bytes_read.load());
  line("io_bytes_written_total", "Bytes written to the device.",
       GlobalIoStats().bytes_written.load());
  if (cache_) {
    line("cache_dram_hits_total", "Chunk reads served from DRAM.",
         cache_->stats().dram_hits.load());
    line("cache_flash_hits_total", "Chunk reads served from the flash tier.",
         cache_->stats().flash_hits.load());
    line("cache_misses_total", "Chunk reads that went to the device.",
         cache_->stats().misses.load());
    line("cache_bypassed_total", "Chunk reads not admitted to the cache.",
         cache_->stats().bypassed.load());
    line("cache_evictions_total", "Cache entries evicted.", cache_->stats().evictions.load());
  }
  return os.str();
}

}  // namespace strata
