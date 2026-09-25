package com.strata.client;

import com.strata.client.Scan.ScanRequest;
import com.strata.client.Scan.ScanResult;

import java.io.IOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;

/**
 * Fans a scan out across the cells holding a segment, merges the partials, and
 * re-drives any partition whose cell failed at that partition's mirror.
 *
 * <p>The invariant this class exists to preserve: the answer does not depend on
 * which cells were healthy. Partitions are disjoint, so a partition contributes
 * its rows exactly once no matter how many replicas had to be tried.
 */
public final class Coordinator implements AutoCloseable {

  public static final class Cell {
    public final String id;
    public final String endpoint;

    public Cell(String id, String endpoint) { this.id = id; this.endpoint = endpoint; }
  }

  public static final class Stats {
    public long cellRequests;
    public long cellFailures;
    public long partitionsFailedOver;
    public long attempts;
    public final List<String> failures = new ArrayList<>();
  }

  /** Health as observed here. A cell that just failed is a poor witness about itself. */
  private static final class Health {
    int consecutiveFailures;

    boolean usable() { return consecutiveFailures < 3; }
  }

  private final List<Cell> cells;
  private final Map<String, Health> health = new HashMap<>();
  private final int timeoutMs;
  private final int maxAttempts;
  private final ExecutorService pool;

  public Coordinator(List<Cell> cells, int timeoutMs, int maxAttempts) {
    this.cells = cells;
    this.timeoutMs = timeoutMs;
    this.maxAttempts = Math.max(1, maxAttempts);
    for (Cell c : cells) health.put(c.id, new Health());
    this.pool = Executors.newFixedThreadPool(Math.max(2, Math.min(16, cells.size() * 2)));
  }

  public List<Cell> cells() { return cells; }

  public Cell find(String id) {
    for (Cell c : cells) {
      if (c.id.equals(id)) return c;
    }
    return null;
  }

  private synchronized void recordSuccess(String id) {
    health.computeIfAbsent(id, k -> new Health()).consecutiveFailures = 0;
  }

  private synchronized void recordFailure(String id) {
    health.computeIfAbsent(id, k -> new Health()).consecutiveFailures++;
  }

  private synchronized boolean usable(String id) {
    Health h = health.get(id);
    return h == null || h.usable();
  }

  public String describeHealth() {
    StringBuilder sb = new StringBuilder();
    for (Cell c : cells) {
      Health h = health.get(c.id);
      int f = h == null ? 0 : h.consecutiveFailures;
      if (sb.length() > 0) sb.append(", ");
      sb.append(c.id).append('=').append(f == 0 ? "up" : (f < 3 ? "suspect" : "down"));
    }
    return sb.toString();
  }

  /** One request to one cell, with health accounting. */
  public Wire.Reader call(String cellId, int type, byte[] payload) throws IOException {
    Cell c = find(cellId);
    if (c == null) throw new IOException("unknown cell " + cellId);
    try (CellClient client = CellClient.connect(c.endpoint, timeoutMs)) {
      Wire.Reader r = client.call(type, payload);
      recordSuccess(cellId);
      return r;
    } catch (IOException | RuntimeException e) {
      recordFailure(cellId);
      throw e;
    }
  }

  private static final class Task {
    String cellId;
    final List<Long> extents = new ArrayList<>();
    final List<Integer> partitions = new ArrayList<>();
  }

  private static final class Outcome {
    String cellId;
    List<Integer> partitions;
    ScanResult result;
    Status status = Status.ok();
  }

  /** Runs one distributed scan, failing partitions over as needed. */
  public ScanResult scan(ClusterMap map, ScanRequest template, Stats stats) throws IOException {
    int n = map.partitions.size();
    int[] choice = new int[n];
    boolean[] done = new boolean[n];
    int remaining = n;
    ScanResult acc = new ScanResult();

    for (int attempt = 0; attempt < maxAttempts && remaining > 0; attempt++) {
      stats.attempts++;

      // Group outstanding partitions by their currently chosen cell, so each
      // cell receives one request covering all of its work.
      Map<String, Task> tasks = new LinkedHashMap<>();
      for (int i = 0; i < n; i++) {
        if (done[i]) continue;
        ClusterMap.Partition p = map.partitions.get(i);
        if (choice[i] >= p.replicas.size()) {
          throw new IOException("partition " + p.id + " has no reachable replica left");
        }
        // Skip a cell already known to be down rather than spending a timeout
        // rediscovering that it is down.
        if (!usable(p.replicas.get(choice[i]).cellId) && choice[i] + 1 < p.replicas.size()) {
          choice[i]++;
          stats.partitionsFailedOver++;
        }
        ClusterMap.Replica use = p.replicas.get(choice[i]);
        Task t = tasks.computeIfAbsent(use.cellId, k -> new Task());
        t.cellId = use.cellId;
        t.extents.addAll(use.extents);
        t.partitions.add(i);
      }
      if (tasks.isEmpty()) break;

      List<Callable<Outcome>> jobs = new ArrayList<>();
      for (Task t : tasks.values()) {
        jobs.add(() -> runOne(t, template));
      }

      List<Outcome> outcomes = new ArrayList<>();
      try {
        for (Future<Outcome> f : pool.invokeAll(jobs, timeoutMs * 2L, TimeUnit.MILLISECONDS)) {
          try {
            outcomes.add(f.get());
          } catch (Exception e) {
            Outcome o = new Outcome();
            o.status = Status.of(Status.Code.TIMEOUT, String.valueOf(e.getMessage()));
            o.partitions = new ArrayList<>();
            outcomes.add(o);
          }
        }
      } catch (InterruptedException e) {
        Thread.currentThread().interrupt();
        throw new IOException("scan interrupted", e);
      }

      for (Outcome o : outcomes) {
        stats.cellRequests++;
        if (o.status.isOk() && o.result != null) {
          acc.mergeFrom(o.result);
          for (int pi : o.partitions) {
            if (!done[pi]) { done[pi] = true; remaining--; }
          }
          continue;
        }

        stats.cellFailures++;
        stats.failures.add(o.cellId + ": " + o.status);

        // An error that will fail identically at every replica must not be
        // retried once per replica; that just multiplies the same error.
        boolean worthRetrying = o.status.isRetryable()
            || o.status.code() == Status.Code.CORRUPTION
            || o.status.code() == Status.Code.NOT_FOUND;
        if (!worthRetrying) {
          throw new Status.StrataException(
              Status.of(o.status.code(), "cell " + o.cellId + ": " + o.status.message()));
        }
        for (int pi : o.partitions) {
          if (!done[pi]) {
            choice[pi]++;
            stats.partitionsFailedOver++;
          }
        }
      }
    }

    if (remaining > 0) {
      throw new Status.StrataException(Status.of(Status.Code.UNAVAILABLE,
          remaining + " partition(s) could not be scanned at any replica"));
    }
    if (template.limit > 0 && acc.rows.rows > template.limit) {
      acc.rows.truncate((int) template.limit);
    }
    return acc;
  }

  private Outcome runOne(Task t, ScanRequest template) {
    Outcome o = new Outcome();
    o.cellId = t.cellId;
    o.partitions = t.partitions;

    ScanRequest sub = new ScanRequest();
    sub.table = template.table;
    sub.requestId = template.requestId;
    sub.projection = template.projection;
    sub.aggregates = template.aggregates;
    sub.limit = template.limit;
    sub.cache = template.cache;
    sub.filter = template.filter;
    sub.extents = t.extents;

    try {
      Wire.Reader r = call(t.cellId, CellClient.SCAN, sub.encode());
      Status s = Status.decode(r);
      if (!s.isOk()) { o.status = s; return o; }
      o.result = ScanResult.decode(r);
    } catch (IOException e) {
      o.status = Status.of(Status.Code.UNAVAILABLE, String.valueOf(e.getMessage()));
    } catch (Status.StrataException e) {
      o.status = e.status;
    } catch (RuntimeException e) {
      o.status = Status.of(Status.Code.CORRUPTION, String.valueOf(e.getMessage()));
    }
    return o;
  }

  /**
   * Block-mode fallback: fetch the raw extents and do the work here.
   *
   * <p>This is what runs when the planner decides offload is not worth it, or a
   * cell reports that it cannot offload the query. It is genuinely the slow
   * path — every byte crosses the interconnect — which is exactly why the
   * planner tries to avoid it.
   */
  public ScanResult scanBlockMode(ClusterMap map, ScanRequest template, Stats stats)
      throws IOException {
    ScanResult acc = new ScanResult();
    List<Integer> needed = new ArrayList<>(template.projection);
    if (template.filter != null) template.filter.collectColumns(needed);
    for (Scan.Aggregate a : template.aggregates) {
      if (a.column >= 0) needed.add(a.column);
    }
    List<Integer> distinct = new ArrayList<>();
    for (int c : needed) {
      if (!distinct.contains(c)) distinct.add(c);
    }

    for (ClusterMap.Partition p : map.partitions) {
      ClusterMap.Replica rep = p.replicas.get(0);
      for (long extentId : rep.extents) {
        Wire.Buf req = new Wire.Buf();
        req.str(map.segment);
        req.u64(extentId);
        stats.cellRequests++;
        Wire.Reader r = call(rep.cellId, CellClient.FETCH_EXTENT, req.toBytes());
        Status s = Status.decode(r);
        if (!s.isOk()) throw new Status.StrataException(s);
        int len = r.u32AsInt();
        byte[] raw = r.bytes(len);
        acc.stats.bytesEligible += len;
        acc.stats.bytesRead += len;
        // Every byte of the extent crossed the network to get here.
        acc.stats.bytesReturned += len;
        BlockMode.apply(new BlockReader(raw), template, distinct, acc);
        if (template.limit > 0 && acc.rows.rows >= template.limit) break;
      }
      if (template.limit > 0 && acc.rows.rows >= template.limit) break;
    }
    if (template.limit > 0 && acc.rows.rows > template.limit) {
      acc.rows.truncate((int) template.limit);
    }
    return acc;
  }

  @Override
  public void close() {
    pool.shutdownNow();
  }
}
