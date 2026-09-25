package com.strata.client;

import com.strata.client.Types.Schema;
import com.strata.client.Types.Type;
import com.strata.client.Types.Value;

import java.util.ArrayList;
import java.util.List;

/**
 * Predicate tree. The operator set is closed and matches src/scan/expr.h
 * exactly: anything outside it cannot be offloaded, and the planner has to say
 * so before the query runs rather than have a cell reject it mid-scan.
 */
public final class Expr {

  public enum Op {
    EQ(1), NE(2), LT(3), LE(4), GT(5), GE(6),
    AND(20), OR(21), NOT(22), TRUE(30), IN(31), PREFIX(32);

    public final int value;

    Op(int v) { this.value = v; }
  }

  public final Op op;
  public int column = -1;
  public Value literal;
  public final List<Value> set = new ArrayList<>();
  public final List<Expr> children = new ArrayList<>();

  private Expr(Op op) { this.op = op; }

  public static Expr alwaysTrue() { return new Expr(Op.TRUE); }

  public static Expr cmp(Op op, int column, Value v) {
    Expr e = new Expr(op);
    e.column = column;
    e.literal = v;
    return e;
  }

  public static Expr prefix(int column, String p) {
    Expr e = new Expr(Op.PREFIX);
    e.column = column;
    e.literal = Value.ofString(p);
    return e;
  }

  public static Expr in(int column, List<Value> vals) {
    Expr e = new Expr(Op.IN);
    e.column = column;
    e.set.addAll(vals);
    return e;
  }

  public static Expr and(List<Expr> kids) {
    Expr e = new Expr(Op.AND);
    e.children.addAll(kids);
    return e;
  }

  public static Expr or(List<Expr> kids) {
    Expr e = new Expr(Op.OR);
    e.children.addAll(kids);
    return e;
  }

  public static Expr not(Expr kid) {
    Expr e = new Expr(Op.NOT);
    e.children.add(kid);
    return e;
  }

  public void encode(Wire.Buf b) {
    b.u8(op.value);
    switch (op) {
      case TRUE:
        break;
      case AND:
      case OR:
        b.u32(children.size());
        for (Expr c : children) c.encode(b);
        break;
      case NOT:
        children.get(0).encode(b);
        break;
      case IN:
        b.u32(column);
        b.u32(set.size());
        for (Value v : set) v.encode(b);
        break;
      default:
        b.u32(column);
        literal.encode(b);
        break;
    }
  }

  /** Columns the predicate reads, used for both planning and block-mode reads. */
  public void collectColumns(List<Integer> out) {
    if (column >= 0) out.add(column);
    for (Expr c : children) c.collectColumns(out);
  }

  /** Evaluates the predicate locally. This is the block-mode path. */
  public boolean matches(Types.ColumnarResult block, int row) {
    switch (op) {
      case TRUE:
        return true;
      case AND:
        for (Expr c : children) {
          if (!c.matches(block, row)) return false;
        }
        return true;
      case OR:
        for (Expr c : children) {
          if (c.matches(block, row)) return true;
        }
        return false;
      case NOT:
        return !children.get(0).matches(block, row);
      case PREFIX:
        return block.str.get(column)[row].startsWith(literal.s);
      case IN:
        for (Value v : set) {
          if (compare(block, row, v) == 0) return true;
        }
        return false;
      default:
        break;
    }
    int c = compare(block, row, literal);
    switch (op) {
      case EQ: return c == 0;
      case NE: return c != 0;
      case LT: return c < 0;
      case LE: return c <= 0;
      case GT: return c > 0;
      case GE: return c >= 0;
      default: throw new IllegalStateException("unhandled operator " + op);
    }
  }

  private int compare(Types.ColumnarResult block, int row, Value v) {
    switch (block.schema.at(column).type) {
      case INT64: return Long.compare(block.i64.get(column)[row], v.i);
      case DOUBLE: return Double.compare(block.f64.get(column)[row], v.d);
      default: return block.str.get(column)[row].compareTo(v.s);
    }
  }

  /**
   * Checks the predicate against a schema. Returns null when it is fine, or the
   * reason offload is impossible.
   */
  public String whyNotOffloadable(Schema s) {
    switch (op) {
      case TRUE:
        return null;
      case AND:
      case OR:
      case NOT:
        for (Expr c : children) {
          String why = c.whyNotOffloadable(s);
          if (why != null) return why;
        }
        return null;
      default:
        break;
    }
    if (column < 0 || column >= s.size()) return "predicate references an unknown column";
    Type ct = s.at(column).type;
    if (op == Op.PREFIX && ct != Type.STRING) {
      return "prefix match applies to string columns only";
    }
    if (op == Op.IN) {
      for (Value v : set) {
        if (v.type != ct) return "IN list type does not match column " + s.at(column).name;
      }
      return null;
    }
    if (op != Op.PREFIX && literal.type != ct) {
      return "literal type does not match column " + s.at(column).name;
    }
    return null;
  }

  /**
   * Rough selectivity estimate, used only to decide whether offloading is worth
   * it. Deliberately crude: the planner needs the order of magnitude, and a
   * wrong guess costs performance rather than correctness.
   */
  public double estimateSelectivity() {
    switch (op) {
      case TRUE: return 1.0;
      case AND: {
        double p = 1.0;
        for (Expr c : children) p *= c.estimateSelectivity();
        return p;
      }
      case OR: {
        double q = 1.0;
        for (Expr c : children) q *= (1.0 - c.estimateSelectivity());
        return 1.0 - q;
      }
      case NOT: return 1.0 - children.get(0).estimateSelectivity();
      case EQ: return 0.05;
      case NE: return 0.95;
      case IN: return Math.min(0.9, 0.05 * set.size());
      case PREFIX: return 0.15;
      default: return 0.33;   // an open range
    }
  }

  public String describe(Schema s) {
    String col = (column >= 0 && column < s.size()) ? s.at(column).name : ("c" + column);
    switch (op) {
      case TRUE: return "TRUE";
      case PREFIX: return col + " LIKE '" + literal.s + "%'";
      case NOT: return "NOT (" + children.get(0).describe(s) + ")";
      case IN: {
        StringBuilder sb = new StringBuilder(col).append(" IN (");
        for (int i = 0; i < set.size(); i++) {
          if (i > 0) sb.append(", ");
          sb.append(set.get(i));
        }
        return sb.append(')').toString();
      }
      case AND:
      case OR: {
        StringBuilder sb = new StringBuilder("(");
        for (int i = 0; i < children.size(); i++) {
          if (i > 0) sb.append(' ').append(op.name()).append(' ');
          sb.append(children.get(i).describe(s));
        }
        return sb.append(')').toString();
      }
      default: {
        String sym;
        switch (op) {
          case EQ: sym = "="; break;
          case NE: sym = "!="; break;
          case LT: sym = "<"; break;
          case LE: sym = "<="; break;
          case GT: sym = ">"; break;
          default: sym = ">="; break;
        }
        return col + " " + sym + " " + literal;
      }
    }
  }
}
