#include "extent.h"

#include "../common/crc32c.h"

namespace strata {

ExtentWriter::ExtentWriter(std::string path, Schema schema)
    : path_(std::move(path)), schema_(std::move(schema)) {}

Status ExtentWriter::AddCompressionUnit(const std::vector<uint8_t>& cu) {
  CompressionUnit::Header h;
  STRATA_RETURN_IF_ERROR(CompressionUnit::ParseHeader(Slice(cu), &h));
  if (h.ncols != schema_.size()) {
    return Status::InvalidArgument("compression unit column count does not match schema");
  }
  const size_t want = CompressionUnit::kHeaderSize + h.dir_bytes + h.payload_bytes;
  if (cu.size() != want) {
    return Status::InvalidArgument("compression unit size does not match its header");
  }

  ExtentEntry e;
  e.offset = body_.size();
  e.length = uint32_t(cu.size());
  e.rows = h.row_count;
  e.dir_bytes = uint32_t(CompressionUnit::kHeaderSize + h.dir_bytes);
  index_.push_back(e);
  rows_ += h.row_count;
  body_.insert(body_.end(), cu.begin(), cu.end());
  return Status::Ok();
}

Status ExtentWriter::Finish() {
  std::vector<uint8_t> out = std::move(body_);
  body_.clear();

  const uint64_t index_off = out.size();
  std::vector<uint8_t> idx;
  schema_.Encode(&idx);
  PutU32(&idx, uint32_t(index_.size()));
  for (const auto& e : index_) {
    PutU64(&idx, e.offset);
    PutU32(&idx, e.length);
    PutU32(&idx, e.rows);
    PutU32(&idx, e.dir_bytes);
  }
  const uint32_t idx_crc = Crc32c(idx.data(), idx.size());
  const uint32_t idx_len = uint32_t(idx.size());
  out.insert(out.end(), idx.begin(), idx.end());

  PutU32(&out, ExtentWriter::kFooterMagic);
  PutU16(&out, 1);                 // version
  PutU16(&out, 0);                 // flags
  PutU32(&out, idx_len);
  PutU64(&out, index_off);
  PutU64(&out, rows_);
  PutU32(&out, idx_crc);
  // Pad to the fixed footer size so the reader can always locate the footer by
  // seeking a constant distance back from the end of the file.
  const size_t written_footer = 4 + 2 + 2 + 4 + 8 + 8 + 4;
  for (size_t i = written_footer; i < kFooterSize; i++) out.push_back(0);

  return WriteFileAtomic(path_, out);
}

Status ExtentReader::Open(const std::string& path, std::unique_ptr<ExtentReader>* out) {
  auto r = std::unique_ptr<ExtentReader>(new ExtentReader());
  r->path_ = path;
  STRATA_RETURN_IF_ERROR(File::OpenRead(path, &r->file_));

  uint64_t size = 0;
  STRATA_RETURN_IF_ERROR(r->file_.Size(&size));
  if (size < ExtentWriter::kFooterSize) return Status::Corruption("extent too small: " + path);

  std::vector<uint8_t> foot;
  STRATA_RETURN_IF_ERROR(
      r->file_.ReadAt(size - ExtentWriter::kFooterSize, ExtentWriter::kFooterSize, &foot));

  Reader fr{Slice(foot)};
  uint32_t magic, idx_len, idx_crc;
  uint16_t version, flags;
  uint64_t index_off, rows;
  if (!fr.GetU32(&magic) || !fr.GetU16(&version) || !fr.GetU16(&flags) ||
      !fr.GetU32(&idx_len) || !fr.GetU64(&index_off) || !fr.GetU64(&rows) ||
      !fr.GetU32(&idx_crc)) {
    return Status::Corruption("extent footer truncated: " + path);
  }
  if (magic != ExtentWriter::kFooterMagic) {
    return Status::Corruption("extent bad footer magic: " + path);
  }
  (void)flags;
  if (version != 1) {
    return Status::NotSupported("extent version " + std::to_string(version));
  }
  if (index_off + idx_len + ExtentWriter::kFooterSize > size) {
    return Status::Corruption("extent index outside file: " + path);
  }

  std::vector<uint8_t> idx;
  STRATA_RETURN_IF_ERROR(r->file_.ReadAt(index_off, idx_len, &idx));
  if (Crc32c(idx.data(), idx.size()) != idx_crc) {
    return Status::Corruption("extent index checksum mismatch: " + path);
  }

  Reader ir{Slice(idx)};
  if (!r->schema_.Decode(&ir)) return Status::Corruption("extent schema: " + path);
  uint32_t n;
  if (!ir.GetU32(&n)) return Status::Corruption("extent index count: " + path);
  r->index_.reserve(n);
  for (uint32_t i = 0; i < n; i++) {
    ExtentEntry e;
    if (!ir.GetU64(&e.offset) || !ir.GetU32(&e.length) || !ir.GetU32(&e.rows) ||
        !ir.GetU32(&e.dir_bytes)) {
      return Status::Corruption("extent index entry: " + path);
    }
    // Structural validation up front. Every later read derives its offset from
    // this table, so a bad entry must be caught here rather than turning into
    // an out-of-range pread during a scan.
    if (e.offset + e.length > index_off || e.dir_bytes > e.length) {
      return Status::Corruption("extent index entry out of range: " + path);
    }
    r->index_.push_back(e);
  }
  r->rows_ = rows;
  *out = std::move(r);
  return Status::Ok();
}

Status ExtentReader::ReadDirectory(size_t cu, CompressionUnit::Header* h,
                                   std::vector<ChunkRef>* refs) const {
  if (cu >= index_.size()) return Status::InvalidArgument("compression unit index out of range");
  const ExtentEntry& e = index_[cu];
  std::vector<uint8_t> buf;
  STRATA_RETURN_IF_ERROR(file_.ReadAt(e.offset, e.dir_bytes, &buf));
  STRATA_RETURN_IF_ERROR(CompressionUnit::ParseHeader(Slice(buf), h));
  if (CompressionUnit::kHeaderSize + h->dir_bytes != e.dir_bytes) {
    return Status::Corruption("directory length disagrees with extent index");
  }
  Slice dir(buf.data() + CompressionUnit::kHeaderSize, h->dir_bytes);
  return CompressionUnit::ParseDirectory(*h, dir, refs);
}

Status ExtentReader::ReadChunk(size_t cu, const ChunkRef& ref,
                               std::vector<uint8_t>* out) const {
  if (cu >= index_.size()) return Status::InvalidArgument("compression unit index out of range");
  const ExtentEntry& e = index_[cu];
  const uint64_t payload_base = e.offset + e.dir_bytes;
  if (uint64_t(ref.offset) + ref.length > e.length - e.dir_bytes) {
    return Status::Corruption("chunk outside compression unit");
  }
  return file_.ReadAt(payload_base + ref.offset, ref.length, out);
}

Status ExtentReader::ReadRaw(size_t cu, std::vector<uint8_t>* out) const {
  if (cu >= index_.size()) return Status::InvalidArgument("compression unit index out of range");
  return file_.ReadAt(index_[cu].offset, index_[cu].length, out);
}

}  // namespace strata
