package com.strata.client;

import com.strata.client.Types.ColumnarResult;
import com.strata.client.Types.Schema;
import com.strata.client.Types.Type;
import com.strata.client.Types.Value;

import java.util.ArrayList;
import java.util.List;

/** Scan requests, results and aggregate state. Mirrors src/scan/scan.h. */
public final class Scan {

  public enum AggKind {
    COUNT(1), SUM(2), MIN(3), MAX(4), AVG(5);

    public final int value;

    AggKind(int v) { this.value = v; }

    public static AggKind of(int v) {
      for (AggKind k : values()) {
        if (k.value == v) return k;
      }
      throw new Wire.FormatException("unknown aggregate kind " + v);
    }
  }

  public static final class Aggregate {
    public final AggKind kind;
    public final int column;   // -1 means COUNT(*)

    public Aggregate(AggKind kind, int column) { this.kind = kind; this.column = column; }

    public String describe(Schema s) {
      String arg = column < 0 ? "*" : s.at(column).name;
      return kind.name() + "(" + arg + ")";
    }
  }

  /**
   * Partial aggregate state. Merging is associative and commutative, which is
   * what lets the coordinator accept cell replies in any order and discard a
   * duplicate from a re-driven partition without corrupting the answer.
   */
  public static final class AggPartial {
    public AggKind kind = AggKind.COUNT;
    public long count = 0;
    public boolean hasAcc = false;
    public Value acc;

    public void accumulate(Value v) {
      count++;
      switch (kind) {
        case COUNT:
          return;
        case SUM:
        case AVG:
          if (!hasAcc) { acc = v; hasAcc = true; return; }
          acc = acc.type == Type.INT64 ? Value.ofInt(acc.i + v.i) : Value.ofDouble(acc.d + v.d);
          return;
        case MIN:
          if (!hasAcc || v.compareTo(acc) < 0) { acc = v; hasAcc = true; }
          return;
        default:
          if (!hasAcc || v.compareTo(acc) > 0) { acc = v; hasAcc = true; }
      }
    }

    public void merge(AggPartial o) {
      if (o.count == 0 && !o.hasAcc) return;
      count += o.count;
      if (!o.hasAcc) return;
      if (!hasAcc) { acc = o.acc; hasAcc = true; return; }
      switch (kind) {
        case COUNT: break;
        case SUM:
        case AVG:
          acc = acc.type == Type.INT64 ? Value.ofInt(acc.i + o.acc.i)
                                       : Value.ofDouble(acc.d + o.acc.d);
          break;
        case MIN:
          if (o.acc.compareTo(acc) < 0) acc = o.acc;
          break;
        default:
          if (o.acc.compareTo(acc) > 0) acc = o.acc;
      }
    }

    public Value finalValue() {
      switch (kind) {
        case COUNT:
          return Value.ofInt(count);
        case AVG: {
          if (count == 0 || !hasAcc) return Value.ofDouble(0);
          double sum = acc.type == Type.INT64 ? (double) acc.i : acc.d;
          return Value.ofDouble(sum / count);
        }
        default:
          return hasAcc ? acc : Value.ofInt(0);
      }
    }

    public static AggPartial decode(Wire.Reader r) {
      AggPartial p = new AggPartial();
      p.kind = AggKind.of(r.u8());
      p.count = r.u64();
      p.hasAcc = r.u8() != 0;
      if (p.hasAcc) p.acc = Value.decode(r);
      return p;
    }
  }

  public static final class ScanStats {
    public long unitsTotal, unitsPruned, rowsScanned, rowsQualified;
    public long bytesEligible, bytesRead, bytesReturned;
    public long cacheHits, cacheMisses;

    public void merge(ScanStats o) {
      unitsTotal += o.unitsTotal;
      unitsPruned += o.unitsPruned;
      rowsScanned += o.rowsScanned;
      rowsQualified += o.rowsQualified;
      bytesEligible += o.bytesEligible;
      bytesRead += o.bytesRead;
      bytesReturned += o.bytesReturned;
      cacheHits += o.cacheHits;
      cacheMisses += o.cacheMisses;
    }

    /** Not clamped: a negative value means block mode would have shipped less. */
    public double offloadEfficiency() {
      if (bytesEligible == 0) return 0;
      return 1.0 - (double) bytesReturned / (double) bytesEligible;
    }

    public static ScanStats decode(Wire.Reader r) {
      ScanStats s = new ScanStats();
      s.unitsTotal = r.u64();
      s.unitsPruned = r.u64();
      s.rowsScanned = r.u64();
      s.rowsQualified = r.u64();
      s.bytesEligible = r.u64();
      s.bytesRead = r.u64();
      s.bytesReturned = r.u64();
      s.cacheHits = r.u64();
      s.cacheMisses = r.u64();
      return s;
    }
  }

  public enum CachePolicy { DEFAULT, NONE, KEEP }

  public static final class ScanRequest {
    public String table = "";
    public String requestId = "";
    public List<Integer> projection = new ArrayList<>();
    public List<Aggregate> aggregates = new ArrayList<>();
    public List<Long> extents = new ArrayList<>();
    public Expr filter;
    public long limit = 0;
    public CachePolicy cache = CachePolicy.DEFAULT;

    public byte[] encode() {
      Wire.Buf b = new Wire.Buf();
      b.str(table);
      b.str(requestId);
      b.u32(projection.size());
      for (int c : projection) b.u32(c);
      b.u32(aggregates.size());
      for (Aggregate a : aggregates) {
        b.u8(a.kind.value);
        b.u64(a.column);
      }
      b.u32(extents.size());
      for (long e : extents) b.u64(e);
      b.u64(limit);
      b.u8(cache.ordinal());
      b.u8(filter != null ? 1 : 0);
      if (filter != null) filter.encode(b);
      return b.toBytes();
    }
  }

  public static final class ScanResult {
    public ColumnarResult rows = new ColumnarResult();
    public List<AggPartial> aggregates = new ArrayList<>();
    public ScanStats stats = new ScanStats();
    public List<Long> extentsCompleted = new ArrayList<>();

    public static ScanResult decode(Wire.Reader r) {
      ScanResult res = new ScanResult();
      Schema s = Schema.decode(r);
      long rows = r.u64();
      if (rows > Integer.MAX_VALUE) throw new Wire.FormatException("result too large");
      res.rows.schema = s;
      res.rows.rows = (int) rows;
      for (int i = 0; i < s.size(); i++) {
        res.rows.i64.add(null);
        res.rows.f64.add(null);
        res.rows.str.add(null);
      }
      for (int i = 0; i < s.size(); i++) {
        switch (s.at(i).type) {
          case INT64: {
            long[] v = new long[(int) rows];
            for (int k = 0; k < rows; k++) v[k] = r.u64();
            res.rows.i64.set(i, v);
            break;
          }
          case DOUBLE: {
            double[] v = new double[(int) rows];
            for (int k = 0; k < rows; k++) v[k] = r.f64();
            res.rows.f64.set(i, v);
            break;
          }
          default: {
            String[] v = new String[(int) rows];
            for (int k = 0; k < rows; k++) v[k] = r.str();
            res.rows.str.set(i, v);
            break;
          }
        }
      }
      int na = r.u32AsInt();
      for (int i = 0; i < na; i++) res.aggregates.add(AggPartial.decode(r));
      res.stats = ScanStats.decode(r);
      int ne = r.u32AsInt();
      for (int i = 0; i < ne; i++) res.extentsCompleted.add(r.u64());
      return res;
    }

    /** Concatenates rows and merges partials. Order-independent by construction. */
    public void mergeFrom(ScanResult part) {
      if (rows.schema.size() == 0 && part.rows.schema.size() > 0) {
        rows.schema = part.rows.schema;
        for (int i = 0; i < rows.schema.size(); i++) {
          rows.i64.add(new long[0]);
          rows.f64.add(new double[0]);
          rows.str.add(new String[0]);
        }
      }
      for (int c = 0; c < part.rows.schema.size(); c++) {
        switch (part.rows.schema.at(c).type) {
          case INT64: rows.i64.set(c, concat(rows.i64.get(c), part.rows.i64.get(c))); break;
          case DOUBLE: rows.f64.set(c, concat(rows.f64.get(c), part.rows.f64.get(c))); break;
          default: rows.str.set(c, concat(rows.str.get(c), part.rows.str.get(c))); break;
        }
      }
      rows.rows += part.rows.rows;

      if (aggregates.isEmpty() && !part.aggregates.isEmpty()) {
        for (AggPartial p : part.aggregates) {
          AggPartial fresh = new AggPartial();
          fresh.kind = p.kind;
          aggregates.add(fresh);
        }
      }
      for (int i = 0; i < part.aggregates.size() && i < aggregates.size(); i++) {
        aggregates.get(i).merge(part.aggregates.get(i));
      }
      stats.merge(part.stats);
      extentsCompleted.addAll(part.extentsCompleted);
    }

    private static long[] concat(long[] a, long[] b) {
      if (a == null) return b;
      long[] out = new long[a.length + b.length];
      System.arraycopy(a, 0, out, 0, a.length);
      System.arraycopy(b, 0, out, a.length, b.length);
      return out;
    }

    private static double[] concat(double[] a, double[] b) {
      if (a == null) return b;
      double[] out = new double[a.length + b.length];
      System.arraycopy(a, 0, out, 0, a.length);
      System.arraycopy(b, 0, out, a.length, b.length);
      return out;
    }

    private static String[] concat(String[] a, String[] b) {
      if (a == null) return b;
      String[] out = new String[a.length + b.length];
      System.arraycopy(a, 0, out, 0, a.length);
      System.arraycopy(b, 0, out, a.length, b.length);
      return out;
    }
  }

  private Scan() {}
}
