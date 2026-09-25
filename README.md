# Strata

A smart storage cell for analytic scans: a C++ storage server that evaluates
predicates, projections and aggregates next to the data, with a Java database
tier that decides what is worth pushing down and reads the raw format itself
when it is not.

Zero third-party dependencies. `g++`, `make` and a JDK are the whole toolchain.

```
make check && ./scripts/demo.sh
```

## What it does

```
$ strata-sql "SELECT COUNT(*), SUM(amount), AVG(amount) FROM orders WHERE region = 'eu-frankfurt-1'"

plan      offload to cells: aggregates collapse to a few bytes at the cell
COUNT(*)                 50000
SUM(amount)              2.49746e+08
AVG(amount)              4994.91

  units              54 scanned, 42 pruned by zone maps
  rows               84182 scanned, 50000 qualified
  bytes eligible     4374805
  bytes read         691650
  bytes returned     288
  offload efficiency 100.0%
```

400,000 rows across three cells. 42 of 54 compression units were never read,
because their zone maps proved no row in them could match. Of the 4.3 MB a
block-mode read would have shipped, 288 bytes crossed the network.

Then, with a cell deliberately refusing every request:

```
$ stratactl failpoint --cell cell-1 --name reject_all --prob 1.0
$ strata-sql "SELECT COUNT(*), SUM(amount), AVG(amount) FROM orders WHERE region = 'eu-frankfurt-1'"

COUNT(*)                 50000
SUM(amount)              2.49746e+08
AVG(amount)              4994.91
  cell requests      4 (1 failed, 2 partition failovers)
    failure: cell-1: unavailable: cell cell-1 is refusing work (failpoint)
```

Same answer. Two partitions were re-driven at their mirrors.

## Where the interesting engineering is

**Offload is not always right, and the code says so.** `bytes_eligible` counts
compressed blocks; `bytes_returned` counts decoded rows. Hybrid columnar
compression makes the blocks smaller than the rows inside them, so a
non-selective scan projecting every column ships *more* by offloading:

| query | eligible | device read | returned | offload |
|---|---|---|---|---|
| full scan, all columns | 21,840,724 | 21,840,724 | 117,753,526 | **−439.1%** |
| projection, 2 of 6 columns | 21,840,724 | 16,559,223 | 32,000,000 | **−46.5%** |
| filter on clustered column | 21,840,724 | 2,429,805 | 4,000,000 | 81.7% |
| selective filter, no pruning | 21,840,724 | 16,559,223 | 32,576 | 99.9% |
| aggregate pushdown | 21,840,724 | 16,057,018 | 96 | 100.0% |
| aggregate + pruned filter | 21,840,724 | 2,223,456 | 32 | 100.0% |
| projection, warm cache | 21,840,724 | 57,018 | 32,000,000 | −46.5% |

The efficiency metric is deliberately **not** clamped at zero, and the planner
makes the same comparison ahead of time on estimates. A planner cannot learn
from a metric that refuses to go negative.

The last row is worth noting too: the cache cut device reads from 16.5 MB to
57 KB and the elapsed time did not move. At this scale the scan is decode-bound,
not IO-bound. Reporting that is more useful than quoting a cache hit rate.

**Two implementations of one format, on purpose.** The cells write the format in
C++; the Java tier reads it independently for block mode. A format bug shared by
both would be invisible, so `--verify` runs a query each way and compares:

```
$ strata-sql --verify "SELECT COUNT(*), MIN(amount), MAX(amount) FROM orders WHERE region LIKE 'us-%'"
offload    0.013 s, 288 bytes returned
block mode 0.088 s, 4376539 bytes returned
verify     the two paths agree
```

**Failures are caused deliberately.** Fault tolerance that is never exercised is
a claim, not a property. Five failpoints compile into the cell and are armed at
runtime, and the cluster suite asserts the answer is identical with and without
each one — driving the same request dispatcher the daemon uses.

## The job this was built against

Oracle Exadata Storage Server, Principal Software Developer (C/C++, Java,
distributed systems). Each responsibility, where it lives, and what demonstrates
it:

| Responsibility | Where | Evidence |
|---|---|---|
| Design and implement the storage IO data path | `src/io/`, `src/format/` | Positional reads with byte accounting; extents published by fsync-then-rename; per-chunk CRC32C so a single-column read is verifiable alone. `CorruptedChunkIsDetectedNotReturned`, `CorruptedIndexIsDetectedAtOpen` |
| Offload features: Smart Scan | `src/scan/`, `src/cell/cell.cc` | Zone-map pruning, column-granular IO elimination, vectorized predicates, aggregate pushdown. 42 of 54 units skipped on a clustered predicate; `PruningNeverDropsQualifyingRows` checks the pruner against brute force |
| Offload features: Smart File Creation | `Cell::CreateFile` | Capacity formatted at the cell; bytes avoided reported. `SmartFileCreationFormatsLocally` also asserts the extents are readable, not merely present |
| Offload features: Smart Backup | `Cell::PlanBackup` | Per-extent versions and a segment watermark; an incremental straight after a full backup ships nothing. `IncrementalBackupShipsOnlyWhatChanged` |
| Smart Flash Cache | `src/cache/` | DRAM over a real file-backed slab tier, checksummed slabs, scan-aware admission so a streaming scan cannot evict the working set, `KEEP` priority. `KeptEntriesOutliveOrdinaryOnesUnderPressure` |
| Hybrid Columnar Compression | `src/compress/` | Frame-of-reference, delta, RLE, dictionary and bit packing chosen by measured cost. 4.76× on the benchmark dataset; bit packing round-trips at every width 0–64 |
| Fault tolerance under unanticipated failures | `src/cluster/`, `src/common/status.cc` | Per-extent idempotence, mirror failover, retryability as a property of the error code, fail-fast on errors that would fail identically everywhere. 16 cluster tests, all under ASan/UBSan |
| Distributed algorithms across a storage cluster | `src/cluster/` | Coprime-stride replica placement, observed-health membership, parallel fan-out, associative partial merge, merge-side `LIMIT` |
| C/C++ and Java on Linux | `src/` (~6,300 lines C++ plus ~1,300 of tests and benchmarks), `java/` (~2,800 lines Java) | Cells in C++17, database tier in Java 21, one shared format specification |
| Debugging complex systems problems | `docs/fault-tolerance.md` | A real use-after-free in server shutdown, found under AddressSanitizer, with the diagnosis and fix written up |

## Try it

```
make all java
./scripts/demo.sh          # three cells, load, query, kill a cell, query again
make bench                 # storage-level numbers
```

Manually:

```
# a cell
./build/cellsrv --data-dir /tmp/c0 --id cell-0 --port 7010

CELLS=cell-0=127.0.0.1:7010,cell-1=127.0.0.1:7011,cell-2=127.0.0.1:7012

./build/stratactl --cells $CELLS create --segment orders
./build/stratactl --cells $CELLS load --segment orders --rows 1000000 \
    --partitions 6 --replication 2 --map /tmp/cluster.map

java -cp build/java com.strata.client.Main --cells $CELLS --map /tmp/cluster.map \
    "SELECT region, COUNT(*) FROM orders WHERE amount > 9000"
```

`stratactl` also offers `ping`, `status`, `scan`, `createfile`, `backup`,
`failpoint`, `metrics` and `loglevel`. `strata-sql` takes `--explain`,
`--verify` and `--mode offload|block`.

## Documentation

- [architecture.md](docs/architecture.md) — the two tiers and why the split falls there
- [offload.md](docs/offload.md) — the four mechanisms and the decision to use them
- [fault-tolerance.md](docs/fault-tolerance.md) — the invariant, and how it is tested
- [format.md](docs/format.md) — the on-disk specification both tiers implement
- [testing.md](docs/testing.md) — what the 44 tests actually check, and what they do not
- [roadmap.md](docs/roadmap.md) — what is missing, honestly

## What this is not

Not a database. No nulls, no joins, no GROUP BY, no transactions, no
authentication, no re-replication after a permanent cell loss. Benchmarks were
taken on a single-core container and show the shape of the savings, not
throughput on real hardware. [roadmap.md](docs/roadmap.md) is the full list.

## Licence

MIT. See [LICENSE](LICENSE).
