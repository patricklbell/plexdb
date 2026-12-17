## CQL conformance status

Snapshot of **2026-12-17**: plexdb against the pinned refs of both suites, with
[deferred features](#deferred-features) skipped.

| Suite | Upstream ref | Collected | Pass | Fail + error | Skip | xfail / xpass | Crashes |
|-------|--------------|----------:|-----:|-------------:|-----:|--------------:|--------:|
| Conformance (`tools/cql/conformance_tests`, ScyllaDB `test/cqlpy/cassandra_tests`) | scylladb `02c631f` | 1,634 | **754** | 73 + 25 | 589 | 138 / 55 | 0 |
| Driver (`tools/cql/driver_tests`, python-driver `tests/integration/standard`) | apache/cassandra-python-driver `02c5f8b` | 397 | **210** | 66 + 7 | 103 + 11 deselected | — | 0 |

Reproduce with `bash tools/cql/conformance_tests/run.sh -b <server>` and
`bash tools/cql/driver_tests/run_python_driver.sh -b <server>`. Both are pinned to the refs above,
and each `mustpass.txt` is the passing set of these runs. The xpasses (features ScyllaDB lacks,
such as `ALTER ... IF [NOT] EXISTS` and `DISTINCT` over static columns) are in the mustpass list
like any other pass.

## Overview

This page lists the work left to do. Every conformance failure is in a subsystem that does not
exist yet (user-defined functions, roles) or is a [deliberate divergence](#deliberate-divergences).
The open work on the current architecture is the tests both ScyllaDB and plexdb fail, which the
suite marks xfail, and the driver suite's protocol features.

Counts are failing tests (fail + error) in the current runs. Features that are
[deferred](#deferred-features) are skipped by both suites, so they are not counted as failures and
are not listed here.

| Area | Needs | Conformance | Driver |
|------|-------|------------:|-------:|
| [Expected failures](#expected-failures) | Fix now | ~110 xfail | — |
| [Native protocol](#native-protocol) | Fix now | — | ~20 |
| [Types and literals](#types-and-literals) | Fix now | — | 9 |
| [User-defined functions](#user-defined-functions-and-aggregates) | New subsystem | 63 | 16 |
| [Roles and permissions](#roles-and-permissions) | New subsystem | 9 + 25 setup errors | 11 (harness) |
| [Stored key size](#deliberate-divergences) | Overflow keys | 1 | — |
| [Multiple nodes](#multiple-nodes) | Distributed database | — | ~13 |

---

## Fixes on the current architecture

### Expected failures

Tests ScyllaDB also fails are marked xfail upstream, so they do not count as failures, but each
one is Cassandra behaviour plexdb lacks. Excluding user-defined functions and roles:

- **Arithmetic operators** (`operation_fcts_test`, 13): `+ - * / %` on numbers, durations and
  dates, string concatenation, precedence, overflow and division by zero.
- **Collection functions** (`collection_fcts_test`, 12): `map_keys`, `map_values`,
  `collection_count`, `collection_min/max/sum/avg`.
- **Collection element and slice selection** (`collections_test`, 13): `m[k]`, `l[i]`,
  `s[a..b]`, nested access into frozen collections and UDTs, and their result metadata.
- **`writetime`/`ttl`/`maxwritetime` of collections and UDTs** (`writetime_or_ttl_test`, 14;
  `timestamp_test`, 2).
- **Multi-column relations** (`select_multi_column_relation_test`, 8), including with indexes
  and `ALLOW FILTERING`.
- **Literals as selectors** (`term_selection_test`, 6) and `CAST` outside the selection
  (`cast_fcts_test`, 5).
- `ALTER TABLE` type compatibility and compression options (`alter_test`, 6;
  `testCreateTableWithCompression`, `testInvalidCompactionOptions`).
- Range deletes over two clustering columns (`delete_test`, 4); `GROUP BY` without paging and
  time ranges (3); default TTLs (`insert_test`, `update_test`, 3); index edge cases (5); prepared
  statement warnings (2); and single tests in `user_types_test`, `json_test`, `tuple_type_test`,
  `keywords_test` and `cql_vector_test`.

### Native protocol

From the driver suite:
- **Result paging** (`TODO.md`): `test_fetch_size`, `test_paging_state`,
  `test_paging_callbacks`, `test_execute_concurrent_paged_result`. See
  [multiple shards](#multiple-shards) for the paging-state format.
- **Client warnings** (batch-size warning; `test_client_warnings`, 2).
- **v5 `result_metadata_id`** and prepared-statement invalidation on `ALTER`/`DROP`
  (`PreparedStatementInvalidationTest`, 4; `test_prepared_metadata_generation`).
- Prepare-time rejection of a missing primary key column and of too many bind values (3), and
  preparing a BATCH (2).
- `test_protocol_v5_uses_flag_int`. A v6-beta request (`test_valid_protocol_version_beta…`)
  should downgrade cleanly instead of returning a ProtocolError.

Tracing records a session row and two events (`Executing statement`, `Request complete`) per
traced request; there are no per-step events from the planner or storage.

### Types and literals

From the driver suite: long collection literals (`test_can_insert_collection_datatypes`
fails to parse), nested tuples and tuples of varying length, vector round trips of integers,
dates and nested vectors (3), and `DynamicCompositeType`/`CompositeType` columns (2).

---

## Redesigns and new subsystems

### Redesigns

Described in [`cql-conformance-plan.md`](cql-conformance-plan.md).

| Redesign | Tests it closes |
|----------|-----------------|
| [Message spec](cql-conformance-plan.md#message-spec) | v5 metadata id and flags, unless fixed by hand first |
| [Structured errors](cql-conformance-plan.md#structured-errors) | None today: each message is matched by hand, which the class-wide fix would replace |

### User-defined functions and aggregates

63 conformance tests (`uf_*`, `aggregation_test`, and the tests elsewhere that create a
function), 16 driver metadata tests.
- `CREATE/DROP FUNCTION|AGGREGATE` and `CREATE OR REPLACE`.
- `system_schema.functions` and `aggregates`.
- Overload resolution against the built-in functions.
- A sandboxed language runtime. ScyllaDB uses Lua and WASM; most upstream bodies are
  `LANGUAGE java` and stay xfail on ScyllaDB, as they would here.

### Roles and permissions

`auth/*` and `role_syntax_test`: 9 fail, plus the 25 setup errors of `uf_auth_test`, which also
needs user-defined functions.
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

| Feature | Skipped tests | How they are skipped |
|---------|---------------|----------------------|
| [Materialized views](#materialized-views) | 123 conformance, 11 driver | `view_*` files and the two other tests that create a view in the conformance skiplist; `MaterializedView*`, `test_refresh_metadata_for_mv` and `test_table_extensions` in the driver skiplist |
| [Vector search](#vector-search) | 66 conformance | Search tests in `vector_*_test` and `vector_fcts_test` in the conformance skiplist. `vector` type tests still run. |
| [Cassandra 6 features](#cassandra-6-features) | 225 conformance | `conftest.py` skips every test that requests upstream's `new_to_cassandra_6` fixture |

### Materialized views

`CREATE/ALTER/DROP MATERIALIZED VIEW`, view build, `system_schema.views`, and
`view_build_status` for drivers. On one shard the view write can go in the base row's
transaction. Route it through a mutation path that can later target another shard (see
[Multiple shards](#multiple-shards)), so the feature survives the move to multiple shards
unchanged. The porting shim also lacks `nodetool.no_autocompaction_context` (1 test).

### Vector search

An ANN index (`CREATE CUSTOM INDEX … USING 'StorageAttachedIndex'`), `ORDER BY v ANN OF …`, and
the `similarity_*` functions.

### Cassandra 6 features

Constraints (128), `CREATE TABLE LIKE` (35), `format_bytes`/`format_time` (30), comments and
security labels (26), `length` functions (3), `LIST SUPERUSERS` (2). The skip applies whatever
`system.local.release_version` reports; with the skip and the version gate removed, 222 xfail
and 1 passes. ScyllaDB lacks them too. They are local features; supporting them starts with
deciding to advertise a 6.x `release_version`.

## Deliberate divergences

- The parser accepts some shapes Cassandra rejects with `SyntaxException` (`testDoubleWith` × 2,
  skiplisted) where rejecting them would need bespoke logic.
- A stored key, and each secondary-index entry, is capped at about a tenth of a page (386 bytes
  on 4 KiB pages), so that every B-tree node holds the keys a split needs. A longer key is
  rejected with Cassandra's "Key length of N is longer than maximum of M" (or "Cannot index
  value of size N" for an index entry), where Cassandra allows 64 KiB
  (`testsingleValueClustering`). Lifting it needs keys that overflow onto their own pages.
- An empty value of a non-text type (`blobAsInt(0x)`) is rejected in a primary key column, which
  Cassandra allows in a clustering column or a composite partition key: keys are encoded per
  component with no empty form. As a regular column it is stored and returned as in Cassandra.
- A non-frozen UDT is one cell, not one per field. `SET v.a = …` and `DELETE v.a` rewrite the
  whole value, so a field write carries the timestamp of the latest write to any field; with
  client timestamps an older field write can replace a newer one.
- Key values are capped at 64 KiB, as in Cassandra. Collection elements are not: Cassandra
  rejects map keys and set elements over 64 KiB only in unprepared statements, and never limits
  list elements or bind values (scylladb/scylladb#7745), so matching it exactly is not worth it.

## Harness gaps

These fail tests without saying anything about the server.
- The driver suite runs one server without credentials, so the 11 `test_authentication*` tests
  that expect `PasswordAuthenticator` to reject bad credentials cannot pass. Needs a second
  server configured with credentials.
- `createFunctionOverload` is missing from the porting shim (3 tests, UDFs).
- `test_trace_cl` expects consistency `THREE` to be unavailable, which needs
  [multiple nodes](#multiple-nodes).
