## CQL conformance redesigns

The redesigns that close conformance gaps as a class rather than one test at a time. Which tests
each one closes, and the gaps that need no redesign, are in
[`cql-conformance-status.md`](cql-conformance-status.md). All of them work on one node and one
shard.

| Redesign | Closes |
|----------|--------|
| [Plan tree](#plan-tree) | `IN` + `ORDER BY` results, `GROUP BY`, `PER PARTITION LIMIT`, planner shapes Cassandra rejects, prepared-statement reparse, planner backstop asserts |
| [Message spec](#message-spec) | Hand-written protocol encoders, v5 metadata id and flags |
| [Structured errors](#structured-errors) | Error-wording mismatches |
| [Frozen values in keys](#frozen-values-in-keys) | Server crashes on frozen collection, tuple or UDT key columns; element validation; `FULL()` index targets |
| [Timestamps and tombstones](#timestamps-and-tombstones) | `USING TIMESTAMP`, dropped-column shadowing, range tombstones |

Order: the plan tree is the largest and can start now. Timestamps and tombstones build on it. The
other three are independent and can land in any order.

---

### Plan tree

**Problem.** The AST is the runtime representation. `execute_inside_transaction` in `engine.cpp`
dispatches on statement kind through `if constexpr` arms; type dispatch goes through
`type_matches_tag<...>` chains in `engine.cpp` and `planner.cpp`; and `PreparedEntry` stores the
query string, so every `EXECUTE` re-parses.

**Design.** A typed physical plan tree, as in Postgres, DuckDB and Umbra:

```
PlanNode = tagged variant over kinds:
    Access:    SeqScan | IndexScan | PartitionScan | PointLookup | StaticRowRead
    Transform: Filter | Project | ProjectExpr
    Aggregate: AggregateAll | GroupBy | CountStar
    Order:     Sort | PerPartitionLimit | Limit
    Set:       Union | IntersectByPk
    Mutation:  InsertRow | UpdateRow | DeleteRow | DeleteRange
             | DeletePartition | BatchApply
    DDL:       CreateTable | DropTable | AlterTable | CreateType | ...

  each node carries:
    - kind tag
    - fixed-size child pointer array
    - kind-specific payload (POD)
```

Expressions get a tree of the same shape (`ExprNode`: column ref, bind ref, constant, binary op,
function call, TTL, writetime, cast). The planner builds the tree; the walker dispatches on the
kind tag exhaustively, so a missing arm is a build error (`-Werror=switch-enum`).

`PreparedEntry` stores the plan tree. `EXECUTE` fills bind slots and enters the walker with no
reparse and no re-plan; an ad-hoc `QUERY` plans once and enters the same walker.

A tree rather than bytecode: the store is bound by pager I/O, not dispatch, so bytecode's
constant-factor gain does not matter, and a tree keeps the walker readable, makes `EXPLAIN` a
tree print and optimisation a tree rewrite. It also admits an LLVM lowering later if dispatch
ever becomes the bottleneck.

**Removes.** The `type_matches_tag<...>` chains in `engine.cpp` and `planner.cpp`;
`evaluator.cpp`'s `apply_operator` (whose fallback still returns `false`), `evaluate_contains`
and `evaluate_where`; the AST-visitor bind-numbering pass; the reparse on `EXECUTE`; and the
"planner should have rejected" `assert_not_implemented` backstops in `engine.cpp` and
`evaluator.cpp`, because the shapes that reach them become unrepresentable.

**Invariants.** Every valid statement compiles to a plan tree the walker covers. Bind-marker
numbering is assigned once, by the planner.

**Verification.** Every test that passes today produces byte-equal frames through the walker.
Property test: `plan(parse(s))` is idempotent.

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

Rows already carry an INSERT row marker, so row liveness matches Cassandra. `USING TIMESTAMP` is
rejected, and `CellMetadata`'s writetime is never consulted against a drop or a range delete.
Everything here works on one node; multiple replicas make it mandatory (last write wins).

**1. Dropped columns.** Add `Optional<S64> drop_timestamp` to `schema::Column`, set by
`ALTER TABLE DROP` at its timestamp, and apply it on projection and mutation:

```
visible(cell, column) =
    column has no drop_timestamp
    OR cell.writetime > column.drop_timestamp
```

Populate `system_schema.dropped_columns` from the same field. Closes
`testDrop{,Static,Multiple}WithTimestamp`.

**2. Range tombstones.** A ranged `DELETE ... USING TIMESTAMP T WHERE i >= ? AND i <= ?` shadows
exactly the cells in range with `writetime <= T`, for cells written before and after it, with
or without a flush in between (`testReverseQueryWithRangeTombstoneOnMultipleBlocks`). This needs
stored range-tombstone records (start, end, timestamp) reconciled at read time. Substantially
larger than (1); not yet designed.

**Invariants.** A cell is visible iff it is newer than its column's drop timestamp (if any) and
no covering range tombstone has `writetime >= cell.writetime`. A row is visible iff it has a
marker or a visible regular cell.

**Verification.** For any interleaving of `INSERT ts=T_i` and `DROP ts=T_d`, `SELECT` returns
exactly the cells with `T_i > T_d`, across a flush. `INSERT` of the key only, then dropping every
other column, still returns the row; `UPDATE` of one column, then dropping it, returns none.
Point writes around a ranged delete give the same result in any order and across a flush.

---

## Other open items

- **Remaining `assert_not_implemented` sites.** A new one is a bug: reject with
  `InvalidRequest` instead.

  | Where | What | Closed by |
  |-------|------|-----------|
  | `engine.cpp` (5), `evaluator.cpp` (1), `engine.cpp` `project_row_via_ops` | "planner should have rejected" backstops | Plan tree |
  | `column_types.cpp` | `to_str` for collection values | Frozen values in keys |
  | `schema.cpp` `index_key_spec` (2) | Index on a full map or an arbitrary column type | Index-on-collection support (status doc, secondary indexes) |
  | `generated/token_wire.cpp` | Token encoding for a non-token-eligible key type | Unreachable: `duration`, the only such type, is rejected in `PRIMARY KEY` |

- **Null-default `ColumnValue`.** The `Null{}` guard is one `column_value_or_null(cv, present)`
  helper. Defaulting `ColumnValue{}` to `Null` needs a change to `TaggedUnion`'s default index or
  a wrapper struct, and touches hundreds of call sites.
- **Projection allocation.** No benchmark confirms that projecting unfiltered columns allocates
  no `ColumnValue`.
