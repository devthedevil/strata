package com.strata.client;

import com.strata.client.Scan.AggPartial;
import com.strata.client.Scan.ScanRequest;
import com.strata.client.Scan.ScanResult;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/**
 * strata-sql: the database tier.
 *
 * <p>Parses a SELECT, decides whether the storage cells should evaluate it,
 * runs it, and prints the result alongside what the decision cost or saved.
 */
public final class Main {

  private static void usage() {
    System.err.println(
        "usage: strata-sql --cells LIST --map FILE [options] \"SELECT ...\"\n"
        + "\n"
        + "  --cells LIST     comma separated id=host:port\n"
        + "  --map FILE       cluster map written by 'stratactl load'\n"
        + "  --timeout-ms N   per-cell deadline (default 5000)\n"
        + "  --mode M         auto (default), offload, or block\n"
        + "  --verify         run the query both ways and compare the answers\n"
        + "  --explain        print the plan and exit without running\n"
        + "  --max-rows N     rows to print (default 20)\n");
  }

  public static void main(String[] args) {
    String cellsSpec = null;
    String mapPath = null;
    String sql = null;
    String mode = "auto";
    int timeoutMs = 5000;
    int maxRows = 20;
    boolean verify = false;
    boolean explain = false;

    for (int i = 0; i < args.length; i++) {
      String a = args[i];
      switch (a) {
        case "--cells": cellsSpec = args[++i]; break;
        case "--map": mapPath = args[++i]; break;
        case "--timeout-ms": timeoutMs = Integer.parseInt(args[++i]); break;
        case "--mode": mode = args[++i]; break;
        case "--max-rows": maxRows = Integer.parseInt(args[++i]); break;
        case "--verify": verify = true; break;
        case "--explain": explain = true; break;
        case "-h": case "--help": usage(); return;
        default:
          if (a.startsWith("--")) { System.err.println("unknown option " + a); usage(); System.exit(2); }
          sql = a;
      }
    }

    if (cellsSpec == null || mapPath == null || sql == null) { usage(); System.exit(2); }

    List<Coordinator.Cell> cells = new ArrayList<>();
    for (String part : Wire.splitCsv(cellsSpec)) {
      int eq = part.indexOf('=');
      if (eq < 0) { System.err.println("--cells wants id=host:port entries"); System.exit(2); }
      cells.add(new Coordinator.Cell(part.substring(0, eq), part.substring(eq + 1)));
    }

    int exit = 0;
    try (Coordinator coord = new Coordinator(cells, timeoutMs, 4)) {
      ClusterMap map = ClusterMap.load(mapPath);
      Sql.Query q = Sql.parse(sql, map.schema);
      if (!q.table.equalsIgnoreCase(map.segment)) {
        System.err.printf("query names table '%s' but the cluster map describes '%s'%n",
            q.table, map.segment);
        System.exit(2);
      }

      long[] rowsOut = new long[1];
      long eligible = Planner.measureSegment(coord, map, rowsOut);
      Planner.Plan plan = Planner.plan(q, map.schema, eligible, rowsOut[0]);
      if (mode.equals("offload")) { plan.mode = Planner.Mode.OFFLOAD; plan.reason = "forced by --mode"; }
      if (mode.equals("block")) { plan.mode = Planner.Mode.BLOCK; plan.reason = "forced by --mode"; }

      System.out.println("segment   " + map.segment + ", " + rowsOut[0] + " row(s), "
          + eligible + " compressed byte(s) across " + map.partitions.size()
          + " partition(s), replication " + map.replicationFactor());
      if (q.filter != null) System.out.println("predicate " + q.filter.describe(map.schema));
      System.out.println("plan      " + plan.describe());
      System.out.println("cells     " + coord.describeHealth());
      if (explain) return;

      if (verify) {
        exit = runVerify(coord, map, q, plan);
      } else {
        runOnce(coord, map, q, plan, maxRows);
      }
    } catch (Sql.ParseException e) {
      System.err.println("parse error: " + e.getMessage());
      exit = 2;
    } catch (Status.StrataException e) {
      System.err.println("query failed: " + e.status);
      exit = 1;
    } catch (Exception e) {
      System.err.println("error: " + e);
      exit = 1;
    }
    System.exit(exit);
  }

  private static ScanResult run(Coordinator coord, ClusterMap map, Sql.Query q,
                                Planner.Plan plan, Coordinator.Stats stats) throws Exception {
    ScanRequest req = Planner.toRequest(q, map, plan);
    if (plan.mode == Planner.Mode.OFFLOAD) {
      try {
        return coord.scan(map, req, stats);
      } catch (Status.StrataException e) {
        // A cell may reject a query the planner believed it could handle, for
        // instance after a rolling upgrade. Falling back is the whole reason
        // block mode exists.
        if (e.status.code() != Status.Code.NOT_SUPPORTED) throw e;
        System.out.println("note      cell reported " + e.status + "; falling back to block mode");
        plan.mode = Planner.Mode.BLOCK;
      }
    }
    List<Integer> needed = new ArrayList<>();
    Planner.neededColumns(q, needed);
    return coord.scanBlockMode(map, req, stats);
  }

  private static void runOnce(Coordinator coord, ClusterMap map, Sql.Query q,
                              Planner.Plan plan, int maxRows) throws Exception {
    Coordinator.Stats stats = new Coordinator.Stats();
    long t0 = System.nanoTime();
    ScanResult res = run(coord, map, q, plan, stats);
    double secs = (System.nanoTime() - t0) / 1e9;

    System.out.println();
    if (!res.aggregates.isEmpty()) {
      for (int i = 0; i < res.aggregates.size(); i++) {
        System.out.printf("%-24s %s%n", q.aggregates.get(i).describe(map.schema),
            res.aggregates.get(i).finalValue());
      }
    } else {
      printRows(res, maxRows);
    }
    printStats(res, stats, secs, plan);
  }

  /**
   * Runs the query offloaded and in block mode and compares. The answer must not
   * depend on where the work happened; this is the check that keeps the two
   * independent implementations of the format honest.
   */
  private static int runVerify(Coordinator coord, ClusterMap map, Sql.Query q,
                               Planner.Plan plan) throws Exception {
    Planner.Plan offload = new Planner.Plan();
    offload.mode = Planner.Mode.OFFLOAD;
    Planner.Plan block = new Planner.Plan();
    block.mode = Planner.Mode.BLOCK;

    Coordinator.Stats s1 = new Coordinator.Stats();
    Coordinator.Stats s2 = new Coordinator.Stats();
    long t0 = System.nanoTime();
    ScanResult a = run(coord, map, q, offload, s1);
    double secsA = (System.nanoTime() - t0) / 1e9;
    t0 = System.nanoTime();
    ScanResult b = run(coord, map, q, block, s2);
    double secsB = (System.nanoTime() - t0) / 1e9;

    List<String> problems = new ArrayList<>();
    if (!a.aggregates.isEmpty() || !b.aggregates.isEmpty()) {
      if (a.aggregates.size() != b.aggregates.size()) {
        problems.add("aggregate count differs");
      } else {
        for (int i = 0; i < a.aggregates.size(); i++) {
          AggPartial x = a.aggregates.get(i);
          AggPartial y = b.aggregates.get(i);
          String sx = x.finalValue().toString();
          String sy = y.finalValue().toString();
          if (!sx.equals(sy)) {
            problems.add(q.aggregates.get(i).describe(map.schema) + ": offload " + sx
                + " versus block " + sy);
          }
        }
      }
    }
    if (a.rows.rows != b.rows.rows) {
      problems.add("row count: offload " + a.rows.rows + " versus block " + b.rows.rows);
    } else if (a.rows.schema.size() > 0) {
      // Row order across cells is not defined, so compare sorted renderings.
      String[] ra = renderRows(a);
      String[] rb = renderRows(b);
      Arrays.sort(ra);
      Arrays.sort(rb);
      if (!Arrays.equals(ra, rb)) problems.add("row contents differ");
    }

    System.out.println();
    System.out.printf("offload    %.3f s, %d bytes returned%n", secsA, a.stats.bytesReturned);
    System.out.printf("block mode %.3f s, %d bytes returned%n", secsB, b.stats.bytesReturned);
    if (problems.isEmpty()) {
      System.out.println("verify     the two paths agree");
      return 0;
    }
    for (String p : problems) System.out.println("MISMATCH   " + p);
    return 1;
  }

  private static String[] renderRows(ScanResult res) {
    String[] out = new String[res.rows.rows];
    StringBuilder sb = new StringBuilder();
    for (int r = 0; r < res.rows.rows; r++) {
      sb.setLength(0);
      for (int c = 0; c < res.rows.schema.size(); c++) {
        if (c > 0) sb.append('\u0001');
        sb.append(res.rows.cellAt(c, r));
      }
      out[r] = sb.toString();
    }
    return out;
  }

  private static void printRows(ScanResult res, int maxRows) {
    StringBuilder head = new StringBuilder();
    for (int c = 0; c < res.rows.schema.size(); c++) {
      if (c > 0) head.append('\t');
      head.append(res.rows.schema.at(c).name);
    }
    System.out.println(head);
    int n = Math.min(res.rows.rows, maxRows);
    for (int r = 0; r < n; r++) {
      StringBuilder line = new StringBuilder();
      for (int c = 0; c < res.rows.schema.size(); c++) {
        if (c > 0) line.append('\t');
        line.append(res.rows.cellAt(c, r));
      }
      System.out.println(line);
    }
    if (res.rows.rows > n) System.out.println("... " + (res.rows.rows - n) + " more row(s)");
  }

  private static void printStats(ScanResult res, Coordinator.Stats stats, double secs,
                                 Planner.Plan plan) {
    Scan.ScanStats s = res.stats;
    System.out.println();
    System.out.printf("  elapsed            %.3f s (%s)%n", secs,
        plan.mode == Planner.Mode.OFFLOAD ? "offloaded" : "block mode");
    System.out.printf("  units              %d scanned, %d pruned by zone maps%n",
        s.unitsTotal, s.unitsPruned);
    System.out.printf("  rows               %d scanned, %d qualified%n",
        s.rowsScanned, s.rowsQualified);
    System.out.printf("  bytes eligible     %d%n", s.bytesEligible);
    System.out.printf("  bytes read         %d%n", s.bytesRead);
    System.out.printf("  bytes returned     %d%n", s.bytesReturned);
    System.out.printf("  offload efficiency %.1f%%%n", 100.0 * s.offloadEfficiency());
    System.out.printf("  cache              %d hits, %d misses%n", s.cacheHits, s.cacheMisses);
    System.out.printf("  cell requests      %d (%d failed, %d partition failovers)%n",
        stats.cellRequests, stats.cellFailures, stats.partitionsFailedOver);
    for (String f : stats.failures) System.out.println("    failure: " + f);
  }

  private Main() {}
}
