package com.strata.client;

import com.strata.client.Types.ColumnarResult;
import com.strata.client.Types.Schema;
import com.strata.client.Types.Type;

import java.util.ArrayList;
import java.util.List;
import java.util.zip.CRC32C;

/**
 * Java reader for the Strata on-disk format: extents, compression units and
 * every column encoding.
 *
 * <p>This exists so the block-mode fallback is a real path. When the planner
 * decides a query is not worth offloading, or a cell reports that it cannot
 * offload it, the database tier fetches the raw extent and does the work here.
 * Without this the fallback would just be another kind of offload, which is not
 * a fallback at all.
 *
 * <p>It is an independent implementation of the same format the C++ writer
 * produces. That redundancy is deliberate: a format bug that both sides share
 * is invisible, and {@code --verify} in the CLI cross-checks one against the
 * other on real data.
 */
public final class BlockReader {

  private static final long CU_MAGIC = 0x53435531L;      // "SCU1"
  private static final long EXTENT_MAGIC = 0x53585431L;  // "SXT1"
  private static final int CU_HEADER = 32;
  private static final int FOOTER = 32;

  /** One column chunk inside a compression unit. */
  public static final class ChunkRef {
    int encoding;
    int offset;
    int length;
    long crc;
    // Zone map bounds, kept so block mode can prune exactly as the cell does.
    Type zoneType;
    long imin, imax;
    double dmin, dmax;
    String smin, smax;
  }

  public static final class UnitRef {
    long offset;
    int length;
    int rows;
    int dirBytes;
  }

  private final byte[] file;
  private final Schema schema;
  private final List<UnitRef> units = new ArrayList<>();
  private long bytesDecoded = 0;

  public Schema schema() { return schema; }

  public int unitCount() { return units.size(); }

  public long bytesDecoded() { return bytesDecoded; }

  public int rowsIn(int unit) { return units.get(unit).rows; }

  /** Parses the extent footer and index. One pass, fully validated. */
  public BlockReader(byte[] extent) {
    this.file = extent;
    if (extent.length < FOOTER) throw new Wire.FormatException("extent too small");

    Wire.Reader f = new Wire.Reader(extent, extent.length - FOOTER, FOOTER);
    long magic = f.u32();
    int version = f.u16();
    f.u16();  // flags
    int indexLen = f.u32AsInt();
    long indexOff = f.u64();
    f.u64();  // total rows
    long indexCrc = f.u32();
    if (magic != EXTENT_MAGIC) throw new Wire.FormatException("bad extent magic");
    if (version != 1) throw new Wire.FormatException("unsupported extent version " + version);
    if (indexOff + indexLen + FOOTER > extent.length) {
      throw new Wire.FormatException("extent index lies outside the file");
    }
    if (crc32c(extent, (int) indexOff, indexLen) != indexCrc) {
      throw new Wire.FormatException("extent index checksum mismatch");
    }

    Wire.Reader ir = new Wire.Reader(extent, (int) indexOff, indexLen);
    this.schema = Schema.decode(ir);
    int n = ir.u32AsInt();
    for (int i = 0; i < n; i++) {
      UnitRef u = new UnitRef();
      u.offset = ir.u64();
      u.length = ir.u32AsInt();
      u.rows = ir.u32AsInt();
      u.dirBytes = ir.u32AsInt();
      if (u.offset + u.length > indexOff || u.dirBytes > u.length) {
        throw new Wire.FormatException("extent index entry out of range");
      }
      units.add(u);
    }
  }

  /** Parses the directory of one compression unit. */
  public List<ChunkRef> directory(int unit) {
    UnitRef u = units.get(unit);
    Wire.Reader hr = new Wire.Reader(file, (int) u.offset, u.dirBytes);
    long magic = hr.u32();
    int version = hr.u16();
    hr.u16();                 // flags
    int rows = hr.u32AsInt();
    int ncols = hr.u32AsInt();
    int dirBytes = hr.u32AsInt();
    int payloadBytes = hr.u32AsInt();
    long dirCrc = hr.u32();
    hr.u32();                 // reserved
    if (magic != CU_MAGIC) throw new Wire.FormatException("bad compression unit magic");
    if (version != 1) throw new Wire.FormatException("unsupported unit version " + version);
    if (rows != u.rows || ncols != schema.size()) {
      throw new Wire.FormatException("compression unit disagrees with the extent index");
    }

    int dirStart = (int) u.offset + CU_HEADER;
    if (crc32c(file, dirStart, dirBytes) != dirCrc) {
      throw new Wire.FormatException("compression unit directory checksum mismatch");
    }

    Wire.Reader dr = new Wire.Reader(file, dirStart, dirBytes);
    List<ChunkRef> refs = new ArrayList<>(ncols);
    for (int c = 0; c < ncols; c++) {
      ChunkRef ref = new ChunkRef();
      ref.encoding = dr.u8();
      ref.offset = dr.u32AsInt();
      ref.length = dr.u32AsInt();
      ref.crc = dr.u32();
      ref.zoneType = Type.of(dr.u8());
      switch (ref.zoneType) {
        case INT64: ref.imin = dr.u64(); ref.imax = dr.u64(); break;
        case DOUBLE: ref.dmin = dr.f64(); ref.dmax = dr.f64(); break;
        default: ref.smin = dr.str(); ref.smax = dr.str(); break;
      }
      if ((long) ref.offset + ref.length > payloadBytes) {
        throw new Wire.FormatException("chunk extends past the unit payload");
      }
      refs.add(ref);
    }
    return refs;
  }

  /**
   * Decodes the requested columns of one unit. Columns not listed are never
   * touched, so block mode gets the same IO elimination the cell does.
   */
  public ColumnarResult decodeUnit(int unit, List<Integer> columns) {
    UnitRef u = units.get(unit);
    List<ChunkRef> refs = directory(unit);
    int payloadBase = (int) u.offset + u.dirBytes;

    ColumnarResult out = new ColumnarResult();
    out.schema = schema;
    out.rows = u.rows;
    for (int c = 0; c < schema.size(); c++) {
      out.i64.add(null);
      out.f64.add(null);
      out.str.add(null);
    }

    for (int c : columns) {
      ChunkRef ref = refs.get(c);
      int start = payloadBase + ref.offset;
      if (crc32c(file, start, ref.length) != ref.crc) {
        throw new Wire.FormatException("chunk checksum mismatch in column " + schema.at(c).name);
      }
      bytesDecoded += ref.length;
      Wire.Reader r = new Wire.Reader(file, start, ref.length);
      switch (schema.at(c).type) {
        case INT64: out.i64.set(c, decodeInt64(ref.encoding, r, u.rows)); break;
        case DOUBLE: out.f64.set(c, decodeDouble(ref.encoding, r, u.rows)); break;
        default: out.str.set(c, decodeString(ref.encoding, r, u.rows)); break;
      }
    }
    return out;
  }

  /** Zone-map pruning, mirroring CanSkipUnit in src/scan/expr.cc. */
  public boolean canSkip(Expr e, List<ChunkRef> refs) {
    return !mightMatch(e, refs);
  }

  private boolean mightMatch(Expr e, List<ChunkRef> refs) {
    switch (e.op) {
      case TRUE:
        return true;
      case AND:
        for (Expr c : e.children) {
          if (!mightMatch(c, refs)) return false;
        }
        return true;
      case OR:
        for (Expr c : e.children) {
          if (mightMatch(c, refs)) return true;
        }
        return false;
      case NOT:
        // Negation is not modelled here, so never prune under it. Conservative
        // and correct; an optimistic skip would silently drop matching rows.
        return true;
      default:
        break;
    }
    if (e.column < 0 || e.column >= refs.size()) return true;
    ChunkRef z = refs.get(e.column);

    if (e.op == Expr.Op.PREFIX) {
      if (z.zoneType != Type.STRING) return true;
      String p = e.literal.s;
      if (p.isEmpty()) return true;
      if (z.smax.compareTo(p) < 0) return false;
      StringBuilder upper = new StringBuilder(p);
      while (upper.length() > 0 && upper.charAt(upper.length() - 1) == 0xFFFF) {
        upper.setLength(upper.length() - 1);
      }
      if (upper.length() == 0) return true;
      upper.setCharAt(upper.length() - 1, (char) (upper.charAt(upper.length() - 1) + 1));
      return z.smin.compareTo(upper.toString()) < 0;
    }

    if (e.op == Expr.Op.IN) {
      for (Types.Value v : e.set) {
        if (rangeMightSatisfy(Expr.Op.EQ, z, v)) return true;
      }
      return false;
    }
    if (e.literal.type != z.zoneType) return true;
    return rangeMightSatisfy(e.op, z, e.literal);
  }

  private boolean rangeMightSatisfy(Expr.Op op, ChunkRef z, Types.Value lit) {
    int cl, ch;
    switch (z.zoneType) {
      case INT64: cl = Long.compare(z.imin, lit.i); ch = Long.compare(z.imax, lit.i); break;
      case DOUBLE: cl = Double.compare(z.dmin, lit.d); ch = Double.compare(z.dmax, lit.d); break;
      default: cl = z.smin.compareTo(lit.s); ch = z.smax.compareTo(lit.s); break;
    }
    switch (op) {
      case EQ: return cl <= 0 && ch >= 0;
      case LT: return cl < 0;
      case LE: return cl <= 0;
      case GT: return ch > 0;
      case GE: return ch >= 0;
      case NE: return !(cl == 0 && ch == 0);
      default: return true;
    }
  }

  // ------------------------------------------------------------- decoders

  private static long[] decodeInt64(int encoding, Wire.Reader r, int count) {
    long[] out = new long[count];
    switch (encoding) {
      case 1: {  // raw
        for (int i = 0; i < count; i++) out[i] = r.u64();
        return out;
      }
      case 2: {  // frame of reference
        long min = r.u64();
        int w = r.u8();
        long[] packed = bitUnpack(r, count, w);
        for (int i = 0; i < count; i++) out[i] = min + packed[i];
        return out;
      }
      case 3: {  // run length
        int runs = r.u32AsInt();
        int pos = 0;
        for (int k = 0; k < runs; k++) {
          long v = r.u64();
          int len = r.u32AsInt();
          if (len == 0 || pos + len > count) throw new Wire.FormatException("i64.rle overflow");
          for (int i = 0; i < len; i++) out[pos++] = v;
        }
        if (pos != count) throw new Wire.FormatException("i64.rle count mismatch");
        return out;
      }
      case 4: {  // delta
        out[0] = r.u64();
        int w = r.u8();
        if (count > 1) {
          long[] d = bitUnpack(r, count - 1, w);
          for (int i = 1; i < count; i++) out[i] = out[i - 1] + unzigzag(d[i - 1]);
        }
        return out;
      }
      default:
        throw new Wire.FormatException("unknown int64 encoding " + encoding);
    }
  }

  private static double[] decodeDouble(int encoding, Wire.Reader r, int count) {
    double[] out = new double[count];
    if (encoding == 20) {
      for (int i = 0; i < count; i++) out[i] = r.f64();
      return out;
    }
    if (encoding == 21) {
      int runs = r.u32AsInt();
      int pos = 0;
      for (int k = 0; k < runs; k++) {
        double v = r.f64();
        int len = r.u32AsInt();
        if (len == 0 || pos + len > count) throw new Wire.FormatException("f64.rle overflow");
        for (int i = 0; i < len; i++) out[pos++] = v;
      }
      if (pos != count) throw new Wire.FormatException("f64.rle count mismatch");
      return out;
    }
    throw new Wire.FormatException("unknown double encoding " + encoding);
  }

  private static String[] decodeString(int encoding, Wire.Reader r, int count) {
    String[] out = new String[count];
    if (encoding == 10) {
      for (int i = 0; i < count; i++) out[i] = r.str();
      return out;
    }
    if (encoding == 11) {
      int n = r.u32AsInt();
      String[] dict = new String[n];
      for (int i = 0; i < n; i++) dict[i] = r.str();
      int w = r.u8();
      long[] codes = bitUnpack(r, count, w);
      for (int i = 0; i < count; i++) {
        if (codes[i] < 0 || codes[i] >= n) {
          throw new Wire.FormatException("dictionary code out of range");
        }
        out[i] = dict[(int) codes[i]];
      }
      return out;
    }
    throw new Wire.FormatException("unknown string encoding " + encoding);
  }

  /** LSB-first fixed-width unpacking, matching BitPack in src/compress/codec.cc. */
  private static long[] bitUnpack(Wire.Reader r, int n, int width) {
    long[] out = new long[n];
    if (width == 0) return out;
    if (width < 0 || width > 64) throw new Wire.FormatException("bad bit width " + width);
    int bytes = (int) (((long) n * width + 7) / 8);
    byte[] buf = r.bytes(bytes);

    long bitpos = 0;
    for (int i = 0; i < n; i++) {
      long val = 0;
      int got = 0;
      long bp = bitpos;
      while (got < width) {
        int off = (int) (bp & 7);
        int take = Math.min(8 - off, width - got);
        int chunk = (buf[(int) (bp >> 3)] >> off) & ((1 << take) - 1);
        val |= ((long) chunk) << got;
        got += take;
        bp += take;
      }
      out[i] = val;
      bitpos += width;
    }
    return out;
  }

  private static long unzigzag(long v) { return (v >>> 1) ^ -(v & 1); }

  private static long crc32c(byte[] b, int off, int len) {
    CRC32C c = new CRC32C();
    c.update(b, off, len);
    return c.getValue();
  }
}
