## CQL conformance plan — architectural redesign

Companion to [`cql-conformance-status.md`](cql-conformance-status.md); that
document enumerates the concrete failures and hacks (§H1–§H14). This one
names the architectural redesigns that delete the hacks as a *class*.

The structural problem behind most of what remains: **the AST is the runtime
representation.** `execute_inside_transaction` in `engine.cpp` is one function
dispatching on statement kind via `if constexpr (SameAs<T, X>)`, type dispatch
goes through `type_matches_tag<...>` chains in `engine.cpp` and `planner.cpp`,
and prepared statements are not a runtime artefact — `PreparedEntry` stores the
raw query string and every `EXECUTE` re-parses it. This is R1.

About 16 `assert_not_implemented` sites remain for type-completeness gaps — each
a runtime crash on a collection/tuple/UDT shape or an unencodable
native-protocol arm (§H8, §H10). A new one is a bug. They are attributed to
whichever of R1/R5/R8/secondary-index work owns each shape (see
"Type-completeness sites" under R3).

| # | Redesign | Status | Retires |
|---|----------|--------|---------|
| R1 | AST → typed physical plan tree; walker replaces the dispatch executor | Not started | §H2, §H4, §H14, `type_matches_tag` chains, prepared-statement reparse, dispatch-invariant asserts |
| R3 | Collapse `ast::Type`/`type::Type` duplication (narrowed — see below) | Not started; deprioritized | Nothing on its own until a concrete pain point justifies it |
| R5 | Native protocol message framing as a declarative spec, generated code committed | Not started (the value layer already uses the generated codec) | §H1 (rest), §H10 (message layer) |
| R7 | Structured errors + Cassandra-source-extracted message strings | Not started (~21 inline `create_*_error` factories remain) | §H1, remaining §H4 |
| R8 | Frozen collections: real key-encodability instead of a crash | Not started | §H6, part of §H4, part of §H14 |
| R9 | Cell-writetime and dropped-column tracking, range tombstones | Not started (row markers exist) | §H9 |

LWT and conditional BATCH on one node are not a redesign: they are a CAS under the shard writer
(T1 in the status doc). Paxos across replicas is distributed work. Gaps that need a new
subsystem rather than a redesign (UDF/UDA, roles and permissions, vector ANN, materialized
views) are tiered in [`cql-conformance-status.md`](cql-conformance-status.md).

Open from the shared value codec:
- No benchmark confirms that projecting unfiltered columns allocates no
  `ColumnValue`.
- §H12's `Null{}` guard is one `column_value_or_null(cv, present)` helper, not
  the type-level fix (`ColumnValue{}` defaulting to `Null`). That needs either a
  change to `TaggedUnion`'s default index or a wrapper struct around
  `ColumnValue`; both touch hundreds of call sites.

---

### R1 — Typed physical plan tree; delete the AST-walking executor

**Status: not started.** `engine.cpp` is ~5,000 lines. `execute_inside_transaction` is one function with a `type_matches_tag<...>`-chain dispatch per statement kind. `PreparedEntry` stores `query_string`, not a plan; every `EXECUTE` re-parses.

**Redesign.** Move to a typed physical plan tree — the Postgres/DuckDB/Umbra
shape:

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

Expressions get their own tree with the same shape (`ExprNode` — column ref,
bind ref, constant, binary op, function call, TTL, writetime, cast). The
planner produces the tree; the walker dispatches on the kind tag,
exhaustively (compile-time-enforced — a missing arm is a build error).

`PreparedEntry` stores the plan tree, not the query string. `EXECUTE` fills
bind slots and enters the walker — no reparse, no re-plan. Ad-hoc `QUERY`
plans once per call and enters the same walker.

**Why plan tree over bytecode.** Postgres, DuckDB, Umbra all interpret typed
plan trees; SQLite's VDBE bytecode is the outlier and pays for it in debug
UX. A typed tree keeps the walker readable, `EXPLAIN` becomes a tree print,
and peephole optimisation is a tree → tree rewrite. The store is pager-I/O
bound, not dispatch bound, so bytecode's small constant-factor win doesn't
matter here.

**JIT (future, non-blocking).** The plan tree admits a straightforward LLVM
lowering later if dispatch ever becomes the bottleneck. Nothing here assumes
it.

**Deletes.** Every `type_matches_tag<...>` chain in `engine.cpp` (~96 sites)
and `planner.cpp` (~47 sites); `evaluator.cpp`'s `apply_operator` (§H2),
`evaluate_contains`, `evaluate_where`; the AST-visitor bind-numbering pass
(§H2 `evaluator.cpp:1094`); the re-parse at `engine.cpp:4647/4661`,
`native.cpp:1162`.

**Adds.** ~700 LOC: `PlanNode`/`ExprNode` definitions, walker, planner emit
helpers.

**Invariants.** Every valid CQL statement compiles to a plan tree whose
walker covers every `Kind` — `assert_not_implemented` in the walker is
banned; a missing case is a compile error (`-Werror=switch-enum`). Bind-marker
numbering is a plan-time property assigned once by the planner.

**Verification.** For every passing test today, the walker run produces
byte-equal frames vs. the current executor. Property test: `plan(parse(s))`
is idempotent.

---

### R3 — Collapse the `ast::Type`/`type::Type` duplication (narrowed)

**Status: not started; narrowed scope.** `type::Type`
(`types.cppm:243`) and `ast::Type` (`types.cppm:388`) remain parallel trees
differing only in UDT reference (handle vs. textual name). This redesign
used to also own "drive `assert_not_implemented` to 0" as a second,
unrelated goal — split out below, because auditing where those 26 (now 16)
sites actually lived showed most of them aren't type-completeness debt this
redesign should pay down at all; they're finishing work already committed
to under R1/R5/R8, or new feature scope masquerading as a checklist item.

**On the type-tree collapse itself: reconsidering, not recommending.**
`ast::Type` touches exactly 6 files with one conversion boundary
(`schema::resolve_type_ast`, 4 call sites, all at DDL time — the engine
never sees `ast::Type` after that). That's a narrow, already-contained
duplication, not one spread through the codebase. Templating a recursive
tagged-union tree over two different UDT representations to save that
mirroring is plausibly *more* module/instantiation complexity than the ~6
files it removes, and AGENTS.md's own bias ("three similar lines is better
than a premature abstraction") argues against it absent a concrete bug the
duplication actually caused. Recommendation: leave it, and only revisit if
a real pain point (not just the duplication's existence) shows up.

**Type-completeness sites — re-attributed, not owned by R3.** The 16
remaining `assert_not_implemented` sites (down from 34, then 26 — this
session's native-protocol work in R5 retired the 10 in `native.cpp`/
`native.cppm` that were varint/decimal/duration/hex-decode wire arms; see
R5 below) split into four groups, each belonging to work already described
elsewhere in this document:

| Group | Sites | Owner | Why it's not a standalone R3 fix |
|---|---|---|---|
| Native-protocol type codes & nested collections | `native.cppm:181` (hex type code), `native.cpp:403` (vector type code), `native.cpp:156` (vector bind params), `native.cppm:199`/`:266` (nested-collection encode) | R5 | Same message-framing/value-layer gap R5 already tracks; hand-implementing these now duplicates what R5's generator will produce. |
| Planner-dispatch invariants | `evaluator.cpp:808` (IN reaching `apply_operator`), `engine.cpp:652/736/812/877` (collection prepend/subscript on the wrong column shape), `engine.cpp:741` (`CollectionPatch` on non-collection), `engine.cpp:2198` (`CountStar` reaching row projection) | R1 | Every one of these comments literally says "planner should have rejected"/"should be dispatched earlier" — they're defensive backstops for a dispatch guarantee, not missing implementations. R1's typed plan tree makes the invariant structural (the shape that would trigger these becomes unrepresentable in the plan), which is a more direct fix than adding a runtime branch R1 will delete anyway. |
| Frozen-collection completeness | `column_types/column_types.cpp:442` (`to_str` for collection `ColumnValue`s) | R8 | Needs the same canonical-serialization work R8 already scopes for frozen collections; one implementation, not two. |
| New feature, not a gap | `schema.cppm:231` (full map index lookup), `schema.cppm:235` (index key spec for arbitrary column type) | *(untracked — real secondary-index-on-collections work)* | This is Cassandra's index-on-collection support, a feature-sized addition, not a type-completeness bug. Scoping it inside "drive asserts to 0" hid that. |
| Unreachable via legitimate DDL | `generated/token_wire.cpp:176` (fallback for a non-token-eligible partition-key type) | *(closed for practical purposes)* | Only `duration` can still reach this. It is now rejected in `PRIMARY KEY` at `CREATE TABLE` time (`schema.cpp`, matching Cassandra's own restriction), so the assert is unreachable through any valid schema; kept as a defensive invariant, not a pending implementation. |

**Invariant to keep going forward.** No *new* `assert_not_implemented` for
type completeness — CI should grep-gate against new sites appearing outside
sites already tracked above, but that's an invariant belonging to whichever
redesign adds the type, not a deliverable of R3 itself.

---

### R5 — Native protocol message framing as a declarative spec

Values already go through the codec generated from `cql/codegen/types.json`
(`cql/native/generated/`). Message shapes (STARTUP, QUERY, RESULT, ERROR —
opcodes and field layout) are still hand-coded byte appends in `cql/native`.
Remaining `assert_not_implemented` there: hex and vector type codes, vector
bind-parameter decoding, nested-collection value encoding.

Extend the spec/generate pattern to message framing:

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

Two walkers — `encode(spec, MessageValue) → Bytes` and `decode(spec, Bytes)
→ MessageValue` — parameterised by the spec, generated the same way the
value codec is today.

**Deletes (once done).** ~1,400 LOC of imperative encoders/decoders in
`native.cpp`/`native.cppm`.

**Invariants.** The response frame's header length equals the encoded body's
byte length by construction (header written last, from the actual byte
count) — this makes a truncated-frame bug (the class §H7 used to be, now
fixed) structurally impossible going forward. No file outside the message
module constructs response bytes. `assert_not_implemented` in the protocol
layer becomes impossible: an incomplete spec is a build-time error.

**Verification.** Golden vectors per message spec, captured from a real
Cassandra frame, diffed byte-for-byte. Fuzzing: `decode(encode(v)) == v`.
Regeneration is idempotent; CI runs it and checks the tree is clean.

---

### R7 — Structured errors + Cassandra-source-extracted message strings

**Status: not started.** ~22 `create_*_error`-style factories remain in
`engine.cpp`, building message strings by inline concatenation. `PlanError`
is still used 72 times across `planner.cpp`/`planner.cppm`, repurposed for
several distinct upstream error shapes.

**Redesign.** Two coordinated pieces:

1. **Structured `CqlError` with typed payloads** — a tagged variant
   (`UnknownFunction`, `CounterOnNonCounter`, `AllowFilteringRequired`,
   `OrderByNonClustering`, `UdtInPkAlterAddField`, `IncompatibleLiteral`,
   `ParseFailure{ParseErrorKind, line, column, near_token}`, …) with one
   `format_wire_message(err, arena) → String8` per kind. Grammar-typed parser
   errors carry a `ParseErrorKind` tag instead of leaking the lexy rule name
   — parser rule-name leakage (§H1) no longer occurs at all (the one
   remaining case turned out to be a real parser bug, not a message-fidelity
   issue — see §H5), but a structured `ParseFailure` payload keeps it that
   way going forward instead of relying on every grammar production to
   avoid the pattern by convention.
2. **Cassandra-extracted message strings** — `tools/extract_cassandra_errors.py`
   scans Cassandra's Java source for the exact wire-format string per error
   kind, committed to `cql/engine/error_messages.cppm`.

**Deletes.** ~22 `create_*_error` factories; the `PlanError` enum (subsumed
by `CqlError::Kind`); inline `AutoString8 + ...` message construction.

**Invariants.** No file outside `errors.cpp` constructs an error wire
message. Every `CqlError::Kind` has exactly one template row and one
golden-string test vs. upstream. Where plexdb's message is more informative
than Cassandra's, the fixture documents the divergence explicitly rather
than widening the regex silently.

**Verification.** For every Cassandra error string in the test suite,
`format_wire_message(err)` produces the exact same bytes — the remaining
§H1 regex-mismatch failures (`testAdderNonCounter`, `testAlterTypeUsedInPartitionKey`,
`testAlias`, `testAllowFilteringOnPartitionKeyWithCounters`, `testBatchWithInRestriction`)
become string-equality passes.

---

### R8 — Frozen collections: real key-encodability instead of a crash

**Status: retargeted.** This redesign started as "schema mutation as a
`SchemaMutation` diff, precheck-then-commit," motivated by two bugs: §H6
(silent SIGSEGV on `frozen<map>` as a PK/CK column) and §H13 (`delete_table`'s
rollback path writing into unallocated blob storage when `create_table`
failed before the blob was resized).

**§H13 is already fixed**, without the redesign: `create_table` now commits
the table's blob row (`blob::resize` + `tupdate`) *before* the column-creation
loop runs, so every `delete_table` rollback call inside that loop operates on
an already-materialised row. The unallocated-offset SIGSEGV is no longer
reachable — simple call-ordering fixed what looked like a structural problem,
and the full `SchemaMutation`/precheck-commit split isn't needed for it.

**§H6 remains open, and is one instance of a broader "frozen collections
aren't really implemented" gap** rather than an isolated crash. All three
symptoms below share one root cause: frozen collections are currently
treated as *identical* to their non-frozen counterparts (AGENTS.md
documents this as intentional for storage), but a frozen collection is
supposed to have a different, well-defined identity — a canonical
byte-comparable serialization — that non-frozen collections don't need
because they can never appear in a key or be compared for equality in a
residual filter.

| Symptom | Test | What's actually missing |
|---|---|---|
| Crash | `testDeletionWithContainsAndContainsKey`, `testUpdateWithContainsAndContainsKey`, `testContainsFilteringForClusteringKeys`, `testContainsOnPartitionKey{,Part}`, `testOrderByForInClauseWithCollectionElementSelection` (§H6) | `key.cppm`'s clustering-key path has no encoding for a map-typed (or set/list-typed) key component at all — derefs something absent. |
| Wrong rows | `testFilteringWithoutIndicesWithFrozenCollections` (§H14) | The WHERE evaluator has no equality comparison for two frozen-collection `ColumnValue`s (only CONTAINS is implemented, and even that is a stub — §H2). |
| Silently accepted | `testInsertingCollectionsWithInvalidElements` (§H4) | Element-type validation against a `frozen<tuple<...>>`'s declared element types isn't enforced on INSERT. |

**Redesign.** Give frozen collections a real identity instead of reusing the
non-frozen path unchanged:
1. **Canonical serialization.** A frozen collection's encoded form must be
   deterministic (sorted keys for map/set — plexdb's `DynamicMap`/`DynamicSet`
   iteration order needs to be checked for this) and self-delimiting, reusing
   `io.codec`'s existing per-element encoding rather than inventing a new
   format.
2. **Key-encodability.** Extend `clustering_compare::ClusteringKeyComparator`
   (or a sibling comparator) to accept a frozen collection column: compare
   the canonical serialization byte-for-byte (matches Cassandra's
   `CollectionType.compare` for frozen collections, which does exactly
   this). This is what `key.cppm` is missing and what crashes today.
3. **Equality.** Once (1) exists, `ColumnValue` equality for frozen
   collections is just a byte-compare of the canonical form — wire up the
   WHERE evaluator's equality operator for `type::List`/`Set`/`Map` /
   `Tuple` when frozen, fixing `testFilteringWithoutIndicesWithFrozenCollections`.
4. **Element-type validation.** INSERT/UPDATE value-coercion (`io.evaluator`'s
   `resolve_evaluated`) already recurses into collection elements per
   §R2/§8's "one traversal, three intents" — extend the tuple-element
   arm to check each literal element against the frozen tuple's declared
   type instead of accepting any shape, fixing `testInsertingCollectionsWithInvalidElements`.

**Invariants.** A frozen collection's `key_encodable` predicate returns true
for every collection/tuple shape whose element types are themselves
key-encodable (recursive — a `frozen<map<int, frozen<list<int>>>>` must
work). No `assert_not_implemented` on the clustering-key path for a frozen
collection type — matches R3's zero-completeness-asserts goal for this
specific area.

**Verification.** Property test: for every frozen collection shape,
`encode ∘ decode` is identity, encoding is deterministic (same logical value
→ same bytes regardless of construction order), and the comparator produces
the same order as constructing two rows and observing Cassandra's own
`ORDER BY`/CONTAINS results (already exercised by the skiplisted tests once
they're re-enabled).

---

### R9 — Cell-writetime, dropped-column and range-tombstone tracking

**Status: not started.** Rows carry an INSERT row marker, so row liveness
matches Cassandra. What is missing is timestamps: `CellMetadata`'s writetime
is carried around but never consulted against a drop or a range delete.

**1. Dropped-then-re-added column with USING TIMESTAMP returns stale rows.**
`testDrop{,Static,Multiple}WithTimestamp` fail because a subsequent INSERT
with `USING TIMESTAMP T2` returns rows that Cassandra shadows against the
drop tombstone at `T1`. `schema::Column` has no `drop_timestamp` field yet.

Add `Optional<S64> drop_timestamp` to `schema::Column`, populated by `ALTER
TABLE DROP COLUMN` at ts=T_d:

```
visible(cell, column) =
    column has no drop_timestamp
    OR cell.writetime > column.drop_timestamp
```

Called by the projection path and the mutation-apply path. Populate
`system_schema.dropped_columns` (currently a `@todo` at `system_schema.cpp:493`,
part of §H11) from the same field.

**2. Range-tombstone timestamp reconciliation across flush boundaries.**
`testReverseQueryWithRangeTombstoneOnMultipleBlocks`: a ranged `DELETE ...
USING TIMESTAMP T1 WHERE i >= ? AND i <= ?` must shadow exactly the cells
with `writetime <= T1` inside that range — checked against cells written
both before and after the delete, at higher or lower timestamps than T1 —
and give the same answer whether or not a flush happened in between. This
needs actual range-tombstone storage (a start/end/timestamp record per
range delete, not just per-cell tombstones) with timestamp-aware
reconciliation at read time. Substantially larger than (1); no
concrete design proposed here yet.

**Invariants.** A cell is visible iff `writetime > col.drop_timestamp` (or
no drop timestamp exists) AND is not shadowed by a covering range tombstone
with `writetime >= cell.writetime`. A row is visible iff it has a marker or
at least one visible regular-column cell.

**Verification.** For any interleaving of `(INSERT ts=T_i)` and `(DROP
COLUMN ts=T_d)`, `SELECT` returns exactly the cells with `T_i > T_d`. For
row liveness: `INSERT (pk only)` then `DROP` on every other column still
returns the row; `UPDATE (one column)` then `DROP` on that column returns
no row — both across a flush. For range tombstones: interleave point writes
at various timestamps around a ranged delete's bounds and timestamp, before
and after a flush, and check the result set is timestamp-order-independent.

---

## Ordering and dependency graph

```
R1 (Plan tree) ─► R9 (Writetime/tombstones)
R3 (Type-tree collapse, deprioritized) ── independent
R5 (Message spec) ── independent
R7 (Errors)       ── independent of R1
R8 (Frozen collections) ── independent, can land any time
```

R1 is the biggest remaining win and can start now. R5 and R7 can land in
parallel with it.
