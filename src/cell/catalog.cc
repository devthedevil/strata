#include "catalog.h"

#include "../common/crc32c.h"
#include "../common/logging.h"
#include "../io/file.h"

namespace strata {

namespace {
bool ValidSegmentName(const std::string& n) {
  if (n.empty() || n.size() > 128) return false;
  // Names become directory names, so anything that could escape the data
  // directory is rejected here rather than sanitised later.
  for (char c : n) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}
}  // namespace

std::string Catalog::SegmentDir(const std::string& name) const {
  return JoinPath(JoinPath(dir_, "segments"), name);
}

std::string Catalog::ExtentPath(const std::string& name, uint64_t extent_id) const {
  return JoinPath(SegmentDir(name), "ext-" + std::to_string(extent_id) + ".strata");
}

Status Catalog::Open() {
  STRATA_RETURN_IF_ERROR(EnsureDirectory(dir_));
  const std::string segroot = JoinPath(dir_, "segments");
  STRATA_RETURN_IF_ERROR(EnsureDirectory(segroot));

  std::vector<std::string> names;
  STRATA_RETURN_IF_ERROR(ListDirectory(segroot, &names));
  for (const auto& n : names) {
    if (!ValidSegmentName(n)) continue;
    Status s = LoadSegment(n);
    if (!s.ok()) {
      // A segment whose manifest will not parse is reported and skipped rather
      // than taking the whole cell down: the other segments are still servable.
      LOG_ERROR << "segment " << n << " failed to load: " << s.ToString();
    }
  }
  LOG_INFO << "catalog opened at " << dir_ << " with " << segs_.size() << " segment(s)";
  return Status::Ok();
}

Status Catalog::LoadSegment(const std::string& name) {
  const std::string path = JoinPath(SegmentDir(name), "manifest");
  File f;
  STRATA_RETURN_IF_ERROR(File::OpenRead(path, &f));
  uint64_t size = 0;
  STRATA_RETURN_IF_ERROR(f.Size(&size));
  if (size < 8) return Status::Corruption("manifest too small: " + path);
  std::vector<uint8_t> buf;
  STRATA_RETURN_IF_ERROR(f.ReadAt(0, size, &buf));

  if (buf.size() < 4) return Status::Corruption("manifest truncated");
  const uint32_t stored_crc =
      uint32_t(buf[size - 4]) | uint32_t(buf[size - 3]) << 8 |
      uint32_t(buf[size - 2]) << 16 | uint32_t(buf[size - 1]) << 24;
  if (Crc32c(buf.data(), size - 4) != stored_crc) {
    return Status::Corruption("manifest checksum mismatch: " + path);
  }

  Reader r(buf.data(), size - 4);
  uint32_t magic;
  uint16_t version;
  SegmentMeta m;
  uint32_t n;
  if (!r.GetU32(&magic) || magic != kMagic) return Status::Corruption("manifest magic");
  if (!r.GetU16(&version) || version != 1) return Status::NotSupported("manifest version");
  if (!r.GetString(&m.name) || !m.schema.Decode(&r) ||
      !r.GetU64(&m.next_extent_id) || !r.GetU64(&m.version) || !r.GetU32(&n)) {
    return Status::Corruption("manifest body");
  }
  if (n > (1u << 22)) return Status::Corruption("implausible extent count");
  for (uint32_t i = 0; i < n; i++) {
    ExtentMeta e;
    if (!r.GetU64(&e.id) || !r.GetU64(&e.rows) || !r.GetU64(&e.bytes) ||
        !r.GetU64(&e.version)) {
      return Status::Corruption("manifest extent entry");
    }
    m.extents.push_back(e);
  }
  if (m.name != name) return Status::Corruption("manifest name disagrees with directory");

  std::lock_guard<std::mutex> g(mu_);
  segs_[name] = std::move(m);
  return Status::Ok();
}

Status Catalog::SaveLocked(const SegmentMeta& m) {
  std::vector<uint8_t> buf;
  PutU32(&buf, kMagic);
  PutU16(&buf, 1);
  PutString(&buf, m.name);
  m.schema.Encode(&buf);
  PutU64(&buf, m.next_extent_id);
  PutU64(&buf, m.version);
  PutU32(&buf, uint32_t(m.extents.size()));
  for (const auto& e : m.extents) {
    PutU64(&buf, e.id); PutU64(&buf, e.rows); PutU64(&buf, e.bytes); PutU64(&buf, e.version);
  }
  PutU32(&buf, Crc32c(buf.data(), buf.size()));
  return WriteFileAtomic(JoinPath(SegmentDir(m.name), "manifest"), buf);
}

Status Catalog::CreateSegment(const std::string& name, const Schema& s) {
  if (!ValidSegmentName(name)) {
    return Status::InvalidArgument("segment name must be alphanumeric, '_' or '-'");
  }
  if (s.size() == 0) return Status::InvalidArgument("segment needs at least one column");
  for (size_t i = 0; i < s.size(); i++) {
    for (size_t j = i + 1; j < s.size(); j++) {
      if (s.at(i).name == s.at(j).name) {
        return Status::InvalidArgument("duplicate column name " + s.at(i).name);
      }
    }
  }

  std::lock_guard<std::mutex> g(mu_);
  if (segs_.count(name)) return Status::InvalidArgument("segment already exists: " + name);
  STRATA_RETURN_IF_ERROR(EnsureDirectory(SegmentDir(name)));
  SegmentMeta m;
  m.name = name;
  m.schema = s;
  STRATA_RETURN_IF_ERROR(SaveLocked(m));
  segs_[name] = std::move(m);
  LOG_INFO << "created segment " << name;
  return Status::Ok();
}

Status Catalog::DropSegment(const std::string& name) {
  std::lock_guard<std::mutex> g(mu_);
  auto it = segs_.find(name);
  if (it == segs_.end()) return Status::NotFound("no such segment: " + name);
  for (const auto& e : it->second.extents) {
    RemoveFile(ExtentPath(name, e.id));
  }
  RemoveFile(JoinPath(SegmentDir(name), "manifest"));
  segs_.erase(it);
  return Status::Ok();
}

Status Catalog::GetSegment(const std::string& name, SegmentMeta* out) const {
  std::lock_guard<std::mutex> g(mu_);
  auto it = segs_.find(name);
  if (it == segs_.end()) return Status::NotFound("no such segment: " + name);
  *out = it->second;
  return Status::Ok();
}

std::vector<std::string> Catalog::ListSegments() const {
  std::lock_guard<std::mutex> g(mu_);
  std::vector<std::string> v;
  v.reserve(segs_.size());
  for (const auto& kv : segs_) v.push_back(kv.first);
  return v;
}

Status Catalog::AllocateExtentId(const std::string& name, uint64_t* id) {
  std::lock_guard<std::mutex> g(mu_);
  auto it = segs_.find(name);
  if (it == segs_.end()) return Status::NotFound("no such segment: " + name);
  *id = it->second.next_extent_id++;
  return SaveLocked(it->second);
}

Status Catalog::PutExtent(const std::string& name, const ExtentMeta& e) {
  std::lock_guard<std::mutex> g(mu_);
  auto it = segs_.find(name);
  if (it == segs_.end()) return Status::NotFound("no such segment: " + name);
  SegmentMeta& m = it->second;
  m.version++;
  ExtentMeta copy = e;
  copy.version = m.version;
  bool replaced = false;
  for (auto& x : m.extents) {
    if (x.id == copy.id) { x = copy; replaced = true; break; }
  }
  if (!replaced) m.extents.push_back(copy);
  if (copy.id >= m.next_extent_id) m.next_extent_id = copy.id + 1;
  return SaveLocked(m);
}

}  // namespace strata
