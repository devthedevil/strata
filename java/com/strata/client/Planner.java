package com.strata.client;

import com.strata.client.Scan.Aggregate;
import com.strata.client.Scan.CachePolicy;
import com.strata.client.Scan.ScanRequest;
import com.strata.client.Types.Schema;
import com.strata.client.Types.Type;

import java.io.IOException;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Decides how a query should run.
 *
 * <p>Two separate questions, answered in order:
 *
 * <ol>
 *   <li><b>Can</b> the cells evaluate it? Anything outside the closed operator
 *       set has to run in block mode. This is a correctness question.
 *   <li><b>Should</b> they? Offload ships decoded rows; block mode ships
 *       compressed blocks. For a non-selective query projecting most columns,
 *       the compressed blocks are smaller, and offloading would move more bytes
 *       than it saves. This is a cost question, and getting it wrong costs
 *       performance rather than correctness.
 * </ol>
 *
 * <p>The second question is why {@code ScanStats.offloadEfficiency()} is not
 * clamped at zero: the planner needs to see the negative case to learn from it.
 */
public final class Planner {

  public enum Mode { OFFLOAD, BLOCK }

  public static final class Plan {
    public Mode mode = Mode.OFFLOAD;
    public String reason = "predicate and projection are fully offloadable";
    public long estimatedEligibleBytes;
    public long estimatedReturnedBytes;
    public double estimatedSelectivity = 1.0;

    public String describe() {
      return String.format(
          "%s: %s (estimated %d bytes returned versus %d eligible, selectivity %.3f)",
          mode == Mode.OFFLOAD ? "offload to cells" : "block mode at the database tier",
          reason, estimatedReturnedBytes, estimatedEligibleBytes, estimatedSelectivity);
    }
  }

  /** Average shipped width of one value, used only for the cost comparison. */
  private static int widthOf(Type t) {
    switch (t) {
      case INT64: return 8;
      case DOUBLE: return 8;
      default: return 16;   // length prefix plus a short string
    }
  }

  /**
   * Asks the cells how large the segment actually is. Only the extents named as
   * the preferred replica are counted, so a mirrored segment is not double
   * counted.
   */
  public static long measureSegment(Coordinator coord, ClusterMap map, long[] rowsOut)
      throws IOException {
    Map<String, Set<Long>> wanted = new HashMap<>();
    for (ClusterMap.Partition p : map.partitions) {
      if (p.replicas.isEmpty()) continue;
      ClusterMap.Replica r = p.replicas.get(0);
      wanted.computeIfAbsent(r.cellId, k -> new HashSet<>()).addAll(r.extents);
    }

    long bytes = 0;
    long rows = 0;
    for (Map.Entry<String, Set<Long>> e : wanted.entrySet()) {
      Wire.Buf req = new Wire.Buf();
      req.str(map.segment);
      Wire.Reader r;
      try {
        r = coord.call(e.getKey(), CellClient.DESCRIBE_SEGMENT, req.toBytes());
      } catch (IOException ex) {
        // A cell that cannot be reached during planning is not fatal; the
        // estimate simply gets less precise.
        continue;
      }
      Status s = Status.decode(r);
      if (!s.isOk()) continue;
      r.str();                      // segment name
      Schema.decode(r);             // schema
      r.u64();                      // version
      r.u64();                      // next extent id
      int n = r.u32AsInt();
      for (int i = 0; i < n; i++) {
        long id = r.u64();
        long erows = r.u64();
        long ebytes = r.u64();
        r.u64();                    // extent version
        if (e.getValue().contains(id)) { bytes += ebytes; rows += erows; }
      }
    }
    if (rowsOut != null && rowsOut.length > 0) rowsOut[0] = rows;
    return bytes;
  }

  public static Plan plan(Sql.Query q, Schema schema, long eligibleBytes, long rows) {
    Plan p = new Plan();
    p.estimatedEligibleBytes = eligibleBytes;

    if (q.filter != null) {
      String why = q.filter.whyNotOffloadable(schema);
      if (why != null) {
        p.mode = Mode.BLOCK;
        p.reason = why;
        p.estimatedReturnedBytes = eligibleBytes;
        return p;
      }
      p.estimatedSelectivity = q.filter.estimateSelectivity();
    }

    // An aggregate returns a handful of bytes no matter how much it reads, so
    // offloading is unconditionally the right call.
    if (!q.aggregates.isEmpty()) {
      p.estimatedReturnedBytes = 32L * q.aggregates.size();
      p.reason = "aggregates collapse to a few bytes at the cell";
      return p;
    }

    int width = 0;
    for (int c : q.projection) width += widthOf(schema.at(c).type);
    long qualifying = Math.round(rows * p.estimatedSelectivity);
    if (q.limit > 0) qualifying = Math.min(qualifying, q.limit);
    p.estimatedReturnedBytes = qualifying * width;

    if (eligibleBytes > 0 && p.estimatedReturnedBytes >= eligibleBytes) {
      p.mode = Mode.BLOCK;
      p.reason = "decoded rows would exceed the compressed blocks; shipping blocks is cheaper";
    } else {
      p.reason = String.format("projecting %d of %d column(s) at about %.0f%% selectivity",
          q.projection.size(), schema.size(), 100.0 * p.estimatedSelectivity);
    }
    return p;
  }

  /** Turns a parsed query plus a plan into the request the cells will receive. */
  public static ScanRequest toRequest(Sql.Query q, ClusterMap map, Plan plan) {
    ScanRequest req = new ScanRequest();
    req.table = map.segment;
    req.projection.addAll(q.projection);
    req.aggregates.addAll(q.aggregates);
    req.filter = q.filter;
    req.limit = q.limit;
    // A large non-selective scan streams once; admitting it would evict the
    // working set of every other query for no benefit.
    boolean streaming = q.aggregates.isEmpty() && plan.estimatedSelectivity > 0.5;
    req.cache = streaming ? CachePolicy.NONE : CachePolicy.DEFAULT;
    return req;
  }

  /** Columns block mode has to decode: projected, filtered and aggregated. */
  public static void neededColumns(Sql.Query q, List<Integer> out) {
    for (int c : q.projection) {
      if (!out.contains(c)) out.add(c);
    }
    if (q.filter != null) {
      java.util.List<Integer> f = new java.util.ArrayList<>();
      q.filter.collectColumns(f);
      for (int c : f) {
        if (!out.contains(c)) out.add(c);
      }
    }
    for (Aggregate a : q.aggregates) {
      if (a.column >= 0 && !out.contains(a.column)) out.add(a.column);
    }
  }

  private Planner() {}
}
