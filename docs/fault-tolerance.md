# Fault tolerance

The invariant this design exists to preserve:

> **The answer does not depend on which cells were healthy.**

A failure may cost latency. It must never cost rows, and it must never silently
produce a partial result that looks complete.

## Why per-extent granularity

A scan is decomposed into partitions, and partitions are disjoint in rows. Each
partition is scanned at one replica at a time, and an extent either contributes
its rows in full or not at all — `ScanExecutor::ScanExtent` appends to the
accumulator only on success.

That is what makes re-driving safe. When a cell fails, the coordinator advances
the affected partitions to their mirror and asks again. The partition contributes
exactly once regardless of how many replicas were tried, so there is no risk of a
double count. Aggregate partials merge associatively and commutatively for the
same reason.

## Classifying failures

`IsRetryable` in `src/common/status.cc` is a property of the error code, not a
guess at the call site:

| code | retryable | why |
|---|---|---|
| `io_error`, `unavailable`, `timeout` | yes | transient; another attempt may work |
| `corruption` | **not** by that flag | retrying the *same* replica loops forever |
| `invalid_argument`, `not_supported` | no | will fail identically everywhere |
| `not_found` | no | but the coordinator treats it as a routing fault worth a mirror |

Corruption is handled explicitly by the coordinator rather than folded into
`IsRetryable`, because the correct response is "try a *different* replica" — a
different set of bytes on a different device — not "try again".

The converse matters just as much. A query naming a column that does not exist
will fail identically at every replica, so failing it over would multiply one
error by the replication factor and turn a fast error into a slow one.
`NonRetryableErrorsFailFastInsteadOfFailingOver` asserts that such a query
consumes at most one attempt.

## Placement

`PlaceReplicas` puts replica *k* of partition *p* on cell
`(p + k × stride) mod n`, with a stride coprime to the cell count. That spreads
one cell's mirrors across all the others, so when it dies the recovery load is
shared rather than doubling a single neighbour's work. Collisions on an even
cell count are nudged onto a free cell, because two copies on one machine make
the replication factor a lie.

## Membership

Health is observed by the coordinator, not reported by the cell — a cell that
has just failed a request is rarely a reliable witness about itself. One failure
marks a cell *suspect*; three consecutive failures mark it *down*. A single
timeout during a pause should not take a healthy cell out of rotation, and a
cell already known to be down is skipped rather than rediscovered through
another timeout.

## Crash safety on the write path

- Extents and manifests are built whole in memory, written to a temporary file,
  `fsync`ed, renamed into place, and the directory `fsync`ed. The rename is the
  commit point. A crash leaves either the old file or the new one, never a
  half-written file whose footer happened to land.
- Every column chunk, every unit directory, every extent index and every segment
  manifest carries a CRC32C. A torn or bit-rotted read is reported as corruption
  rather than handed to the scan engine as plausible-looking data.
- Structural fields are validated before anything allocates from them, because
  those bytes came off a disk or a socket and neither is trusted.
- A segment whose manifest will not parse is logged and skipped; the cell still
  serves its other segments.

## Failpoints

Fault tolerance that is never exercised is a claim, not a property. The cell
compiles in failpoints that the operator CLI arms at runtime, so the chaos tests
drive the same binary that ships:

| failpoint | effect |
|---|---|
| `scan_io_error` | the device fails mid-scan |
| `scan_corruption` | a block reads back with a bad checksum |
| `scan_slow` | the cell answers, far too late |
| `scan_crash` | the request handler kills the process |
| `reject_all` | the cell is up but refusing work |

```
stratactl --cells "$CELLS" failpoint --cell cell-1 --name reject_all --prob 1.0
```

`test/cluster_test.cc` runs real cells behind real sockets and asserts the
answer is byte-identical with and without each fault, that losing every replica
of a partition is reported rather than hidden, and that a misrouted extent is
surfaced rather than quietly returning zero rows.

## A bug this found

`Server::Stop` originally joined the accept thread but left the per-connection
threads detached. Shutting down a cell with a client attached was a
use-after-free: the worker read `stop_` out of a destroyed `Server`. It survived
ordinary testing and showed up immediately under AddressSanitizer. Stop now
shuts down each live socket to break the workers out of their blocking reads,
then waits for the connection set to drain.

The suites are run under `-fsanitize=address,undefined` in CI for that reason.
