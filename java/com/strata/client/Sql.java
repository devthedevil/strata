package com.strata.client;

import com.strata.client.Scan.AggKind;
import com.strata.client.Scan.Aggregate;
import com.strata.client.Types.Schema;
import com.strata.client.Types.Type;
import com.strata.client.Types.Value;

import java.util.ArrayList;
import java.util.List;

/**
 * A small SELECT parser.
 *
 * <p>Deliberately narrow: single table, no joins, no grouping. The grammar
 * covers exactly what a storage cell can evaluate, plus the shapes it cannot,
 * so the planner has something concrete to reject. A parser that accepted more
 * than the engine implements would push the failure to run time.
 *
 * <pre>
 *   SELECT ( * | col, ... | agg, ... ) FROM table [ WHERE expr ] [ LIMIT n ]
 *   expr    := orExpr
 *   orExpr  := andExpr ( OR andExpr )*
 *   andExpr := notExpr ( AND notExpr )*
 *   notExpr := NOT notExpr | primary
 *   primary := '(' expr ')' | predicate
 *   predicate := ident ( cmp literal | IN '(' literal, ... ')' | LIKE 'prefix%' )
 * </pre>
 */
public final class Sql {

  public static final class Query {
    public String table = "";
    public final List<Integer> projection = new ArrayList<>();
    public final List<Aggregate> aggregates = new ArrayList<>();
    public Expr filter;
    public long limit = 0;
    public boolean selectStar = false;
  }

  public static final class ParseException extends RuntimeException {
    private static final long serialVersionUID = 1L;

    public ParseException(String m) { super(m); }
  }

  // --------------------------------------------------------------- lexer

  private enum Kind { IDENT, NUMBER, STRING, OP, PUNCT, END }

  private static final class Token {
    final Kind kind;
    final String text;

    Token(Kind k, String t) { kind = k; text = t; }

    @Override
    public String toString() { return text.isEmpty() ? "end of input" : "'" + text + "'"; }
  }

  private static List<Token> lex(String s) {
    List<Token> out = new ArrayList<>();
    int i = 0;
    while (i < s.length()) {
      char c = s.charAt(i);
      if (Character.isWhitespace(c)) { i++; continue; }

      if (c == '\'' || c == '"') {
        char quote = c;
        StringBuilder sb = new StringBuilder();
        i++;
        while (i < s.length() && s.charAt(i) != quote) {
          // Doubling the quote escapes it, as in standard SQL.
          if (s.charAt(i) == quote && i + 1 < s.length() && s.charAt(i + 1) == quote) {
            sb.append(quote);
            i += 2;
            continue;
          }
          sb.append(s.charAt(i++));
        }
        if (i >= s.length()) throw new ParseException("unterminated string literal");
        i++;
        out.add(new Token(Kind.STRING, sb.toString()));
        continue;
      }

      if (Character.isDigit(c) || (c == '-' && i + 1 < s.length() && Character.isDigit(s.charAt(i + 1)))) {
        int start = i++;
        while (i < s.length() && (Character.isDigit(s.charAt(i)) || s.charAt(i) == '.'
            || s.charAt(i) == 'e' || s.charAt(i) == 'E'
            || ((s.charAt(i) == '-' || s.charAt(i) == '+')
                && (s.charAt(i - 1) == 'e' || s.charAt(i - 1) == 'E')))) {
          i++;
        }
        out.add(new Token(Kind.NUMBER, s.substring(start, i)));
        continue;
      }

      if (Character.isLetter(c) || c == '_') {
        int start = i;
        while (i < s.length() && (Character.isLetterOrDigit(s.charAt(i)) || s.charAt(i) == '_')) i++;
        out.add(new Token(Kind.IDENT, s.substring(start, i)));
        continue;
      }

      if (c == '<' && i + 1 < s.length() && s.charAt(i + 1) == '>') {
        out.add(new Token(Kind.OP, "!="));
        i += 2;
        continue;
      }
      if ((c == '<' || c == '>' || c == '!' || c == '=')
          && i + 1 < s.length() && s.charAt(i + 1) == '=') {
        out.add(new Token(Kind.OP, s.substring(i, i + 2)));
        i += 2;
        continue;
      }
      if (c == '<' || c == '>' || c == '=') {
        out.add(new Token(Kind.OP, String.valueOf(c)));
        i++;
        continue;
      }
      if (c == '(' || c == ')' || c == ',' || c == '*') {
        out.add(new Token(Kind.PUNCT, String.valueOf(c)));
        i++;
        continue;
      }
      throw new ParseException("unexpected character '" + c + "' at offset " + i);
    }
    out.add(new Token(Kind.END, ""));
    return out;
  }

  // -------------------------------------------------------------- parser

  private final List<Token> toks;
  private int pos = 0;
  private final Schema schema;

  private Sql(String text, Schema schema) {
    this.toks = lex(text);
    this.schema = schema;
  }

  public static Query parse(String text, Schema schema) {
    Sql p = new Sql(text, schema);
    Query q = p.parseSelect();
    p.expectEnd();
    return q;
  }

  private Token peek() { return toks.get(pos); }

  private Token next() { return toks.get(pos++); }

  private boolean atKeyword(String kw) {
    Token t = peek();
    return t.kind == Kind.IDENT && t.text.equalsIgnoreCase(kw);
  }

  private boolean acceptKeyword(String kw) {
    if (!atKeyword(kw)) return false;
    pos++;
    return true;
  }

  private void expectKeyword(String kw) {
    if (!acceptKeyword(kw)) throw new ParseException("expected " + kw + ", found " + peek());
  }

  private boolean acceptPunct(String p) {
    Token t = peek();
    if (t.kind == Kind.PUNCT && t.text.equals(p)) { pos++; return true; }
    return false;
  }

  private void expectPunct(String p) {
    if (!acceptPunct(p)) throw new ParseException("expected '" + p + "', found " + peek());
  }

  private void expectEnd() {
    if (peek().kind != Kind.END) throw new ParseException("unexpected trailing input " + peek());
  }

  private Query parseSelect() {
    Query q = new Query();
    expectKeyword("SELECT");

    if (acceptPunct("*")) {
      q.selectStar = true;
      for (int i = 0; i < schema.size(); i++) q.projection.add(i);
    } else {
      do {
        parseSelectItem(q);
      } while (acceptPunct(","));
    }

    if (!q.projection.isEmpty() && !q.aggregates.isEmpty()) {
      // Mixing them needs GROUP BY semantics, which no tier here implements.
      throw new ParseException("cannot select columns and aggregates together without GROUP BY");
    }

    expectKeyword("FROM");
    Token t = next();
    if (t.kind != Kind.IDENT) throw new ParseException("expected a table name, found " + t);
    q.table = t.text;

    if (acceptKeyword("WHERE")) q.filter = parseExpr();
    if (acceptKeyword("LIMIT")) {
      Token n = next();
      if (n.kind != Kind.NUMBER) throw new ParseException("LIMIT wants a number, found " + n);
      q.limit = Long.parseLong(n.text);
    }
    return q;
  }

  private void parseSelectItem(Query q) {
    Token t = next();
    if (t.kind != Kind.IDENT) throw new ParseException("expected a column or aggregate, found " + t);

    // An identifier followed by '(' is an aggregate call.
    if (peek().kind == Kind.PUNCT && peek().text.equals("(")) {
      pos++;
      AggKind kind = aggKind(t.text);
      int column;
      if (acceptPunct("*")) {
        if (kind != AggKind.COUNT) throw new ParseException(t.text + "(*) is not meaningful");
        column = -1;
      } else {
        Token c = next();
        if (c.kind != Kind.IDENT) throw new ParseException("expected a column inside " + t.text);
        column = requireColumn(c.text);
        Type ct = schema.at(column).type;
        if ((kind == AggKind.SUM || kind == AggKind.AVG) && ct == Type.STRING) {
          throw new ParseException(t.text + " does not apply to the string column " + c.text);
        }
      }
      expectPunct(")");
      q.aggregates.add(new Aggregate(kind, column));
      return;
    }
    q.projection.add(requireColumn(t.text));
  }

  private static AggKind aggKind(String name) {
    switch (name.toUpperCase()) {
      case "COUNT": return AggKind.COUNT;
      case "SUM": return AggKind.SUM;
      case "MIN": return AggKind.MIN;
      case "MAX": return AggKind.MAX;
      case "AVG": return AggKind.AVG;
      default: throw new ParseException("unknown function " + name + "()");
    }
  }

  private int requireColumn(String name) {
    int idx = schema.indexOf(name);
    if (idx < 0) throw new ParseException("unknown column '" + name + "'");
    return idx;
  }

  private Expr parseExpr() { return parseOr(); }

  private Expr parseOr() {
    List<Expr> kids = new ArrayList<>();
    kids.add(parseAnd());
    while (acceptKeyword("OR")) kids.add(parseAnd());
    return kids.size() == 1 ? kids.get(0) : Expr.or(kids);
  }

  private Expr parseAnd() {
    List<Expr> kids = new ArrayList<>();
    kids.add(parseNot());
    while (acceptKeyword("AND")) kids.add(parseNot());
    return kids.size() == 1 ? kids.get(0) : Expr.and(kids);
  }

  private Expr parseNot() {
    if (acceptKeyword("NOT")) return Expr.not(parseNot());
    return parsePrimary();
  }

  private Expr parsePrimary() {
    if (acceptPunct("(")) {
      Expr e = parseExpr();
      expectPunct(")");
      return e;
    }
    Token t = next();
    if (t.kind != Kind.IDENT) throw new ParseException("expected a column name, found " + t);
    int col = requireColumn(t.text);
    Type ct = schema.at(col).type;

    if (acceptKeyword("IN")) {
      expectPunct("(");
      List<Value> vals = new ArrayList<>();
      do {
        vals.add(literal(ct));
      } while (acceptPunct(","));
      expectPunct(")");
      if (vals.isEmpty()) throw new ParseException("IN needs at least one value");
      return Expr.in(col, vals);
    }

    if (acceptKeyword("LIKE")) {
      if (ct != Type.STRING) throw new ParseException("LIKE applies to string columns only");
      Token p = next();
      if (p.kind != Kind.STRING) throw new ParseException("LIKE wants a quoted pattern");
      String pat = p.text;
      // Only a trailing-wildcard pattern maps onto something a cell can do with
      // a zone map. Anything else is reported rather than silently mis-handled.
      int star = pat.indexOf('%');
      if (star < 0) return Expr.cmp(Expr.Op.EQ, col, Value.ofString(pat));
      if (star != pat.length() - 1) {
        throw new ParseException("only a trailing % is supported in LIKE patterns");
      }
      return Expr.prefix(col, pat.substring(0, star));
    }

    Token op = next();
    if (op.kind != Kind.OP) throw new ParseException("expected a comparison, found " + op);
    Expr.Op o;
    switch (op.text) {
      case "=": o = Expr.Op.EQ; break;
      case "!=": o = Expr.Op.NE; break;
      case "<": o = Expr.Op.LT; break;
      case "<=": o = Expr.Op.LE; break;
      case ">": o = Expr.Op.GT; break;
      case ">=": o = Expr.Op.GE; break;
      default: throw new ParseException("unknown operator " + op);
    }
    return Expr.cmp(o, col, literal(ct));
  }

  private Value literal(Type want) {
    Token t = next();
    switch (want) {
      case INT64:
        if (t.kind != Kind.NUMBER) throw new ParseException("expected an integer, found " + t);
        try {
          return Value.ofInt(Long.parseLong(t.text));
        } catch (NumberFormatException e) {
          throw new ParseException("not an integer: " + t.text);
        }
      case DOUBLE:
        if (t.kind != Kind.NUMBER) throw new ParseException("expected a number, found " + t);
        return Value.ofDouble(Double.parseDouble(t.text));
      default:
        if (t.kind != Kind.STRING) throw new ParseException("expected a quoted string, found " + t);
        return Value.ofString(t.text);
    }
  }
}
