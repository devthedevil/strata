package com.strata.client;

import java.util.ArrayList;
import java.util.List;

/** Column types, schemas and literals. Mirrors src/format/schema.h. */
public final class Types {

  public enum Type {
    INT64(1), DOUBLE(2), STRING(3);

    public final int value;

    Type(int v) { this.value = v; }

    public static Type of(int v) {
      switch (v) {
        case 1: return INT64;
        case 2: return DOUBLE;
        case 3: return STRING;
        default: throw new Wire.FormatException("unknown column type " + v);
      }
    }

    public static Type parse(String s) {
      switch (s.toLowerCase()) {
        case "int": case "int64": case "bigint": return INT64;
        case "float": case "double": return DOUBLE;
        case "text": case "string": case "varchar": return STRING;
        default: throw new IllegalArgumentException("unknown type " + s);
      }
    }
  }

  public static final class Column {
    public final String name;
    public final Type type;

    public Column(String name, Type type) { this.name = name; this.type = type; }
  }

  public static final class Schema {
    public final List<Column> columns = new ArrayList<>();

    public int size() { return columns.size(); }

    public Column at(int i) { return columns.get(i); }

    public Schema add(String name, Type t) {
      columns.add(new Column(name, t));
      return this;
    }

    /** Returns -1 when the column is absent; callers turn that into a plan error. */
    public int indexOf(String name) {
      for (int i = 0; i < columns.size(); i++) {
        if (columns.get(i).name.equalsIgnoreCase(name)) return i;
      }
      return -1;
    }

    public void encode(Wire.Buf b) {
      b.u32(columns.size());
      for (Column c : columns) {
        b.str(c.name);
        b.u8(c.type.value);
      }
    }

    public static Schema decode(Wire.Reader r) {
      int n = r.u32AsInt();
      if (n > 4096) throw new Wire.FormatException("implausible column count " + n);
      Schema s = new Schema();
      for (int i = 0; i < n; i++) {
        String name = r.str();
        s.add(name, Type.of(r.u8()));
      }
      return s;
    }
  }

  /** A single typed literal. */
  public static final class Value implements Comparable<Value> {
    public final Type type;
    public final long i;
    public final double d;
    public final String s;

    private Value(Type t, long i, double d, String s) {
      this.type = t; this.i = i; this.d = d; this.s = s;
    }

    public static Value ofInt(long v) { return new Value(Type.INT64, v, 0, null); }

    public static Value ofDouble(double v) { return new Value(Type.DOUBLE, 0, v, null); }

    public static Value ofString(String v) { return new Value(Type.STRING, 0, 0, v); }

    public void encode(Wire.Buf b) {
      b.u8(type.value);
      switch (type) {
        case INT64: b.u64(i); break;
        case DOUBLE: b.f64(d); break;
        case STRING: b.str(s); break;
      }
    }

    public static Value decode(Wire.Reader r) {
      Type t = Type.of(r.u8());
      switch (t) {
        case INT64: return ofInt(r.u64());
        case DOUBLE: return ofDouble(r.f64());
        default: return ofString(r.str());
      }
    }

    @Override
    public int compareTo(Value o) {
      switch (type) {
        case INT64: return Long.compare(i, o.i);
        case DOUBLE:
          // NaN sorts last so the ordering stays total, matching CompareValues
          // in the C++ tier.
          if (Double.isNaN(d) && Double.isNaN(o.d)) return 0;
          if (Double.isNaN(d)) return 1;
          if (Double.isNaN(o.d)) return -1;
          return Double.compare(d, o.d);
        default: return s.compareTo(o.s);
      }
    }

    @Override
    public String toString() {
      switch (type) {
        case INT64: return Long.toString(i);
        case DOUBLE: return trimDouble(d);
        default: return s;
      }
    }

    private static String trimDouble(double v) {
      if (v == Math.rint(v) && !Double.isInfinite(v) && Math.abs(v) < 1e15) {
        return String.format("%.2f", v);
      }
      return String.format("%.6g", v);
    }
  }

  /** Column-major result block. */
  public static final class ColumnarResult {
    public Schema schema = new Schema();
    public int rows = 0;
    public List<long[]> i64 = new ArrayList<>();
    public List<double[]> f64 = new ArrayList<>();
    public List<String[]> str = new ArrayList<>();

    /**
     * Drops all but the first n rows. A distributed LIMIT has to be re-applied
     * after the merge: each cell honours the limit over its own extents, so the
     * union can hold up to limit rows per cell.
     */
    public void truncate(int n) {
      if (n >= rows) return;
      for (int c = 0; c < schema.size(); c++) {
        switch (schema.at(c).type) {
          case INT64: i64.set(c, java.util.Arrays.copyOf(i64.get(c), n)); break;
          case DOUBLE: f64.set(c, java.util.Arrays.copyOf(f64.get(c), n)); break;
          default: str.set(c, java.util.Arrays.copyOf(str.get(c), n)); break;
        }
      }
      rows = n;
    }

    public String cellAt(int col, int row) {
      switch (schema.at(col).type) {
        case INT64: return Long.toString(i64.get(col)[row]);
        case DOUBLE: return String.format("%.2f", f64.get(col)[row]);
        default: return str.get(col)[row];
      }
    }
  }

  private Types() {}
}
