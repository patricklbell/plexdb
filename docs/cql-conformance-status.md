## CQL conformance status

Snapshot of **2026-12-06**: plexdb `e324525` (master) against the **current upstream heads** of
both suites:

| Suite | Upstream ref | Collected | Pass | Fail + error | Skip | xfail / xpass | Crashes |
|-------|--------------|----------:|-----:|-------------:|-----:|--------------:|--------:|
| Conformance (`tools/cql/conformance_tests`, ScyllaDB `test/cqlpy/cassandra_tests`) | scylladb `02c631f` | 1,634 | **354** | 618 + 35 | 406 | 195 / 26 | 33 |
| Driver (`tools/cql/driver_tests`, python-driver `tests/integration/standard`) | apache/cassandra-python-driver `02c5f8b` | 397 | **155** | 130 + 13 | 99 | — | 1 |

The previous baseline (2026-07-13, scylladb `2bd2a93`) was 212 / 313 conformance tests, and 290 /
760 on the 2026-11-29 mirror. The suite has doubled: since October, ScyllaDB has ported most of
Cassandra's remaining CQL tests (materialized views, UDF/UDA, auth/roles, vector search,
constraints, `CREATE TABLE LIKE`, JSON, `cassandra_index_test`, and more). Most of the new
failures are whole missing subsystems, not regressions. Every test in the previous mustpass list
still passes or was renamed upstream, except `testMultiOrderingValidation`: upstream changed its
expected message (`9c92e30`), so it is now an error-wording item.

Reproduce: `bash tools/cql/conformance_tests/run.sh -b <server>` and
`bash tools/cql/driver_tests/run_python_driver.sh -b <server>` (both pinned to the refs above;
both mustpass files are regenerated from these runs).

### Harness changes needed to run master

- **Conformance.** Upstream `porting.py` now imports `wait_for_view_built` from
  `test/cqlpy/test_materialized_view.py`, so every module failed to import. The fix is a
  `test_materialized_view.py` shim plus util helpers (`is_cassandra_older_than`, `new_user`,
  `new_session`, `wait_for_vector_*`, `Clock`) and four fixtures (`new_to_cassandra_6`,
  `needs_vector_store`, `skip_on_scylla_vnodes`, `clock`). `new_to_cassandra_6` skips because
  `system.local` reports `5.0.8`; see "Cassandra 6 features" below.
- **Driver.** The driver moved to `apache/cassandra-python-driver` and removed its gevent and
  eventlet reactors (CASSPYTHON-13). The harness now uses the asyncore reactor through the
  `pyasyncore` package. The v5 partial-segment-header shim is still needed at trunk.
- **Remaining harness gaps** (these fail tests that say nothing about the server):
  - Module-scoped upstream fixtures depending on our function-scoped `test_keyspace` cause a
    ScopeMismatch (8 tests, `secondary_index_on_map_entries_test`).
  - The driver suite runs one server without credentials, so the 11 `test_authentication*`
    tests that expect `PasswordAuthenticator` to reject bad credentials cannot pass. Fix with a
    second server configured with credentials, not in the engine.
  - `createFunctionOverload` is missing from the porting shim (3 tests). Under UDFs anyway.
  - `nodetool.no_autocompaction_context` is missing (1 test, MV).

---

## How to read the tiers

Each gap is placed in the **first** tier that can close it, given what is already planned:

| Tier | Meaning | Planned in |
|------|---------|-----------|
| **T1 — Now** | Local change on the current single-shard architecture | — |
| **T2 — Redesign** | Needs a planned redesign (R1/R5/R7/R8/R9) or a new subsystem | [`cql-conformance-plan.md`](cql-conformance-plan.md) |
| **T3 — Multiple shards** | Behaviour only exists, or only changes, once requests route to K shards | [`multithreading-prep-plan.md`](multithreading-prep-plan.md) phases 3–6, [`partitioning-plan.md`](partitioning-plan.md) |
| **T4 — Distributed** | Needs replication, consensus or multiple nodes (Cassandra/ScyllaDB parity) | `partitioning-plan.md` "Remaining design work", [`concurrency-isolation-plan.md`](concurrency-isolation-plan.md) phases 2–4 multi-node |

Approximate test counts are conformance failures (F+E) unless marked "drv".

| Tier | Area | Conformance | Driver |
|------|------|------------:|-------:|
| T1 | Crash: non-scalar key columns (guard now; real encoding is R8) | 33 | 1 |
| T1 | `system_schema.columns` key metadata, table options, ALTER KEYSPACE persistence | — | ~19 |
| T1 | Literals and grammar: hex blobs, non-ASCII strings, NaN/Infinity, `vector<T,N>`, UDT field selection, nested frozen literals | ~50 | ~25 |
| T1 | LWT on one node (CAS under the shard writer) | 68 | 7 |
| T1 | Aggregates (`min`/`max`/`sum`/`avg`/`count(col)`), CAST, conversion and snake_case functions | ~60 | — |
| T1 | JSON (`SELECT JSON`, `INSERT JSON`, `toJson`/`fromJson`) | 24 | 1 |
| T1 | System tables: `system."IndexInfo"`, `system_views`, prepared `system_schema` reads | 29 | 1 |
| T1 | Secondary-index gaps (UDT/frozen/`FULL()` targets, clustering-column index planning) | 36 | 1 |
| T1 | Validation (`DID NOT RAISE`), error wording, null/unset literals | ~75 | ~10 |
| T1 | Protocol: paging, tracing, warnings, v5 `result_metadata_id` | ~4 | ~25 |
| T2 | R1 plan tree: IN/ORDER BY results, GROUP BY, PER PARTITION LIMIT, planner completeness | ~20 | — |
| T2 | R9 timestamps and tombstones (`USING TIMESTAMP`, dropped columns, range tombstones) | 23 | — |
| T2 | UDF/UDA runtime (new subsystem) | 62 | ~15 |
| T2 | Roles, `GRANT`/`REVOKE`, permission checks (new subsystem) | 15 + setup errors | — |
| T2 | Vector search (ANN index, `similarity_*`) | ~40 | — |
| T3 | Materialized views | 110 | ~6 |
| T3 | Paging state, scatter-gather, multi-partition batches (no new tests; keep green at K shards) | — | — |
| T4 | Topology, peers, replicas, consistency, Paxos, schema agreement | — | ~10 |

---

## T1 — Can be done now

### Crashes (33 conformance, 1 driver)

All 33 crashes are SIGSEGV, the same class as §H6 but much wider than the six skiplisted tests.

- **31 tests:** a frozen collection, tuple or UDT as a partition or clustering key column, or as
  an IN/slice value against one. The fault is in `key::eval_to_cv` →
  `io::resolve_literal_scalar`, reached from `encode_clustering_prefix` (30) and
  `encode_partition_key_from_evals` (6). Tests: `frozen_collections_test` key-usage tests (16),
  `collections_test::*ParameterizedQueriesIsKeyOrderIndependent*` (6), `json_test` paging with
  frozen keys (5), `tuple_type_test::testTupleIn{Partition,Clustering}Key`,
  `user_types_test::testFor7684`, `secondary_index_test::testFullIndexOnClusteringColumn`.
- **2 tests:** `RowIterator::deref` (`simple_query_test::testStaticColumns`,
  `select_ordered_partitioner_test::testRangeKey`). Not yet investigated.

The full fix (canonical, comparable encoding of frozen values in keys) is R8. **Now:** reject
non-scalar key columns at `CREATE TABLE` with a clean `InvalidRequest` until R8 lands, so one
test stops taking the shared server down. After that, drop the skiplist's section (2).

### `system_schema` metadata that drivers rely on (driver only, ~19)

- **`system_schema.columns` reports every clustering column as `partition_key`, with
  `position` 0 and `clustering_order` `none`** (`system_schema.cpp`, the `@todo check this`
  arm). Drivers therefore build a table whose partition key includes the clustering columns,
  render the wrong `PRIMARY KEY ((a, b))` in `DESCRIBE`, and compute token-aware routing keys
  over the wrong columns. Correct values: `kind` ∈ {`partition_key`, `clustering`, `static`,
  `regular`}, `position` = key index (−1 for regular and static), `clustering_order` from the
  table. This is the highest-value fix in this tier. It fails 11 `test_metadata` tests directly
  and is a correctness bug for every driver.
- Table options are accepted but not reflected: `compression = {'enabled': 'false'}` and
  compaction sub-options read back as defaults (`test_compression_disabled`,
  `test_non_size_tiered_compaction`).
- Index target `values(b)` reads back as `b` (`test_multiple_indices`).
- ALTER KEYSPACE does not persist (`architecture-issues.md`, `test_keyspace_alter`).
- `test_refresh_{keyspace,schema}_metadata`, `test_export_keyspace_schema_udts`,
  `test_case_sensitivity`: re-check once the columns fix lands.

### Literals and grammar (~50 conformance, ~25 driver)

- **Hex blob literals do not parse** (`0xcafe`, empty `0x`). `constant_value` has no hex
  alternative, so `0` lexes as an integer and `x` fails. Fails `empty_values_test` (11),
  `testEmptyBlob`, `testBlobAsFunction`, and 12 driver tests (column encryption, Cython
  handlers, `test_can_insert_empty_values_for_int32`).
- **Non-ASCII string literals do not parse.** The parser reads input as
  `lexy::ascii_encoding` (`parsers.cpp` `parse`), so `'é'` fails in `primary_term`. Use UTF-8
  input and validate on decode (5 driver tests including `test_unicode`; any non-English data).
- `NaN`, `Infinity`, `-Infinity` float literals (`testNanInfinityValues`), and the remaining
  exponent form in `testFloatWithExponent`.
- **`vector<T, N>` in DDL.** The engine type, codec and literal exist, but the column-type
  grammar has no `vector`. Most of the 61 vector-test failures stop at `CREATE TABLE`, as do 10
  driver `TypeTestsVector` tests. Once the type parses, the ANN tests move to T2.
- UDT field selection `SELECT v.a` (`select_stmt`: `testFieldSelectionOrderSingleClustering`,
  `testUserDefinedTypes`, `testNullsIn*UDT`). Non-frozen UDT field update and delete
  (`SET v.a = …`, `DELETE v.a`). Nested frozen literals inside map/set
  (`testFrozenMapInSet`, `testFrozenSetInMap`). `ALTER TYPE … ADD` with data
  (`testAddUDTField*`, `testAlterUDT`).
- `ALTER TABLE … RENAME` (rejected today; `testrenameToEmptyTest`, `testRenameColumnWithIndex`).
- Reserved-keyword and identifier validation (`overflow_test::testReservedKeywords`,
  `testIdentifiers`, `keywords_test`).

### LWT on one node (68 conformance, 7 driver)

The single-node rationale in the previous version of this doc ("decided not to implement") is
superseded by the newer plans. `concurrency-isolation-plan.md` phase 2 says that on one node
Paxos "degenerates to a simple in-memory CAS on the owning shard". `multithreading-prep-plan.md`
phase 3 says an LWT "is serialised by that shard's single writer, which is all
Paxos-per-partition needs on one node". G1 (strict serializability) already holds, so
`IF`/`IF NOT EXISTS`/`IF EXISTS` is a read and a conditional write inside one write
transaction, returning `[applied]` plus the current values.

Cassandra already requires a conditional BATCH to touch one partition, so it maps onto the same
single-shard write. Accept `SERIAL`/`LOCAL_SERIAL` as no-ops. This closes most of
`insert_update_if_condition*` (59) and the conditional-BATCH short-circuits
(`testBatch*TTLConditionalInteraction`, `testInvalidCustomTimestamp`), and unmasks their real
assertions. Paxos is T4.

### Functions and aggregates (~60)

- Aggregates: only `COUNT(*)` exists (`execute_select_aggregate`). Add `min`, `max`, `sum`,
  `avg` and `count(col)` with Cassandra's overflow and precision rules (`aggregation_test`: 44
  failures). `count(col)` currently fails to parse in `count_selector`.
- Native function coverage is a hard-coded list (`evaluator.cpp`: 20 names, `*AsBlob` only for
  int/bigint/text). Needed:
  - `typeAsBlob`/`blobAsType` for every native type.
  - Cassandra 5 snake_case aliases (`to_timestamp`, `blob_as_text`, …; ScyllaDB added them in
    `7dce5cd`).
  - Collection functions (`map_keys`, `collection_count`, …; 12 xfail).
  - Arithmetic functions (13 xfail).
- `CAST`: the result column is named after the argument (`i`) instead of `cast(i as text)`,
  and numeric, time and decimal casts disagree with Cassandra (`cast_fcts_test`: 7 fail, 6
  xfail).
- Function calls in term positions (`testPreparedFunctionArgs`, `testInsertUpdateDelete` in
  `term_selection_test`).

### JSON (24 conformance, 1 driver)

`SELECT JSON`, `INSERT … JSON` (with `DEFAULT UNSET`/`NULL`), and `toJson()`/`fromJson()`.
These are rejected cleanly today. The value-codec walk can produce JSON directly, so no
redesign is needed.

### System tables (29)

- `system."IndexInfo"` (built indexes) is queried by every `cassandra_index_test` test (25).
- The `system_views` keyspace (`clients`, `settings`; `testImprovedMaxTTL`).
- **A prepared `SELECT … FROM system_schema.keyspaces WHERE keyspace_name = ?` fails** with
  "unconfigured table keyspaces" (unprepared works; prepared `system.local` works).
  Fails `testDropCreate{Keyspace,Table,Type}IfNotExists` and the driver's
  `test_pool_management`.

### Secondary indexes (36)

- Index targets on UDTs, frozen collections and `FULL()` (asserts at `schema.cpp`
  `index_key_spec`, or "Cannot create index on column of this type").
- An index on a clustering column is not used to satisfy a restriction that skips a preceding
  clustering column (`testIndexesOnClustering`, `testIndexesOnComplexPrimaryKey`).
- Index validation: counters, duration, frozen maps, unknown options.
- Partitions without rows (static only) and paging over them.

### Validation and error wording (~75)

- **`DID NOT RAISE` (44):**
  - Planner shapes Cassandra rejects: `ALLOW FILTERING` gate, `DISTINCT` and slice on
    composite keys, `token()` misuse, partition-key slices, CONTAINS on durations.
  - Counter/non-counter BATCH mixing and oversized batches.
  - UDT definition validation (circular references, non-frozen nesting).
  - Table option validation (`bloom_filter_fp_chance`, `default_time_to_live` ≤ max TTL,
    table `id`).

  Most planner cases retire as a class under R1. Option validation is local.
- **Wrong error message (18):** the §H1 list plus `CLUSTERING ORDER` wording
  (`testMultiOrderingValidation`, `testCreateTable*`), collection-relation and invalid-input
  messages, `token()` argument messages. Retired as a class by R7. Individual strings can be
  fixed now.
- **Null/unset literal coercion (10):** `null` inside tuples, UDTs and collection conditions,
  and date/time string literals (`testDate`, `testDateCompatibility`), currently rejected as
  "Incompatible literal for column type".

### Native protocol and observability (driver ~25)

- **Result paging** (`TODO.md`): `test_fetch_size`, `test_paging_state`,
  `test_paging_callbacks`, `test_execute_concurrent_paged_result`, Cython paged results, and
  `paging_query_test`. Design `paging_state` so it can later carry token + per-shard positions
  (T3); don't bake in a single-cursor format.
- **Tracing** (`TODO.md`): tracing flag, `system_traces.sessions`/`events`
  (`test_trace*`: 7 driver; `trace_cql_test`: 2).
- **Client warnings** (batch-size warning; `test_client_warnings`).
- **v5 `result_metadata_id`** and prepared-statement invalidation on ALTER/DROP
  (`PreparedStatementInvalidationTest`: 4; `prepared_statements_test` invalidation tests,
  which also hit a harness `auth_provider` gap).
- `test_protocol_v5_uses_flag_int`; v6-beta negotiation (`test_valid_protocol_version_beta…`)
  should downgrade cleanly instead of returning a ProtocolError.

### Cassandra 6 features (225 tests, all upstream-xfail)

Constraints (128), `CREATE TABLE LIKE` (35), `format_bytes`/`format_time` (30), comments and
security labels (26), `length` functions (3), `LIST SUPERUSERS` (2). These are skipped because
`system.local.release_version` is `5.0.8`; with the gate removed, 222 xfail and 1 passes.
ScyllaDB lacks them too. They are local features with no shard or replica dependency. Gate them
on a decision to advertise a 6.x `release_version`, not on engine work.

---

## T2 — Needs a redesign or a new subsystem

### Planned redesigns

| Redesign | What it closes now |
|----------|--------------------|
| **R1** plan tree | Wrong rows for `IN` + `ORDER BY` (`testOrderByForInClause*`, `testInOrderByWithoutSelecting`, `testINWithDuplicateValue`), `testEmptyRestrictionValue*` (4), `testFilteringOnDurationColumn` / `…TupleContainingDurations`, most of the `DID NOT RAISE` planner cases, **GROUP BY** and **PER PARTITION LIMIT** (plan nodes `GroupBy`, `PerPartitionLimit`; `select_group_by_test`, `select_limit_test`), function calls in WHERE/PK positions. |
| **R5** message spec | v5 metadata-id / flags and the remaining message-layer gaps above, if they are not fixed by hand first. |
| **R7** structured errors | The 18 wording mismatches as a class. |
| **R8** frozen keys | The 31 key crashes (after the T1 guard), frozen equality, element validation, `FULL()` index targets. |
| **R9** timestamps and tombstones | `USING TIMESTAMP` (23 fail; rejected today): `timestamp_test`, `time_sort_test`, `remove_cell_test`, `range_tombstone_boundary_test`, `tombstones_with_indexed_sstable_test`, `testDrop*WithTimestamp`, static-column deletions, `testReverseQueryWithRangeTombstoneOnMultipleBlocks`. Needs per-cell writetime reconciliation, drop timestamps and range-tombstone records. One node is enough; T4 makes it mandatory, because replicas need last-write-wins. |

### New subsystems (not yet in any plan)

- **UDF/UDA** (62 conformance, ~15 driver metadata). Needs:
  - `CREATE/DROP FUNCTION|AGGREGATE` and `CREATE OR REPLACE`.
  - `system_schema.functions`/`aggregates` (stubs today, §H11).
  - Overload resolution against the builtins.
  - A sandboxed language runtime. ScyllaDB uses Lua/WASM; most upstream bodies are
    `LANGUAGE java` and stay xfail on ScyllaDB as they would here.

  Function definitions are schema, so they ride the T3 DDL barrier.
- **Roles and permissions** (`auth/*`, `role_syntax_test`, `uf_auth_test` setup; 15 fail plus
  most of the 35 setup errors):
  - `CREATE/ALTER/DROP ROLE|USER`, `GRANT`/`REVOKE`, `LIST ROLES/PERMISSIONS`.
  - `system_auth` tables, and a permission check per statement.

  Today the `PasswordAuthenticator` checks a static credential list from config. On one node
  this is local; replicating `system_auth` is T4.
- **Vector search** (~40 beyond the DDL type): an ANN index (`CREATE CUSTOM INDEX … USING
  'StorageAttachedIndex'`), `ORDER BY v ANN OF …`, and the `similarity_*` functions
  (`vector_*_test`, `cql_vector_test`, `vector_fcts_test`). Top-k across shards is a T3 merge.

---

## T3 — Needs multiple shards

The conformance and driver suites have no shard-specific tests. For this tier the conformance
work is the multithreading plan's exit criterion: **both mustpass lists pass at K = 1, 4, 7
logical shards, with results equal to K = 1.** These are the behaviours that change shape or
first become possible.

- **Materialized views** (110 conformance, ~6 driver). A view row's partition key differs from
  the base row's, so on K shards the view mutation lands on another shard. Base and view must
  then update through a cross-shard path (mailbox plus a batchlog-like replay), or a view can
  lose updates on a crash.
  - A single-shard synchronous MV written inside the base transaction is possible today. It
    would have to be redone for T3, so design MVs against the cross-shard mutation path.
  - Includes `CREATE/ALTER/DROP MATERIALIZED VIEW`, view build, `system_schema.views` (stub
    today), and `view_build_status` for drivers.
- **Paging across shards:** the paging state carries the token position plus each shard's
  cursor (plan phase 3). Results must merge in token order, so `token()` range scans,
  `DISTINCT` and unrestricted scans keep Cassandra's order.
- **Multi-partition BATCH:**
  - Each shard's part is atomic, but the batch as a whole is not. Logged batches need a
    batchlog (`concurrency-isolation-plan.md` phase 4), or a clean rejection of multi-shard
    logged batches until one exists.
  - Unlogged and counter batches split by shard.
  - Conditional batches stay single-partition, so LWT (T1) is unaffected.
- **Secondary indexes:**
  - Indexes stay local to each shard: an index query scatter-gathers and merges, and
    `LIMIT`/paging apply after the merge.
  - Index maintenance stays in the base row's shard transaction.
  - ScyllaDB-style global (MV-backed) indexes would be T3 plus MVs; not planned.
- **DDL and schema events:**
  - The D4 barrier publishes each schema version (tables, types, functions, views, roles) to
    every shard.
  - `SCHEMA_CHANGE` events must fan out from whichever shard ran the DDL to every
    subscribed connection.
  - Prepared statements stay node-wide (D5).
- **TRUNCATE**, `system.size_estimates`, and `token()`-ranged scans are per-shard operations
  coordinated by one shard.
- **Shard-aware protocol extensions** (phase 6, `SCYLLA_*` keys). The python-driver suite
  does not exercise them; a ScyllaDB driver run would.
- **Vector ANN:** per-shard top-k plus a merge at the coordinator.

---

## T4 — Needs a distributed database (Cassandra/ScyllaDB parity)

Driver failures that already need more than one node (about 10):
- `test_can_connect_with_{plain,ssl}auth` (expects 4 hosts), `test_clone_shared_lbp`.
- `test_control_connection_port_discovery`, `test_get_control_connection_host`.
- `HostFilterPolicyTests::test_predicate_changes` (127.0.0.2/.3).
- `test_replicas_are_queried`, `test_token_map`, `test_single_interface` (port 9046),
  `test_connection_honor_cluster_port`.

Also already listed in the plans:

- **Replication and consistency:**
  - RF and real `SimpleStrategy`/`NetworkTopologyStrategy` placement.
  - Per-request consistency levels (accepted and ignored today).
  - Read repair, anti-entropy repair, hinted handoff.
- **LWT across replicas:** Paxos per partition with `SERIAL`/`LOCAL_SERIAL` (concurrency
  phase 2). The T1 single-node CAS keeps the same CQL surface.
- **Topology metadata:**
  - `system.peers`/`peers_v2` populated.
  - `TOPOLOGY_CHANGE`/`STATUS_CHANGE` events, which are accepted but never fire today.
  - Real `rpc_address` in `system.local` (`TODO.md`: always 127.0.0.1).
  - Tokens per node.
- **Schema agreement** across nodes (Raft for schema, D4). Drivers wait on
  `schema_version` agreement after every DDL.
- **Timestamps:** last-write-wins across replicas makes R9 mandatory. Explicit and client
  default timestamps must be honoured, not treated as arrival time.
- **Replicated `system_auth`**, and replicated MV and index maintenance (Cassandra MVs are
  eventually consistent).
- Cross-partition transactions and causal reads (concurrency phases 3–4; beyond Cassandra
  parity).

---

## Corrections to the previous status (2026-07-13 / 11-29)

- **§H2:** CONTAINS / CONTAINS KEY residual filtering is implemented (`evaluate_contains`).
  Only `apply_operator`'s fallback still returns `false`.
- **§H4:** all three 64 KiB tests now pass, and upstream dropped the xfail on two of them
  (`0abff18`). `testMapsWithElementsBiggerThan64K` and `testSetsWithElementsBiggerThan64K`
  pass; `testCKQueryWithValueOver64K` is still an xpass.
- **§H6:** still open, but the crash class covers 31 tests, not 6 (see T1 crashes).
- **§H9:** row liveness is fixed (`testAlterOnlyColumnBehaviorWithFlush` passes). The timestamp
  parts move to R9 (T2).
- **§H10:** stale. The native layer has no `assert_not_implemented` sites left, and
  `testFilteringOnDurationColumn` no longer crashes (it returns wrong rows). Six
  "planner should have rejected" backstops remain in `engine.cpp`, plus the index-spec asserts
  in `schema.cpp`.
- **§H14:** `testFilteringWithoutIndicesWithFrozenCollections` passes. `GROUP BY`/`PER
  PARTITION LIMIT` are still rejected (T2 under R1).
- **Bind-marker numbering:** still fixed. `testFieldSelectionOrderSingleClustering` now fails
  on UDT field selection (`v.a`), not on bind markers.
- **Single-node LWT stance:** superseded; see T1.

### Still true from the previous status

- §H1 wording mismatches (`testAdderNonCounter`, `testAllowFilteringOnPartitionKeyWithCounters`,
  `testAlias`, `testAlterTypeUsedInPartitionKey`, `testBatchWithInRestriction`) are part of
  T1/R7.
- §H8 UDT-with-duration filtering (`testFilteringOnUdtContainingDurations`) is still
  skiplisted.
- §H11 `system_schema` stubs (views, triggers, dropped columns, functions, aggregates) are
  owned by MV (T3), R9 and UDF (T2).
- §H12 `column_value_or_null` centralization is unchanged.
- The 64 KiB key-value cap is enforced; collection elements are deliberately uncapped.
- `testDoubleWith` × 2 stays skiplisted (permissive parser).

### Upstream xpasses (26)

Features that pass here but are xfail on ScyllaDB:
- `ALTER … IF [NOT] EXISTS` (6).
- `DISTINCT` with static columns and paging (3).
- Multi-column relations with unset values and tuples.
- `testInsertWithTtl`, `testLargeClusteringINValues`, `testFilteringWithOrderClause`,
  `testCreateKeyspaceWithSimpleStrategyNoOptions`, and others.

They are in `mustpass.txt` like any other pass.
