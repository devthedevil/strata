# On-disk format

All integers are little-endian. Two independent implementations exist: the
writer and reader in `src/` (C++) and the reader in
`java/com/strata/client/BlockReader.java`. This document is the specification
they both follow.

## Extent

The unit of allocation, replication and recovery.

```
[ compression unit 0 ][ unit 1 ] ... [ unit n-1 ][ index ][ footer 32 bytes ]
```

The footer sits a fixed distance from the end, so opening an extent costs one
small read whatever its size.

### Footer (32 bytes)

| offset | size | field |
|---|---|---|
| 0 | 4 | magic `0x53585431` ("SXT1") |
| 4 | 2 | version (1) |
| 6 | 2 | flags |
| 8 | 4 | index length |
| 12 | 8 | index offset |
| 20 | 8 | total rows |
| 28 | 4 | CRC32C of the index |
| 32 | — | zero padding to 32 bytes |

### Index

Schema, then a `u32` unit count, then per unit: `u64` offset, `u32` length,
`u32` rows, `u32` header-plus-directory bytes. Every entry is validated at open
time — a later read derives its offset from this table, so a bad entry must be
caught here rather than becoming an out-of-range read during a scan.

## Compression unit

A row group stored column-major.

```
[ header 32 bytes ][ directory ][ payload ]
```

### Header (32 bytes)

| offset | size | field |
|---|---|---|
| 0 | 4 | magic `0x53435531` ("SCU1") |
| 4 | 2 | version (1) |
| 6 | 2 | flags |
| 8 | 4 | row count |
| 12 | 4 | column count |
| 16 | 4 | directory bytes |
| 20 | 4 | payload bytes |
| 24 | 4 | CRC32C of the directory |
| 28 | 4 | reserved |

### Directory

One entry per column: `u8` encoding, `u32` payload-relative offset, `u32`
length, `u32` CRC32C of the chunk, then the zone map (`u8` type, then two
`i64`s, two `f64`s, or two length-prefixed strings).

The per-chunk CRC is what allows a single-column read to be verified without
touching the other columns — which is the whole point of storing them apart.

## Column encodings

The encoder tries every candidate for the type and keeps the smallest. Units are
small (8192 rows by default), so trying them all costs far less than shipping the
wrong choice to every scan for the life of the segment.

| id | name | layout |
|---|---|---|
| 1 | `i64.raw` | 8 bytes per value |
| 2 | `i64.for` | `i64` min, `u8` width, bit-packed `(v − min)` |
| 3 | `i64.rle` | `u32` run count, then `(i64 value, u32 length)` |
| 4 | `i64.delta` | `i64` first, `u8` width, bit-packed zig-zag deltas |
| 10 | `str.raw` | length-prefixed bytes |
| 11 | `str.dict` | `u32` count, entries, `u8` width, bit-packed codes |
| 20 | `f64.raw` | 8 bytes per value |
| 21 | `f64.rle` | `u32` run count, then `(f64 value, u32 length)` |

Bit packing is LSB-first at a fixed width. Width 0 is legal and means every
value is zero after the frame-of-reference subtraction — the common case for a
constant column, which then costs no payload bytes at all.

Delta encoding uses wrapping arithmetic, so a sequence spanning the full signed
range round-trips exactly; `DeltaHandlesOverflowingRange` covers it.

Zone maps exclude NaN: a predicate can never be satisfied by NaN under IEEE
comparison, and folding it into the bounds would widen them to infinity and
defeat pruning.

## Segment manifest

`segments/<name>/manifest`, written whole and published by rename.

Magic `0x534d414e` ("SMAN"), `u16` version, segment name, schema, `u64` next
extent id, `u64` segment version, `u32` extent count, then per extent `u64` id,
rows, bytes, version. A CRC32C of everything preceding it is appended.

The per-extent version is the change-tracking mechanism that drives incremental
backup.

## Cluster map

Written by the coordinator, read by both tiers. Magic `0x53434d31` ("SCM1"),
`u16` version, segment name, schema, `u32` partition count, then per partition
`u32` id, `u32` replica count, and per replica the cell id and its extent ids.
CRC32C appended.

## Wire protocol

`[u32 length][u8 type][payload]`, with the length bounded at 64 MiB so a
confused or hostile peer cannot make a cell allocate arbitrarily. Every reply
begins with `[u8 status code][string message]`, so a client can classify a
failure without knowing which request produced it.

## Compatibility

Encoding ids and magic numbers are a format contract and are never reused. A
version field that does not match is reported as `not_supported`, not
`corruption`, so a rolling upgrade produces a clear message rather than a false
data-integrity alarm.

## What the format does not have

No nulls, no nested types, no schema evolution, no bloom filters, no secondary
indexes. See [roadmap.md](roadmap.md).
