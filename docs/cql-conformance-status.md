## CQL conformance status

Snapshot of **2026-12-06**: plexdb `e324525` against the upstream heads of both suites.

| Suite | Upstream ref | Collected | Pass | Fail + error | Skip | xfail / xpass | Crashes |
|-------|--------------|----------:|-----:|-------------:|-----:|--------------:|--------:|
| Conformance (`tools/cql/conformance_tests`, ScyllaDB `test/cqlpy/cassandra_tests`) | scylladb `02c631f` | 1,634 | **354** | 618 + 35 | 406 | 195 / 26 | 33 |
| Driver (`tools/cql/driver_tests`, python-driver `tests/integration/standard`) | apache/cassandra-python-driver `02c5f8b` | 397 | **155** | 130 + 13 | 99 | — | 1 |

Reproduce with `bash tools/cql/conformance_tests/run.sh -b <server>` and
`bash tools/cql/driver_tests/run_python_driver.sh -b <server>`. Both are pinned to the refs above,
and each `mustpass.txt` is the passing set of these runs. The 26 xpasses (features ScyllaDB
lacks, such as `ALTER ... IF [NOT] EXISTS` and `DISTINCT` over static columns) are in the
mustpass list like any other pass.

## Overview

Nearly every gap can be closed on the current single-node, single-shard architecture. Multiple
shards change how some of these features are built (see [Multiple shards](#multiple-shards)), but
nothing needs to wait for them. Only replication, topology and cross-node consensus need
multiple nodes.

Counts are failing conformance tests (fail + error) unless marked otherwise.

| Area | Needs | Conformance | Driver |
|------|-------|------------:|-------:|
| [Crashes](#crashes) on non-scalar key columns | Fix now; full fix is a redesign | 33 | 1 |
| [`system_schema` metadata](#system_schema-metadata) | Fix now | — | ~19 |
| [Literals and grammar](#literals-and-grammar) | Fix now | ~50 | ~25 |
| [Lightweight transactions](#lightweight-transactions) | Fix now | 68 | 7 |
| [Functions and aggregates](#functions-and-aggregates) | Fix now | ~60 | — |
| [JSON](#json) | Fix now | 24 | 1 |
| [System tables](#system-tables) | Fix now | 29 | 1 |
| [Secondary indexes](#secondary-indexes) | Fix now | 36 | 1 |
| [Validation and error wording](#validation-and-error-wording) | Fix now; wording as a class is a redesign | ~75 | ~10 |
| [Native protocol](#native-protocol-and-observability) | Fix now | ~4 | ~25 |
| [Query planning](#query-planning) (`GROUP BY`, `PER PARTITION LIMIT`, empty restrictions) | Fix now | ~20 | — |
| [Timestamps and tombstones](#redesigns) | Redesign | 23 | — |
| [User-defined functions](#user-defined-functions-and-aggregates) | New subsystem | 62 | ~15 |
| [Roles and permissions](#roles-and-permissions) | New subsystem | 15 + setup errors | — |
| [Vector search](#vector-search) | New subsystem | ~40 | — |
| [Materialized views](#materialized-views) | New subsystem | 110 | ~6 |
| [Multiple nodes](#multiple-nodes) | Distributed database | — | ~10 |
| [Cassandra 6 features](#cassandra-6-features) | Version decision | 225 skipped | — |

---

## Fixes on the current architecture

### Crashes

All 33 crashes are SIGSEGV. The shared server restarts after each, which destabilises the next
test.

- **31 tests:** a frozen collection, tuple or UDT as a partition or clustering key column, or as
  an `IN`/slice value against one. The fault is in `key::eval_to_cv` →
  `io::resolve_literal_scalar`, reached from `encode_clustering_prefix` (30) and
  `encode_partition_key_from_evals` (6). Tests: `frozen_collections_test` key-usage tests (16),
  `collections_test::*ParameterizedQueriesIsKeyOrderIndependent*` (6), `json_test` paging with
  frozen keys (5), `tuple_type_test::testTupleIn{Partition,Clustering}Key`,
  `user_types_test::testFor7684`, `secondary_index_test::testFullIndexOnClusteringColumn`.
- **2 tests:** `RowIterator::deref` (`simple_query_test::testStaticColumns`,
  `select_ordered_partitioner_test::testRangeKey`). Not yet investigated.

Reject non-scalar key columns at `CREATE TABLE` with a clean `InvalidRequest` now. The full fix,
a canonical comparable encoding, is
[frozen values in keys](cql-conformance-plan.md#frozen-values-in-keys).

### `system_schema` metadata

These affect every driver, not only the tests.

- **`system_schema.columns` reports every clustering column as `partition_key`, with
  `position` 0 and `clustering_order` `none`** (`system_tables.cpp`, the `@todo check this`
  arm). Drivers then build a partition key that includes the clustering columns, render the
  wrong `PRIMARY KEY ((a, b))` in `DESCRIBE`, and route token-aware requests on the wrong
  columns. Correct values: `kind` ∈ {`partition_key`, `clustering`, `static`, `regular`},
  `position` = key index (−1 for regular and static), `clustering_order` from the table. Fails
  11 `test_metadata` tests directly; the most valuable fix in this document.
- Table options are accepted but read back as defaults: `compression = {'enabled': 'false'}`
  and compaction sub-options (`test_compression_disabled`, `test_non_size_tiered_compaction`).
- Index target `values(b)` reads back as `b` (`test_multiple_indices`).
- `ALTER KEYSPACE` does not persist (`architecture-issues.md`, `test_keyspace_alter`).
- `test_refresh_{keyspace,schema}_metadata`, `test_export_keyspace_schema_udts`,
  `test_case_sensitivity`: re-check after the columns fix.

### Literals and grammar

- **Hex blob literals do not parse** (`0xcafe`, empty `0x`). `constant_value` has no hex
  alternative, so `0` lexes as an integer and `x` fails. Fails `empty_values_test` (11),
  `testEmptyBlob`, `testBlobAsFunction`, and 12 driver tests (column encryption, Cython
  handlers, `test_can_insert_empty_values_for_int32`).
- **Non-ASCII string literals do not parse.** The parser reads input as
  `lexy::ascii_encoding` (`parsers.cpp` `parse`), so `'é'` fails in `primary_term`. Read UTF-8
  and validate on decode (5 driver tests including `test_unicode`).
- `NaN`, `Infinity`, `-Infinity` float literals (`testNanInfinityValues`), and the remaining
  exponent form in `testFloatWithExponent`.
- **`vector<T, N>` in DDL.** The engine type, codec and literal exist, but the column-type
  grammar has no `vector`. Most of the 61 vector-test failures stop at `CREATE TABLE`, as do 10
  driver `TypeTestsVector` tests.
- UDT field selection `SELECT v.a` (`testFieldSelectionOrderSingleClustering`,
  `testUserDefinedTypes`, `testNullsIn*UDT`); non-frozen UDT field update and delete
  (`SET v.a = …`, `DELETE v.a`); nested frozen literals inside map and set
  (`testFrozenMapInSet`, `testFrozenSetInMap`); `ALTER TYPE … ADD` with existing data
  (`testAddUDTField*`, `testAlterUDT`).
- `ALTER TABLE … RENAME` (`testrenameToEmptyTest`, `testRenameColumnWithIndex`).
- Reserved-keyword and identifier validation (`overflow_test::testReservedKeywords`,
  `testIdentifiers`, `keywords_test`).

### Lightweight transactions

On one node an LWT is a compare-and-set under the shard's single writer, which is all Paxos per
partition needs there ([`concurrency-isolation-plan.md`](concurrency-isolation-plan.md),
[`multithreading-prep-plan.md`](multithreading-prep-plan.md)). Strict serializability already
holds, so `IF`/`IF NOT EXISTS`/`IF EXISTS` is a read and a conditional write in one write
transaction, returning `[applied]` and the current values. A conditional BATCH must already
touch one partition, so it is the same single-shard write. Accept `SERIAL`/`LOCAL_SERIAL` as
no-ops.

Closes most of `insert_update_if_condition*` (59) and the conditional-BATCH tests
(`testBatch*TTLConditionalInteraction`, `testInvalidCustomTimestamp`). Paxos across replicas is
[multiple-node](#multiple-nodes) work with the same CQL surface.

### Functions and aggregates

- **Aggregates.** Only `COUNT(*)` exists (`execute_select_aggregate`). Add `min`, `max`, `sum`,
  `avg` and `count(col)` with Cassandra's overflow and precision rules (`aggregation_test`: 44).
  `count(col)` currently fails to parse in `count_selector`.
- **Native functions** are a hard-coded list (`evaluator.cpp`: 20 names, `*AsBlob` only for
  int, bigint and text). Needed:
  - `typeAsBlob`/`blobAsType` for every native type.
  - Cassandra 5 snake_case aliases (`to_timestamp`, `blob_as_text`, …).
  - Collection functions (`map_keys`, `collection_count`, …; 12 xfail).
  - Arithmetic functions (13 xfail).
- **`CAST`.** The result column is named after the argument (`i`) instead of
  `cast(i as text)`, and numeric, time and decimal casts disagree with Cassandra
  (`cast_fcts_test`: 7 fail, 6 xfail).
- Function calls in term positions (`testPreparedFunctionArgs`, `testInsertUpdateDelete` in
  `term_selection_test`).

### JSON

`SELECT JSON`, `INSERT … JSON` (with `DEFAULT UNSET`/`NULL`), and `toJson()`/`fromJson()`, all
rejected cleanly today. The value-codec walk can produce JSON directly.

### System tables

- `system."IndexInfo"` (built indexes), queried by every `cassandra_index_test` test (25).
- The `system_views` keyspace (`clients`, `settings`; `testImprovedMaxTTL`).
- **A prepared `SELECT … FROM system_schema.keyspaces WHERE keyspace_name = ?` fails** with
  "unconfigured table keyspaces"; the unprepared query and prepared `system.local` work. Fails
  `testDropCreate{Keyspace,Table,Type}IfNotExists` and the driver's `test_pool_management`.
- `system_schema.views`, `triggers`, `dropped_columns`, `functions` and `aggregates` are
  stubs, filled by the features that own them.

### Secondary indexes

- Index targets on UDTs, frozen collections and `FULL()` (asserts in `schema.cpp`
  `index_key_spec`, or "Cannot create index on column of this type").
- An index on a clustering column is not used for a restriction that skips a preceding
  clustering column (`testIndexesOnClustering`, `testIndexesOnComplexPrimaryKey`).
- Index validation: counters, duration, frozen maps, unknown options.
- Partitions with only a static row, and paging over them.
- Filtering on a UDT containing a duration aborts the server
  (`testFilteringOnUdtContainingDurations`, skiplisted).

### Validation and error wording

- **Statements Cassandra rejects but plexdb accepts** (`DID NOT RAISE`, 44):
  - Planner shapes: the `ALLOW FILTERING` gate, `DISTINCT` and slices on composite keys,
    `token()` misuse, partition-key slices, `CONTAINS` on durations.
  - Counter and non-counter BATCH mixing, oversized batches.
  - UDT definitions (circular references, non-frozen nesting).
  - Table options (`bloom_filter_fp_chance`, `default_time_to_live` ≤ max TTL, table `id`).
- **Wrong error message** (18): `testAdderNonCounter`, `testAllowFilteringOnPartitionKeyWithCounters`,
  `testAlias`, `testAlterTypeUsedInPartitionKey`, `testBatchWithInRestriction`, `CLUSTERING
  ORDER` wording (`testMultiOrderingValidation`, `testCreateTable*`), collection-relation,
  invalid-input and `token()` argument messages. Individual strings can be fixed now;
  [structured errors](cql-conformance-plan.md#structured-errors) fixes them as a class.
- **Null and unset literals** (10): `null` inside tuples, UDTs and collection conditions, and
  date/time string literals (`testDate`, `testDateCompatibility`), currently rejected as
  "Incompatible literal for column type".

### Query planning

Extensions to the SELECT pipeline (source → filter → output):
- `GROUP BY` (`select_group_by_test`) and `PER PARTITION LIMIT` (`select_limit_test`), both
  rejected today.
- `IN` with `ORDER BY`: re-check `testOrderByForInClause*`, `testInOrderByWithoutSelecting` and
  `testINWithDuplicateValue` now that sorted IN merges partitions.
- Empty restriction values (`testEmptyRestrictionValue*`, 4) and filtering on durations
  (`testFilteringOnDurationColumn`, `…TupleContainingDurations`), which return wrong rows.
- Function calls in `WHERE` and key positions.
- Shapes that reach the "planner should have rejected" `assert_not_implemented` backstops in
  `engine.cpp` and `evaluator.cpp`: reject them in the planner.

### Native protocol and observability

- **Result paging** (`TODO.md`): `test_fetch_size`, `test_paging_state`,
  `test_paging_callbacks`, `test_execute_concurrent_paged_result`, Cython paged results,
  `paging_query_test`. See [multiple shards](#multiple-shards) for the paging-state format.
- **Tracing** (`TODO.md`): the tracing flag and `system_traces.sessions`/`events` (`test_trace*`:
  7 driver; `trace_cql_test`: 2).
- **Client warnings** (batch-size warning; `test_client_warnings`).
- **v5 `result_metadata_id`** and prepared-statement invalidation on `ALTER`/`DROP`
  (`PreparedStatementInvalidationTest`: 4; the `prepared_statements_test` invalidation tests).
- `test_protocol_v5_uses_flag_int`. A v6-beta request (`test_valid_protocol_version_beta…`)
  should downgrade cleanly instead of returning a ProtocolError.

---

## Redesigns and new subsystems

### Redesigns

Described in [`cql-conformance-plan.md`](cql-conformance-plan.md).

| Redesign | Tests it closes |
|----------|-----------------|
| [Message spec](cql-conformance-plan.md#message-spec) | v5 metadata id and flags, unless fixed by hand first |
| [Structured errors](cql-conformance-plan.md#structured-errors) | The 18 wording mismatches |
| [Frozen values in keys](cql-conformance-plan.md#frozen-values-in-keys) | The 31 key crashes, element validation, `FULL()` index targets |
| [Timestamps and tombstones](cql-conformance-plan.md#timestamps-and-tombstones) | `USING TIMESTAMP` (23, rejected today): `timestamp_test`, `time_sort_test`, `remove_cell_test`, `range_tombstone_boundary_test`, `tombstones_with_indexed_sstable_test`, `testDrop*WithTimestamp`, static-column deletions, `testReverseQueryWithRangeTombstoneOnMultipleBlocks` |

### User-defined functions and aggregates

62 conformance tests, ~15 driver metadata tests.
- `CREATE/DROP FUNCTION|AGGREGATE` and `CREATE OR REPLACE`.
- `system_schema.functions` and `aggregates`.
- Overload resolution against the built-in functions.
- A sandboxed language runtime. ScyllaDB uses Lua and WASM; most upstream bodies are
  `LANGUAGE java` and stay xfail on ScyllaDB, as they would here.

### Roles and permissions

`auth/*`, `role_syntax_test`, and `uf_auth_test` setup: 15 fail, plus most of the 35 setup
errors.
- `CREATE/ALTER/DROP ROLE|USER`, `GRANT`/`REVOKE`, `LIST ROLES/PERMISSIONS`.
- `system_auth` tables and a permission check per statement.

Today `PasswordAuthenticator` checks a static credential list from the config.

### Vector search

~40 tests beyond the DDL type: an ANN index (`CREATE CUSTOM INDEX … USING
'StorageAttachedIndex'`), `ORDER BY v ANN OF …`, and the `similarity_*` functions
(`vector_*_test`, `cql_vector_test`, `vector_fcts_test`).

### Materialized views

110 conformance tests, ~6 driver tests. `CREATE/ALTER/DROP MATERIALIZED VIEW`, view build,
`system_schema.views`, and `view_build_status` for drivers. On one shard the view write can go
in the base row's transaction. Route it through a mutation path that can later target another
shard (see below), so the feature survives the move to multiple shards unchanged.

---

## Multiple shards

The suites have no shard-specific tests. Once requests route to K shards, the bar is that both
mustpass lists pass at K = 1, 4 and 7 with results equal to K = 1
([`multithreading-prep-plan.md`](multithreading-prep-plan.md),
[`partitioning-plan.md`](partitioning-plan.md)). Features built now should leave room for the
following.

- **Paging state** carries a token position plus a per-shard cursor; do not settle on a
  single-cursor format. Results merge in token order, so `token()` ranges, `DISTINCT` and
  unrestricted scans keep Cassandra's order.
- **Materialized views.** A view row's partition key usually maps to another shard, so the view
  write needs a cross-shard path (a mailbox plus batchlog-style replay) to survive a crash.
- **Multi-partition BATCH.** Each shard's part is atomic, the whole batch is not. Logged batches
  need a batchlog, or a clean rejection of multi-shard logged batches until one exists. Unlogged
  and counter batches split by shard. Conditional batches stay single-partition.
- **Secondary indexes** stay local to each shard: an index query scatters and merges, and
  `LIMIT` and paging apply after the merge. Index maintenance stays in the base row's shard
  transaction.
- **DDL.** Each schema version (tables, types, functions, views, roles) is published to every
  shard. `SCHEMA_CHANGE` events fan out from the shard that ran the DDL to every subscribed
  connection. Prepared statements stay node-wide.
- **TRUNCATE**, `system.size_estimates` and `token()`-ranged scans are per-shard operations
  coordinated by one shard.
- **Vector ANN:** per-shard top-k, merged by the coordinator.
- **Shard-aware protocol extensions** (`SCYLLA_*` keys). Not exercised by python-driver; a
  ScyllaDB driver run would.

---

## Multiple nodes

About 10 driver tests already expect more than one host:
- `test_can_connect_with_{plain,ssl}auth` (4 hosts), `test_clone_shared_lbp`.
- `test_control_connection_port_discovery`, `test_get_control_connection_host`.
- `HostFilterPolicyTests::test_predicate_changes` (127.0.0.2 and .3).
- `test_replicas_are_queried`, `test_token_map`, `test_single_interface` (port 9046),
  `test_connection_honor_cluster_port`.

Beyond those, Cassandra and ScyllaDB parity needs:
- **Replication and consistency:** replication factor and real `SimpleStrategy`/
  `NetworkTopologyStrategy` placement; per-request consistency levels (accepted and ignored
  today); read repair, anti-entropy repair, hinted handoff.
- **Paxos per partition** for LWT, with `SERIAL`/`LOCAL_SERIAL`.
- **Topology metadata:** populated `system.peers`/`peers_v2`; `TOPOLOGY_CHANGE` and
  `STATUS_CHANGE` events (accepted, never fired); a real `rpc_address` in `system.local`
  (always 127.0.0.1); tokens per node.
- **Schema agreement** across nodes. Drivers wait on `schema_version` agreement after every DDL.
- **Last-write-wins timestamps** across replicas, which makes explicit and client-default
  timestamps mandatory.
- Replicated `system_auth`, materialized views and index maintenance.
- Cross-partition transactions and causal reads (beyond Cassandra parity;
  [`concurrency-isolation-plan.md`](concurrency-isolation-plan.md)).

---

## Cassandra 6 features

225 tests: constraints (128), `CREATE TABLE LIKE` (35), `format_bytes`/`format_time` (30),
comments and security labels (26), `length` functions (3), `LIST SUPERUSERS` (2). They skip
because `system.local.release_version` is `5.0.8`; with the gate removed, 222 xfail and 1 passes.
ScyllaDB lacks them too. They are local features; supporting them starts with deciding to
advertise a 6.x `release_version`.

## Deliberate divergences

- The parser accepts some shapes Cassandra rejects with `SyntaxException` (`testDoubleWith` × 2,
  skiplisted) where rejecting them would need bespoke logic.
- Key values are capped at 64 KiB, as in Cassandra. Collection elements are not: Cassandra
  rejects map keys and set elements over 64 KiB only in unprepared statements, and never limits
  list elements or bind values (scylladb/scylladb#7745), so matching it exactly is not worth it.

## Harness gaps

These fail tests without saying anything about the server.
- Upstream module-scoped fixtures that depend on our function-scoped `test_keyspace` raise a
  ScopeMismatch (8 tests, `secondary_index_on_map_entries_test`).
- The driver suite runs one server without credentials, so the 11 `test_authentication*` tests
  that expect `PasswordAuthenticator` to reject bad credentials cannot pass. Needs a second
  server configured with credentials.
- `createFunctionOverload` is missing from the porting shim (3 tests, UDFs).
- `nodetool.no_autocompaction_context` is missing (1 test, materialized views).
