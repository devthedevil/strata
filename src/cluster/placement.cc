#include "placement.h"

#include <numeric>

#include "../common/crc32c.h"
#include "../io/file.h"

namespace strata {

std::vector<size_t> PlaceReplicas(uint32_t partition, size_t cells, size_t replication) {
  std::vector<size_t> out;
  if (cells == 0) return out;
  replication = std::min(replication, cells);

  // Pick the largest stride below cells that is coprime to it; with a prime
  // cell count this is cells-1, and with an even count it falls back to an odd
  // value, which still spreads mirrors.
  size_t stride = 1;
  for (size_t s = cells - 1; s >= 1; s--) {
    if (std::gcd(s, cells) == 1) { stride = s; break; }
    if (s == 1) break;
  }

  for (size_t k = 0; k < replication; k++) {
    out.push_back((size_t(partition) + k * stride) % cells);
  }
  // With an even cell count and an unlucky stride two replicas can collide;
  // nudge the later ones onto a free cell rather than silently storing two
  // copies of a partition on the same machine.
  for (size_t k = 1; k < out.size(); k++) {
    bool clash = true;
    while (clash) {
      clash = false;
      for (size_t j = 0; j < k; j++) {
        if (out[j] == out[k]) { out[k] = (out[k] + 1) % cells; clash = true; break; }
      }
    }
  }
  return out;
}

void ClusterMap::Encode(std::vector<uint8_t>* o) const {
  PutU32(o, 0x53434d31);  // "SCM1"
  PutU16(o, 1);
  PutString(o, segment);
  schema.Encode(o);
  PutU32(o, uint32_t(partitions.size()));
  for (const auto& p : partitions) {
    PutU32(o, p.id);
    PutU32(o, uint32_t(p.replicas.size()));
    for (const auto& r : p.replicas) {
      PutString(o, r.cell_id);
      PutU32(o, uint32_t(r.extents.size()));
      for (uint64_t e : r.extents) PutU64(o, e);
    }
  }
  PutU32(o, Crc32c(o->data(), o->size()));
}

Status ClusterMap::Decode(Slice in, ClusterMap* out) {
  if (in.size < 8) return Status::Corruption("cluster map too small");
  const uint32_t stored =
      uint32_t(in.data[in.size - 4]) | uint32_t(in.data[in.size - 3]) << 8 |
      uint32_t(in.data[in.size - 2]) << 16 | uint32_t(in.data[in.size - 1]) << 24;
  if (Crc32c(in.data, in.size - 4) != stored) {
    return Status::Corruption("cluster map checksum mismatch");
  }
  Reader r(in.data, in.size - 4);
  uint32_t magic, n;
  uint16_t version;
  if (!r.GetU32(&magic) || magic != 0x53434d31) return Status::Corruption("cluster map magic");
  if (!r.GetU16(&version) || version != 1) return Status::NotSupported("cluster map version");
  if (!r.GetString(&out->segment) || !out->schema.Decode(&r) || !r.GetU32(&n)) {
    return Status::Corruption("cluster map header");
  }
  if (n > (1u << 20)) return Status::Corruption("implausible partition count");
  for (uint32_t i = 0; i < n; i++) {
    Partition p;
    uint32_t nr;
    if (!r.GetU32(&p.id) || !r.GetU32(&nr) || nr > 16) {
      return Status::Corruption("cluster map partition");
    }
    for (uint32_t k = 0; k < nr; k++) {
      Replica rep;
      uint32_t ne;
      if (!r.GetString(&rep.cell_id) || !r.GetU32(&ne) || ne > (1u << 22)) {
        return Status::Corruption("cluster map replica");
      }
      for (uint32_t e = 0; e < ne; e++) {
        uint64_t id;
        if (!r.GetU64(&id)) return Status::Corruption("cluster map extent");
        rep.extents.push_back(id);
      }
      p.replicas.push_back(std::move(rep));
    }
    out->partitions.push_back(std::move(p));
  }
  return Status::Ok();
}

Status ClusterMap::Save(const std::string& path) const {
  std::vector<uint8_t> buf;
  Encode(&buf);
  return WriteFileAtomic(path, buf);
}

Status ClusterMap::Load(const std::string& path, ClusterMap* out) {
  File f;
  STRATA_RETURN_IF_ERROR(File::OpenRead(path, &f));
  uint64_t size = 0;
  STRATA_RETURN_IF_ERROR(f.Size(&size));
  std::vector<uint8_t> buf;
  STRATA_RETURN_IF_ERROR(f.ReadAt(0, size, &buf));
  return Decode(Slice(buf), out);
}

}  // namespace strata
