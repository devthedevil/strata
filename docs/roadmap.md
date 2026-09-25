# Limitations and roadmap

An honest list of what Strata does not do. Everything here is a deliberate
omission, not an oversight, but each one would matter in a real deployment.

## Data model

- **No nulls.** Every column is non-nullable. Nulls touch every layer — an
  encoding change, a null mask in the unit directory, three-valued predicate
  logic, and zone maps that record whether a unit contains any null at all. It
  is the single largest missing piece.
- **Three types only:** `int64`, `double`, `string`. No decimals, dates,
  booleans or nested types.
- **No schema evolution.** Adding a column requires rewriting the segment.
- **Single-writer ingest.** One writer per segment. Concurrent `Load` calls to
  the same segment would race on the manifest; there is no lock manager.

## Query

- **Single table.** No joins, so no Bloom-filter join pushdown, which is one of
  the larger real offload wins.
- **No GROUP BY.** Aggregates are whole-relation only.
- **`LIKE` supports a trailing wildcard only,** because that is the part that
  maps onto a zone map. Anything else is rejected at parse time rather than
  silently mis-evaluated.
- **No ORDER BY**, and row order across cells is therefore undefined.
- **Selectivity estimates are constants**, not histograms. The planner needs the
  order of magnitude to choose between offload and block mode; a wrong guess
  costs performance, not correctness. Real statistics would be the next
  improvement.

## Storage and caching

- **The flash cache index is not persisted.** It is rebuilt empty on restart, so
  a cell starts cold. The tier holds no authoritative data, so this is safe, but
  it does mean a restart costs a warm-up.
- **Chunks larger than one slab bypass the flash tier** rather than being split
  across slabs, which would double the index for the rare large chunk.
- **No compaction or reclustering.** Zone maps prune well only when the data is
  clustered on the predicate column, which here depends on the load order.
- **No `O_DIRECT` or asynchronous IO.** Reads are `pread` against the page
  cache. `io_uring` would matter on real storage; on the container this was
  developed in it would measure nothing.

## Cluster

- **The cluster map is static.** Loading writes it; nothing rebalances,
  re-replicates after a permanent loss, or adds a cell to an existing segment.
  Losing both replicas of a partition loses that partition.
- **No membership protocol.** Health is what this coordinator has observed.
  There is no gossip, no shared view, no fencing, and two coordinators can hold
  different opinions.
- **No authentication, authorisation or encryption.** Anyone who can reach the
  port can read and write everything. This is the single largest gap before any
  real use.
- **Thread per connection**, capped at 256 and then shed. Fine at this scale,
  wrong at a few thousand.

## Backup

- Backup *planning* is implemented and change tracking is real, but there is no
  backup *destination*: `PlanBackup` says what to ship and `ReadExtentRaw` hands
  it over. Nothing writes an archive or restores from one.

## Operations

- Metrics are exposed as Prometheus text over the custom protocol, not over
  HTTP, so scraping needs `stratactl metrics`.
- No structured logging, tracing, or per-query history.
- `scan_slow` and `scan_crash` failpoints are driven by hand rather than in the
  automated suite.

## Roughly in priority order

1. Authentication and transport encryption.
2. Nulls, end to end.
3. Re-replication after a permanent cell loss.
4. Column statistics to replace the constant selectivity estimates.
5. GROUP BY with partial aggregation at the cell.
6. Bloom-filter join pushdown.
7. Persisting the flash cache index across restarts.
8. Protocol and format fuzzing.
