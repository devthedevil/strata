# Testing

```
make check     # builds everything, runs all three suites and the Java tier
make test      # the C++ suites only
./scripts/demo.sh    # a live three-cell cluster, end to end
```

44 tests across three suites. All of them run under
`-fsanitize=address,undefined` in CI.

## codec (16 tests)

Encodings and checksums. The interesting cases are the ones that are easy to get
subtly wrong:

- bit packing round-trips at **every** width from 0 to 64, at a row count that
  is deliberately not a multiple of 8;
- delta encoding survives a sequence spanning `INT64_MIN` to `INT64_MAX`, where
  the deltas overflow and the decoder has to undo wrapping arithmetic exactly;
- CRC32C is checked against published Castagnoli vectors rather than against
  itself;
- truncated payloads, a dictionary code pointing past the end of its dictionary,
  and a dictionary claiming more entries than it contains are all reported as
  corruption rather than read out of bounds.

## storage (12 tests)

The single-cell read path against real files.

- **IO elimination** is asserted numerically: projecting one of five columns
  must read less than half the bytes.
- **Pruning correctness** is checked against brute force. Eight predicate shapes
  are evaluated both through the zone-map pruner and by scanning every row in
  the test itself, and the row counts must agree. A pruner is allowed to be
  conservative and never optimistic, and this is the test that holds it to that.
- **Corruption** is injected by flipping a byte inside a payload chunk and
  inside the extent index, and must surface as `corruption` — and, for the
  chunk case, as *not retryable*, because retrying the same replica would loop.
- **Cache** behaviour: a repeat scan hits, a scan marked non-cacheable does not
  displace what is already there, and a `KEEP` entry survives pressure that
  evicts thirty-two ordinary ones.

## cluster (16 tests)

Real cells, behind the real protocol, over real loopback sockets, driven by the
real coordinator. Nothing here is a stand-in that could drift from the shipping
code — `MakeCellHandler` is the same dispatcher `cellsrv` uses.

The central pattern: run a query cleanly, record the answer, arm a failpoint,
run it again, and assert the answers are identical.

- identical results under `reject_all`, `scan_io_error` and `scan_corruption`;
- projections compared as a sorted multiset, since row order across cells is not
  defined;
- a non-retryable error consumes at most one attempt instead of one per replica;
- losing every replica of a partition is reported as `unavailable`, never as a
  quietly short answer;
- a misrouted extent id is surfaced rather than returning zero rows;
- `LIMIT` returns exactly the requested count — each cell applies the limit to
  its own extents, so without a merge-side truncation this returns *limit ×
  cells*;
- mirrors never land on the same cell as their primary;
- smart file creation produces extents that are readable, not merely present;
- an incremental backup taken straight after a full backup ships nothing.

## Cross-implementation checking

The cells write the format in C++; the database tier reads it in Java. A format
bug shared by both would be invisible, so:

```
strata-sql --verify "SELECT COUNT(*), MIN(amount), MAX(amount) FROM orders WHERE region LIKE 'us-%'"
```

runs the query offloaded and again in block mode and compares. The two paths
share no decoding code — only `docs/format.md`.

## Benchmarks

```
make bench            # 2,000,000 rows by default
./build/scan_bench 5000000
```

Reports compression ratio, and per query: elapsed time, block-mode-eligible
bytes, device bytes actually read, bytes returned, offload efficiency, units
pruned and cache hits.

## Known gaps

- No fuzzing of the wire protocol or the on-disk format. The decoders are
  bounds-checked and the structural fields validated, but that is an argument,
  not evidence.
- No test for concurrent ingest during a scan, because ingest is single-writer
  by construction (see [roadmap.md](roadmap.md)).
- `scan_slow` and `scan_crash` are exercised by hand through `stratactl`, not in
  the automated suite; the first is slow by definition and the second kills the
  process, which the in-process harness cannot survive.
- Benchmarks were taken on a single-core container. They show the shape of the
  savings, not throughput on real hardware.
