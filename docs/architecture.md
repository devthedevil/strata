# Architecture

Strata splits a query between two tiers that have different information and
different costs.

```
   ┌──────────────────────────────────────────────────────────┐
   │  database tier  (Java, java/com/strata/client)           │
   │                                                          │
   │  SQL parse ─► plan ─► offload?  ─yes─► coordinator       │
   │                          │                 │             │
   │                          no                │ fan out     │
   │                          ▼                 │ merge       │
   │                    block mode  ◄───────────┘ fail over   │
   │                    (BlockReader)                         │
   └────────────────────────┬─────────────────────────────────┘
                            │ framed TCP, src/net/protocol.h
        ┌───────────────────┼───────────────────┐
        ▼                   ▼                   ▼
   ┌─────────┐         ┌─────────┐         ┌─────────┐
   │ cell-0  │         │ cell-1  │         │ cell-2  │   C++, src/
   │         │         │         │         │         │
   │ scan    │         │ scan    │         │ scan    │  predicate + projection
   │ cache   │         │ cache   │         │ cache   │  DRAM over flash slabs
   │ extents │         │ extents │         │ extents │  hybrid columnar units
   └─────────┘         └─────────┘         └─────────┘
```

## Why the work is split this way

A storage cell knows things the database tier does not: which compression units
exist, what their zone maps say, what is in its cache, and how the bytes are
encoded. It can therefore decide not to read most of a segment. What it cannot
do is plan a query, because it sees only its own extents.

The database tier knows the query and the cluster, and nothing about the
physical layout. So it decides *what* to ask for, and the cells decide *how much
they have to touch* to answer.

## The read path, end to end

1. **Parse** (`java/.../Sql.java`). A narrow SELECT grammar, deliberately no
   wider than what a cell can evaluate.
2. **Plan** (`java/.../Planner.java`). Two questions in order: can the cells
   evaluate this predicate at all, and would offloading actually ship fewer
   bytes than sending the compressed blocks? See [offload.md](offload.md).
3. **Fan out** (`java/.../Coordinator.java`, `src/cluster/coordinator.cc`).
   Partitions are grouped by the cell currently assigned to them, so each cell
   receives one request covering all of its work.
4. **At the cell** (`src/cell/cell.cc`, `src/scan/scan.cc`), per compression
   unit:
   - read the 32-byte header and the directory (one read),
   - test the predicate against the zone maps; skip the unit entirely if no row
     can match,
   - read only the column chunks the query needs, through the cache,
   - verify each chunk's CRC, decode it,
   - evaluate the predicate a column at a time,
   - either copy the qualifying rows of the projected columns, or fold them into
     aggregate partials.
5. **Merge** at the coordinator. Aggregate partials merge associatively; row
   blocks concatenate; `LIMIT` is re-applied, because each cell only applied it
   to its own extents.

## Layers

| Directory | Responsibility |
|---|---|
| `src/common` | status codes and retryability, little-endian buffers, CRC32C, logging |
| `src/compress` | column encodings and the cost-based choice between them |
| `src/format` | schema, compression unit layout, zone maps |
| `src/io` | positional file IO, crash-safe publish, extent reader and writer |
| `src/cache` | two-tier DRAM and flash-slab cache with scan-aware admission |
| `src/scan` | predicate trees, zone-map pruning, vectorized evaluation, aggregates |
| `src/cell` | segment catalog, ingest, smart file creation, backup planning, failpoints |
| `src/net` | framing, protocol codec, TCP server and client, request dispatch |
| `src/cluster` | replica placement, membership health, coordinator with failover |
| `src/cmd` | `cellsrv` daemon and `stratactl` operator CLI |
| `java/com/strata/client` | SQL, planner, coordinator, and an independent reader for block mode |

## Two implementations of one format, on purpose

The cells write the format in C++; the database tier reads it in Java
(`BlockReader.java`). That redundancy is the point. A format bug that both sides
share is invisible, so `strata-sql --verify` runs a query offloaded and in block
mode and compares the answers. The two paths share no decoding code, only the
specification in [format.md](format.md).

## What this is not

Strata is a focused model of one part of a storage server, not a database. There
is no SQL engine beyond single-table scans, no transactions, no joins, no
recovery from a lost cell beyond reading its mirror. See
[roadmap.md](roadmap.md) for the full list of what is missing and why.
