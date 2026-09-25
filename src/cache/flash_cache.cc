#include "flash_cache.h"

#include <cstring>
#include <unistd.h>

#include "../common/crc32c.h"
#include "../common/slice.h"
#include "../common/logging.h"

namespace strata {

Status FlashCache::Open(const Options& o, std::unique_ptr<FlashCache>* out) {
  auto c = std::unique_ptr<FlashCache>(new FlashCache());
  c->opt_ = o;

  if (!o.flash_path.empty() && o.flash_bytes > 0) {
    if (o.slab_bytes <= kSlabHeader) {
      return Status::InvalidArgument("slab size must exceed the slab header");
    }
    STRATA_RETURN_IF_ERROR(File::OpenReadWrite(o.flash_path, &c->flash_));
    // The cache file is recreated empty at startup. The tier holds no
    // authoritative data, so warming from scratch is cheaper and safer than
    // validating a file that may have been written by a different build.
    c->slab_count_ = o.flash_bytes / o.slab_bytes;
    c->free_slabs_.reserve(c->slab_count_);
    for (uint64_t i = c->slab_count_; i > 0; i--) c->free_slabs_.push_back(i - 1);
    LOG_INFO << "flash cache " << o.flash_path << " " << c->slab_count_
             << " slabs of " << o.slab_bytes << " bytes";
  }
  *out = std::move(c);
  return Status::Ok();
}

FlashCache::~FlashCache() {
  if (flash_.valid()) {
    flash_.Close();
    RemoveFile(opt_.flash_path);
  }
}

uint64_t FlashCache::dram_used() const {
  std::lock_guard<std::mutex> g(mu_);
  return dram_used_;
}

uint64_t FlashCache::slabs_used() const {
  std::lock_guard<std::mutex> g(mu_);
  return slab_count_ - free_slabs_.size();
}

void FlashCache::Clear() {
  std::lock_guard<std::mutex> g(mu_);
  dram_.clear();
  dram_lru_.clear();
  dram_used_ = 0;
  flash_index_.clear();
  flash_lru_.clear();
  flash_keep_lru_.clear();
  flash_pos_.clear();
  free_slabs_.clear();
  for (uint64_t i = slab_count_; i > 0; i--) free_slabs_.push_back(i - 1);
}

bool FlashCache::Get(const ChunkKey& k, std::vector<uint8_t>* out) {
  std::unique_lock<std::mutex> g(mu_);

  auto d = dram_.find(k);
  if (d != dram_.end()) {
    dram_lru_.splice(dram_lru_.begin(), dram_lru_, d->second.second);
    *out = d->second.first.data;
    stats_.dram_hits.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  auto f = flash_index_.find(k);
  if (f == flash_index_.end()) {
    stats_.misses.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  const SlabEntry se = f->second;
  const uint64_t off = se.slab * opt_.slab_bytes;
  std::vector<uint8_t> raw;
  g.unlock();
  Status s = flash_.ReadAt(off, kSlabHeader + se.length, &raw);
  g.lock();

  if (!s.ok()) {
    stats_.misses.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  // Validate the slab against its own header before trusting a single byte.
  // A slab may have been recycled between the index lookup and the read.
  Reader r{Slice(raw)};
  uint32_t magic, len, crc;
  uint64_t ext;
  uint32_t unit, col;
  if (!r.GetU32(&magic) || !r.GetU64(&ext) || !r.GetU32(&unit) || !r.GetU32(&col) ||
      !r.GetU32(&len) || !r.GetU32(&crc) || magic != kSlabMagic) {
    stats_.corrupt_slabs.fetch_add(1, std::memory_order_relaxed);
    stats_.misses.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  if (ext != k.extent || unit != k.unit || col != k.column || len != se.length ||
      raw.size() < kSlabHeader + len) {
    stats_.misses.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  if (Crc32c(raw.data() + kSlabHeader, len) != crc) {
    stats_.corrupt_slabs.fetch_add(1, std::memory_order_relaxed);
    stats_.misses.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  out->assign(raw.begin() + long(kSlabHeader), raw.begin() + long(kSlabHeader + len));
  stats_.flash_hits.fetch_add(1, std::memory_order_relaxed);
  stats_.flash_bytes_read.fetch_add(len, std::memory_order_relaxed);

  auto pos = flash_pos_.find(k);
  if (pos != flash_pos_.end()) {
    auto& lru = (se.policy == CachePolicy::kKeep) ? flash_keep_lru_ : flash_lru_;
    lru.splice(lru.begin(), lru, pos->second);
  }
  return true;
}

void FlashCache::EvictDramLocked(uint64_t need) {
  while (dram_used_ + need > opt_.dram_bytes && !dram_lru_.empty()) {
    const ChunkKey victim = dram_lru_.back();
    auto it = dram_.find(victim);
    if (it != dram_.end()) {
      dram_used_ -= it->second.first.data.size();
      dram_.erase(it);
    }
    dram_lru_.pop_back();
    stats_.evictions.fetch_add(1, std::memory_order_relaxed);
  }
}

uint64_t FlashCache::AllocateSlabLocked(CachePolicy policy) {
  if (!free_slabs_.empty()) {
    uint64_t s = free_slabs_.back();
    free_slabs_.pop_back();
    return s;
  }
  // Reclaim ordinary entries first; only touch kept entries when there is
  // nothing else left, which is what makes kKeep mean something.
  std::list<ChunkKey>* lru = nullptr;
  if (!flash_lru_.empty()) lru = &flash_lru_;
  else if (policy == CachePolicy::kKeep && !flash_keep_lru_.empty()) lru = &flash_keep_lru_;
  if (!lru) return UINT64_MAX;

  const ChunkKey victim = lru->back();
  lru->pop_back();
  flash_pos_.erase(victim);
  auto it = flash_index_.find(victim);
  if (it == flash_index_.end()) return UINT64_MAX;
  const uint64_t slab = it->second.slab;
  flash_index_.erase(it);
  stats_.evictions.fetch_add(1, std::memory_order_relaxed);
  return slab;
}

void FlashCache::Put(const ChunkKey& k, const std::vector<uint8_t>& data,
                     CachePolicy policy) {
  if (policy == CachePolicy::kNone) {
    stats_.bypassed.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (data.empty()) return;

  std::unique_lock<std::mutex> g(mu_);

  // DRAM tier.
  if (data.size() <= opt_.dram_bytes) {
    auto existing = dram_.find(k);
    if (existing != dram_.end()) {
      dram_used_ -= existing->second.first.data.size();
      dram_lru_.erase(existing->second.second);
      dram_.erase(existing);
    }
    EvictDramLocked(data.size());
    dram_lru_.push_front(k);
    DramEntry e;
    e.data = data;
    e.policy = policy;
    dram_used_ += data.size();
    dram_.emplace(k, std::make_pair(std::move(e), dram_lru_.begin()));
    stats_.admissions.fetch_add(1, std::memory_order_relaxed);
  }

  // Flash tier. A chunk that does not fit in one slab is not cached; splitting
  // it across slabs would double the index and the read amplification for the
  // rare large chunk that caused it.
  if (!flash_.valid() || slab_count_ == 0) return;
  if (kSlabHeader + data.size() > opt_.slab_bytes) {
    stats_.bypassed.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (flash_index_.count(k)) return;

  const uint64_t slab = AllocateSlabLocked(policy);
  if (slab == UINT64_MAX) return;

  std::vector<uint8_t> buf;
  buf.reserve(kSlabHeader + data.size());
  PutU32(&buf, kSlabMagic);
  PutU64(&buf, k.extent);
  PutU32(&buf, k.unit);
  PutU32(&buf, k.column);
  PutU32(&buf, uint32_t(data.size()));
  PutU32(&buf, Crc32c(data.data(), data.size()));
  while (buf.size() < kSlabHeader) buf.push_back(0);
  buf.insert(buf.end(), data.begin(), data.end());

  const uint64_t off = slab * opt_.slab_bytes;
  const int fd = flash_.fd();
  g.unlock();
  ssize_t w = ::pwrite(fd, buf.data(), buf.size(), off_t(off));
  g.lock();
  if (w != ssize_t(buf.size())) {
    free_slabs_.push_back(slab);
    return;
  }
  stats_.flash_bytes_written.fetch_add(data.size(), std::memory_order_relaxed);

  SlabEntry se;
  se.slab = slab;
  se.length = uint32_t(data.size());
  se.policy = policy;
  flash_index_[k] = se;
  auto& lru = (policy == CachePolicy::kKeep) ? flash_keep_lru_ : flash_lru_;
  lru.push_front(k);
  flash_pos_[k] = lru.begin();
}

}  // namespace strata
