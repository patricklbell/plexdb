## CQL conformance status

Snapshot of **2026-12-16**: plexdb with last-write-wins timestamps and stored tombstones, against
the pinned refs of both suites, with [deferred features](#deferred-features) skipped.

| Suite | Upstream ref | Collected | Pass | Fail + error | Skip | xfail / xpass | Crashes |
|-------|--------------|----------:|-----:|-------------:|-----:|--------------:|--------:|
| Conformance (`tools/cql/conformance_tests`, ScyllaDB `test/cqlpy/cassandra_tests`) | scylladb `02c631f` | 1,634 | **410** | 339 + 10 | 705 | 143 / 27 | 6 |
| Driver (`tools/cql/driver_tests`, python-driver `tests/integration/standard`) | apache/cassandra-python-driver `02c5f8b` | 397 | **177** | ~96 | 99 | — | 0 |

The driver row is from the 2026-12-14 run (108 + 13 fail + error), less the 25 materialized-view
and user-defined-function tests now deselected.

Reproduce with `bash tools/cql/conformance_tests/run.sh -b <server>` and
`bash tools/cql/driver_tests/run_python_driver.sh -b <server>`. Both are pinned to the refs above,
and each `mustpass.txt` is the passing set of these runs. The 27 xpasses (features ScyllaDB
lacks, such as `ALTER ... IF [NOT] EXISTS` and `DISTINCT` over static columns) are in the
mustpass list like any other pass.

## Overview

This page lists the work left to do. Nearly every gap can be closed on the current single-node,
single-shard architecture. Multiple shards change how some of these features are built (see
[Multiple shards](#multiple-shards)), but nothing needs to wait for them. Only replication,
topology and cross-node consensus need multiple nodes.

Counts are failing tests (fail + error) in the current runs. Features that are
[deferred](#deferred-features) are skipped by both suites, so they are not counted as failures and
are not listed here.

| Area | Needs | Conformance | Driver |
|------|-------|------------:|-------:|
| [Crashes](#crashes) | Fix now | 6 | — |
| [`system_schema` metadata](#system_schema-metadata) | Fix now | — | ~2 |
| [Literals and grammar](#literals-and-grammar) | Fix now | ~50 | ~25 |
| [Lightweight transactions](#lightweight-transactions) | Fix now | 68 | 7 |
| [Functions and aggregates](#functions-and-aggregates) | Fix now | ~40 | — |
| [JSON](#json) | Fix now | 24 | 1 |
| [System tables](#system-tables) | Fix now | ≤ 11 | — |
| [Secondary indexes](#secondary-indexes) | Fix now | 36 | 1 |
| [Validation and error wording](#validation-and-error-wording) | Fix now; wording as a class is a redesign | ~75 | ~10 |
| [Native protocol](#native-protocol-and-observability) | Fix now | ~4 | ~25 |
| [Query planning](#query-planning) (`GROUP BY`, `PER PARTITION LIMIT`, empty restrictions) | Fix now | ~20 | — |
| [Roles and permissions](#roles-and-permissions) | New subsystem | 15 + setup errors | — |
| [Multiple nodes](#multiple-nodes) | Distributed database | — | ~10 |

---

## Fixes on the current architecture

### Crashes

Each crash is an assert; the shared server restarts after it, which destabilises the next test.
A frozen collection, tuple or UDT as a partition or clustering key column is rejected at
`CREATE TABLE` with `InvalidRequest`; the full fix, a canonical comparable encoding, is
[frozen values in keys](cql-conformance-plan.md#frozen-values-in-keys).

- **3 tests:** filtering on a list, map or tuple containing a duration reaches
  `compare_column_value` (`select_test::testFilteringOn{List,Map,Tuple}ContainingDurations`).
  Reject the comparison in the planner.
- **2 tests:** a range whose start lies past its end dereferences the end iterator: an empty
  clustering range (`t > 7 AND t < 5`, `simple_query_test::testStaticColumns`) and a range on
  partition-key values, which Cassandra rejects
  (`select_ordered_partitioner_test::testRangeKey`).
- **1 test:** `split_index_leaf: cannot split an empty leaf` for a clustering key larger than a
  page (`insert_invalidate_sized_records_test::testsingleValueClustering`). Reject oversized keys.

### `system_schema` metadata

These affect every driver, not only the tests. The schema is rows in the `system_schema` tables,
so `keyspaces`, `tables`, `columns`, `indexes`, `types` and `dropped_columns` read back what DDL
wrote, with Cassandra's table options and defaults.

- `test_collection_indexes`: `keys()`/`entries()` index targets on a map are rejected.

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
- **`vector<T, N>`** parses in DDL. Remaining vector failures are in functions, literals of
  nested vectors and validation.
- UDT field selection `SELECT v.a` (`testFieldSelectionOrderSingleClustering`,
  `testUserDefinedTypes`, `testNullsIn*UDT`); non-frozen UDT field update and delete
  (`SET v.a = …`, `DELETE v.a`); nested frozen literals inside map and set
  (`testFrozenMapInSet`, `testFrozenSetInMap`); `ALTER TYPE … ADD` with existing data
  (`testAddUDTField*`, `testAlterUDT`).
- `ALTER TABLE … RENAME` of an empty name (`testrenameToEmptyTest`).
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
  `avg` and `count(col)` with Cassandra's overflow and precision rules (`aggregation_test`: 23).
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

Built-in tables are generated from `cql/codegen/builtin.json`. Stored ones are ordinary
B-trees; `system.local`, `system_views.*` and `system_virtual_schema.*` are computed on read.

- `system_views.clients` and the rest of `settings` (`testImprovedMaxTTL`).
- `system_schema.views`, `triggers`, `functions` and `aggregates` are empty, filled by the
  features that own them.

### Secondary indexes

- Index targets on UDTs, frozen collections and `FULL()` (asserts in `schema.cpp`
  `index_key_spec`, or "Cannot create index on column of this type").
- An index on a clustering column is not used for a restriction that skips a preceding
  clustering column (`testIndexesOnClustering`, `testIndexesOnComplexPrimaryKey`).
- Index validation: counters, duration, frozen maps, unknown options.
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

### Roles and permissions

`auth/*` and `role_syntax_test`: 15 fail, plus most of the 35 setup errors.
- `CREATE/ALTER/DROP ROLE|USER`, `GRANT`/`REVOKE`, `LIST ROLES/PERMISSIONS`.
- `system_auth` tables and a permission check per statement.

Today `PasswordAuthenticator` checks a static credential list from the config.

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
- **Write timestamps** come from one clock per database. Each shard needs its own clock that
  stays ahead of every timestamp it has issued, so server timestamps keep following commit order
  within a partition.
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
- **Last-write-wins across replicas.** Writes already merge by timestamp and keep their
  tombstones; replicas add hinted handoff and repair, and purging a tombstone after
  `gc_grace_seconds` then also needs every replica to have seen it.
- Replicated `system_auth`, materialized views and index maintenance.
- Cross-partition transactions and causal reads (beyond Cassandra parity;
  [`concurrency-isolation-plan.md`](concurrency-isolation-plan.md)).

---

## Deferred features

Not being worked on. Their tests are skipped in both suites, so they do not appear as failures.
To pick one up, delete its skip, then fix the tests that fail.

plexdb tells clients each one is unsupported: its statements fail with `InvalidRequest` and a
message that names the feature, not a syntax error, and `system_views.settings` reports the
Cassandra switch for it as `false` where one exists. Cassandra 6 features are the exception:
`system.local.release_version` is `5.0.8`, and like Cassandra 5 plexdb rejects their syntax.

| Feature | Skipped tests | How they are skipped |
|---------|---------------|----------------------|
| [Materialized views](#materialized-views) | 121 conformance, 11 driver | `view_*` files in the conformance skiplist; `MaterializedView*`, `test_refresh_metadata_for_mv` and `test_table_extensions` in the driver skiplist |
| [User-defined functions and aggregates](#user-defined-functions-and-aggregates) | 111 conformance, 14 driver | `uf_*` files and the tests that create functions or aggregates in both skiplists |
| [Vector search](#vector-search) | 66 conformance | Search tests in `vector_*_test` and `vector_fcts_test` in the conformance skiplist. `vector` type tests still run. |
| [Cassandra 6 features](#cassandra-6-features) | 225 conformance | `conftest.py` skips every test that requests upstream's `new_to_cassandra_6` fixture |

### Materialized views

`CREATE/ALTER/DROP MATERIALIZED VIEW` fail with `InvalidRequest`, and
`materialized_views_enabled` is `false`. Supporting them needs view build,
`system_schema.views`, and `view_build_status` for drivers. On one shard the view write can go in
the base row's transaction. Route it through a mutation path that can later target another shard
(see [Multiple shards](#multiple-shards)), so the feature survives the move to multiple shards
unchanged. The porting shim also lacks `nodetool.no_autocompaction_context` (1 test).

### User-defined functions and aggregates

`CREATE [OR REPLACE] FUNCTION|AGGREGATE` and `DROP FUNCTION|AGGREGATE` fail with
`InvalidRequest`, and `user_defined_functions_enabled` and
`scripted_user_defined_functions_enabled` are `false`. Supporting them needs:
- `CREATE/DROP FUNCTION|AGGREGATE` and `CREATE OR REPLACE`.
- `system_schema.functions` and `aggregates`.
- Overload resolution against the built-in functions.
- A sandboxed language runtime. ScyllaDB uses Lua and WASM; most upstream bodies are
  `LANGUAGE java` and stay xfail on ScyllaDB, as they would here.
- `createFunctionOverload` in the porting shim (3 tests).

### Vector search

`CREATE CUSTOM INDEX`, `CREATE INDEX … USING '…'`, `ORDER BY v ANN OF …` and calls to
`similarity_*` fail with `InvalidRequest`. Supporting them needs an ANN index
(`StorageAttachedIndex`), ANN ordering, and the `similarity_*` functions.

### Cassandra 6 features

Constraints (128), `CREATE TABLE LIKE` (35), `format_bytes`/`format_time` (30), comments and
security labels (26), `length` functions (3), `LIST SUPERUSERS` (2). The skip applies whatever
`system.local.release_version` reports; with the skip and the version gate removed, 222 xfail
and 1 passes. ScyllaDB lacks them too. They are local features; supporting them starts with
deciding to advertise a 6.x `release_version`.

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
