package com.strata.client;

import com.strata.client.Types.Schema;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.List;
import java.util.zip.CRC32C;

/**
 * The coordinator's view of a distributed segment: which cells hold which
 * extents of which partition. Written by stratactl, read here, so the C++ and
 * Java tiers can drive the same cluster.
 */
public final class ClusterMap {

  public static final class Replica {
    public final String cellId;
    public final List<Long> extents = new ArrayList<>();

    Replica(String cellId) { this.cellId = cellId; }
  }

  public static final class Partition {
    public int id;
    public final List<Replica> replicas = new ArrayList<>();
  }

  public String segment = "";
  public Schema schema = new Schema();
  public final List<Partition> partitions = new ArrayList<>();

  public int replicationFactor() {
    int m = 0;
    for (Partition p : partitions) m = Math.max(m, p.replicas.size());
    return m;
  }

  public long totalExtents() {
    long n = 0;
    for (Partition p : partitions) {
      if (!p.replicas.isEmpty()) n += p.replicas.get(0).extents.size();
    }
    return n;
  }

  public static ClusterMap load(String path) throws IOException {
    return decode(Files.readAllBytes(Paths.get(path)));
  }

  public static ClusterMap decode(byte[] raw) {
    if (raw.length < 8) throw new Wire.FormatException("cluster map too small");
    long stored = 0;
    for (int i = 0; i < 4; i++) {
      stored |= (long) (raw[raw.length - 4 + i] & 0xFF) << (8 * i);
    }
    CRC32C c = new CRC32C();
    c.update(raw, 0, raw.length - 4);
    if (c.getValue() != stored) throw new Wire.FormatException("cluster map checksum mismatch");

    Wire.Reader r = new Wire.Reader(raw, 0, raw.length - 4);
    if (r.u32() != 0x53434d31L) throw new Wire.FormatException("cluster map magic");
    int version = r.u16();
    if (version != 1) throw new Wire.FormatException("unsupported cluster map version " + version);

    ClusterMap m = new ClusterMap();
    m.segment = r.str();
    m.schema = Schema.decode(r);
    int np = r.u32AsInt();
    for (int i = 0; i < np; i++) {
      Partition p = new Partition();
      p.id = r.u32AsInt();
      int nr = r.u32AsInt();
      if (nr > 16) throw new Wire.FormatException("implausible replica count");
      for (int k = 0; k < nr; k++) {
        Replica rep = new Replica(r.str());
        int ne = r.u32AsInt();
        for (int e = 0; e < ne; e++) rep.extents.add(r.u64());
        p.replicas.add(rep);
      }
      m.partitions.add(p);
    }
    return m;
  }
}
