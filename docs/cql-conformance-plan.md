## CQL conformance redesigns

The redesigns that close conformance gaps as a class rather than one test at a time. Which tests
each one closes, and the gaps that need no redesign, are in
[`cql-conformance-status.md`](cql-conformance-status.md). All of them work on one node and one
shard. Prefer the simplest change that closes a gap; add a redesign here only when the current
design has a concrete problem scaling or being maintained.

Query execution needs none: statements are split by kind and SELECT runs as a source → filter →
output pipeline, which the planner gaps (`GROUP BY`, `PER PARTITION LIMIT`, rejecting shapes
Cassandra rejects) extend directly.

| Redesign | Closes |
|----------|--------|
| [Message spec](#message-spec) | Hand-written protocol encoders, v5 metadata id and flags |
| [Structured errors](#structured-errors) | Error-wording mismatches |
| [Frozen values in keys](#frozen-values-in-keys) | Server crashes on frozen collection, tuple or UDT key columns; element validation; `FULL()` index targets |
| [Timestamps and tombstones](#timestamps-and-tombstones) (done) | `USING TIMESTAMP`, dropped-column shadowing, range tombstones |

They are independent and can land in any order.

---

### Message spec

Values already go through the codec generated from `cql/codegen/types.json`
(`cql/native/generated/`). Message shapes (opcodes and field layout of STARTUP, QUERY, RESULT,
ERROR, ...) are still hand-written byte appends in `cql/native`. Generate them from a spec the
same way:

```
MessageSpec:
    opcode
    direction      = request | response
    min_version    = v4 | v5
    fields         = ordered list of Field

Field:
    name
    shape          = [byte] | [short] | [int] | [string] | [long string]
                   | [bytes] | [inet] | [value] | [option]<T>
                   | [list]<T> | [map]<K, V>
    presence       = required | optional(predicate)
```

Two walkers, `encode(spec, MessageValue) → Bytes` and `decode(spec, Bytes) → MessageValue`,
replace the imperative encoders and decoders in `native.cpp`/`native.cppm`.

**Invariants.** The frame header's length is written last, from the encoded body's byte count,
so a truncated frame is impossible by construction. No file outside the message module builds
response bytes. An incomplete spec is a build error.

**Verification.** Golden vectors per message, captured from real Cassandra frames and compared
byte for byte. Fuzz `decode(encode(v)) == v`. CI regenerates and checks the tree is clean.

---

### Structured errors

**Problem.** About 22 `create_*_error` factories in `engine.cpp` build messages by inline
concatenation, and `PlanError` stands in for several distinct upstream error shapes.

**Design.**
1. **`CqlError`, a tagged variant with typed payloads** (`UnknownFunction`,
   `CounterOnNonCounter`, `AllowFilteringRequired`, `OrderByNonClustering`,
   `UdtInPkAlterAddField`, `IncompatibleLiteral`,
   `ParseFailure{ParseErrorKind, line, column, near_token}`, ...) with one
   `format_wire_message(err, arena) → String8` per kind. Parser errors carry a
   `ParseErrorKind` instead of a lexy rule name.
2. **Message strings extracted from Cassandra's source.** `tools/extract_cassandra_errors.py`
   scans the Java source for each kind's exact wire string and commits them to
   `cql/engine/error_messages.cppm`.

`CqlError::Kind` replaces `PlanError` and the inline factories.

**Invariants.** No file outside `errors.cpp` builds an error message. Every kind has one template
and one golden-string test against upstream. Where plexdb's message is deliberately more
informative, the fixture records the divergence instead of widening the test's regex.

**Verification.** The wording-mismatch tests (`testAdderNonCounter`,
`testAlterTypeUsedInPartitionKey`, `testAlias`, `testAllowFilteringOnPartitionKeyWithCounters`,
`testBatchWithInRestriction`, `testMultiOrderingValidation`, ...) pass on string equality.

---

### Frozen values in keys

**Problem.** Frozen collections, tuples and UDTs are stored like their non-frozen counterparts,
which is fine for regular columns. In a key, or in an equality comparison, a frozen value needs a
canonical, byte-comparable encoding, and none exists: `key::eval_to_cv` →
`io::resolve_literal_scalar` crashes the server for any such key column (31 conformance tests),
and element types inside frozen tuples are not checked on INSERT
(`testInsertingCollectionsWithInvalidElements`).

**Design.**
1. **Canonical encoding.** Deterministic (sorted keys for map and set; check `DynamicMap`/
   `DynamicSet` iteration order) and self-delimiting, reusing `io.codec`'s per-element encoding.
2. **Key encoding.** Extend `clustering_compare::ClusteringKeyComparator` (or a sibling) to
   compare frozen components on their canonical bytes, as Cassandra's `CollectionType.compare`
   does. Bump `schema::SCHEMA_FORMAT_VERSION`.
3. **Equality.** Equality of frozen `ColumnValue`s is a byte comparison of the canonical form.
   `to_str` for collection `ColumnValue`s (an `assert_not_implemented` in `column_types.cpp`)
   uses the same walk.
4. **Element validation.** `resolve_evaluated` already recurses into collection elements; check
   each tuple element against the declared type.

**Invariants.** A frozen type is key-encodable whenever its element types are, recursively
(`frozen<map<int, frozen<list<int>>>>` works). No `assert_not_implemented` on the key path.

**Verification.** Property tests over frozen shapes: `encode ∘ decode` is identity; encoding is
independent of construction order; the comparator's order matches Cassandra's `ORDER BY`. Then
remove section (2) of `tools/cql/conformance_tests/skiplist.txt`.

---

### Timestamps and tombstones

Done. Every cell, row marker, row deletion, range deletion and partition deletion carries a write
timestamp, and `cells::merge` reconciles them last-write-wins, as Cassandra does: the higher
timestamp wins; at a tie a deletion beats a live cell, then the later deletion time, then the
greater serialized value, then the later expiry. A deletion hides what it covers at an equal or
lower timestamp. Counter cells are the exception: an update holds the sum it read and replaces
the stored cell.

- **Merge on write.** Each write reads the partition's stored state, merges, and stores the
  result, so reads see only live data and never reconcile. Live rows stay in the partition and
  clustering B-trees. Tombstones that still shadow something, and rows with nothing live, go to
  the table's deletions B-tree (partition key → one record of partition deletion, range
  tombstones, static and row tombstones), which only writes read.
- **Timestamps.** `USING TIMESTAMP`, else the batch's, else the protocol default timestamp, else
  `next_timestamp(database.timestamp_clock)`, taken inside the write transaction so it follows commit order.
- **Dropped columns** keep their slot and `dropped_at`. A drop removes the column's cells at or
  below that timestamp (`purge_dropped_cells`), and every later write shadows them again; a re-add
  of the same name and type reuses the slot.
- **Expiry and GC.** An expired cell becomes a tombstone at its own timestamp. Tombstones older
  than `gc_grace_seconds` are dropped the next time their partition is written.

Remaining:

- Collections are one cell: an element written at an older timestamp does not merge with newer
  elements, and a collection overwrite is not a collection tombstone plus elements.
- Tombstones are purged only by a later write to their partition. Range tombstones are
  not coalesced, and a partition's dead rows share one record that is rewritten whole.

---

## Other open items

- **Remaining `assert_not_implemented` sites.** A new one is a bug: reject with
  `InvalidRequest` instead.

  | Where | What | Closed by |
  |-------|------|-----------|
  | `engine.cpp` (5), `evaluator.cpp` (1), `engine.cpp` `project_row_via_ops` | "planner should have rejected" backstops | Rejecting those shapes in the planner |
  | `column_types.cpp` | `to_str` for collection values | Frozen values in keys |
  | `schema.cpp` `index_key_spec` (2) | Index on a full map or an arbitrary column type | Index-on-collection support (status doc, secondary indexes) |
  | `generated/token_wire.cpp` | Token encoding for a non-token-eligible key type | Unreachable: `duration`, the only such type, is rejected in `PRIMARY KEY` |

- **Null-default `ColumnValue`.** The `Null{}` guard is one `column_value_or_null(cv, present)`
  helper. Defaulting `ColumnValue{}` to `Null` needs a change to `TaggedUnion`'s default index or
  a wrapper struct, and touches hundreds of call sites.
- **Projection allocation.** No benchmark confirms that projecting unfiltered columns allocates
  no `ColumnValue`.
