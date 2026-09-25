# Offload

Three mechanisms reduce what has to cross the interconnect, and one decision
about whether to use them at all.

## 1. Zone-map pruning: don't read the unit

Every compression unit stores per-column minimum and maximum values in its
directory. Before any payload is read, the predicate is tested against those
bounds (`CanSkipUnit`, `src/scan/expr.cc`). If no value in `[min, max]` can
satisfy the predicate, the unit is skipped and none of its payload is fetched.

The rule this code follows: **the pruner may be conservative but never
optimistic.** Saying "cannot skip" when in fact nothing matches costs a read.
Saying "skip" when something did match silently returns a wrong answer. So
pruning never happens under `NOT`, and never when the literal type does not
match the zone-map type.

`PruningNeverDropsQualifyingRows` in `test/storage_test.cc` checks this against
brute force across eight predicate shapes.

## 2. IO elimination: don't read the column

Inside a unit, each column is a separately addressed, separately checksummed
chunk. A scan reads exactly the projected columns plus the columns the predicate
touches. Projecting two of six columns transfers roughly a third of the payload.

Measured, 2,000,000 rows, one cell:

| query | device bytes read |
|---|---|
| all six columns | 21,840,724 |
| two of six columns | 16,559,223 |
| two columns, predicate on a clustered column | 2,429,805 |

## 3. Aggregation pushdown: don't return the rows

`COUNT`, `SUM`, `MIN`, `MAX` and `AVG` are evaluated at the cell, which returns
partial state instead of rows. The partials merge associatively and
commutatively, so cells may reply in any order and a re-driven partition cannot
double count.

`SUM(amount)` over two million rows returns 32 bytes.

## 4. The decision: should this be offloaded at all?

This is the part that is easy to get wrong, and the reason
`ScanStats::OffloadEfficiency()` is deliberately **not** clamped at zero.

`bytes_eligible` counts compressed blocks, which is what a block-mode read would
have shipped. `bytes_returned` counts decoded rows, which is what smart scan
actually ships. Hybrid columnar compression makes the blocks smaller than the
rows inside them, so a non-selective query projecting every column ships *more*
by offloading:

```
query                             secs    eligible    dev read    returned   offload
full scan, all columns           0.265    21840724    21840724   117753526   -439.1%
projection, 2 of 6 columns       0.051    21840724    16559223    32000000    -46.5%
filter on clustered column       0.011    21840724     2429805     4000000     81.7%
selective filter, no pruning     0.026    21840724    16559223       32576     99.9%
aggregate pushdown               0.032    21840724    16057018          96    100.0%
aggregate + pruned filter        0.007    21840724     2223456          32    100.0%
projection, warm cache           0.054    21840724       57018    32000000    -46.5%
```

Those negative numbers are the interesting rows. Clamping them at zero would
hide the cases where offloading is the wrong call, and a planner cannot learn
from a metric that refuses to go negative.

`Planner.plan()` makes the same comparison ahead of time on estimates:

- a predicate outside the closed operator set → block mode, for correctness;
- aggregates → always offload, since the result is a few bytes regardless;
- otherwise, estimate `qualifying rows × projected width` and compare it against
  the compressed segment size. If offloading would ship more, ship blocks.

`strata-sql --explain "SELECT * FROM orders"` shows it declining:

```
plan  block mode at the database tier: decoded rows would exceed the
      compressed blocks; shipping blocks is cheaper
      (estimated 25600000 bytes returned versus 4374805 eligible)
```

## Smart file creation

When a client needs capacity rather than data, `Cell::CreateFile` formats the
extents at the cell. Only the request crosses the network; the formatted blocks
never do. The cell reports how many bytes were avoided.

## Smart backup

Each extent carries a version, bumped on write, and each segment a monotonic
watermark. `PlanBackup(segment, since_version)` returns only the extents whose
version exceeds the watermark. A backup taken immediately after a full backup
ships nothing.

## Cache admission

A large non-selective scan streams once and would evict the working set of every
other query. The planner marks such scans `CachePolicy.NONE` and the cell does
not admit their chunks. `KEEP` entries are reclaimed only after every ordinary
entry, so pinning a small hot segment actually pins it.
