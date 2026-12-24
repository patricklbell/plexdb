## CQL conformance status

Snapshot of **2026-12-24**: plexdb against the pinned refs of both suites, with
[deferred features](#deferred-features) and [multiple nodes](#multiple-nodes) skipped.

| Suite | Upstream ref | Collected | Pass | Fail + error | Skip | xfail / xpass | Crashes |
|-------|--------------|----------:|-----:|-------------:|-----:|--------------:|--------:|
| Conformance (`tools/cql/conformance_tests`, ScyllaDB `test/cqlpy/cassandra_tests`) | scylladb `02c631f` | 1,634 | **762** | 0 + 0 | 702 | 109 / 61 | 0 |
| Driver (`tools/cql/driver_tests`, python-driver `tests/integration/standard`) | apache/cassandra-python-driver `02c5f8b` | 397 | **246** | 0 + 0 | 103 + 48 deselected | — | 0 |

Reproduce with `bash tools/cql/conformance_tests/run.sh -b <server>` and
`bash tools/cql/driver_tests/run_python_driver.sh -b <server>`. The driver harness runs
`test_authentication.py` in a second pass against a server started with `--auth-file`, and the
tests in [harness gaps](#harness-gaps) in passes of their own; the pass counts above include
both. Both are pinned to the refs above,
and each `mustpass.txt` is the passing set of these runs. The xpasses (features ScyllaDB lacks,
such as `ALTER ... IF [NOT] EXISTS` and `DISTINCT` over static columns) are in the mustpass list
like any other pass.

## Overview

This page lists the work left to do. No test fails in either suite: the tests of
[deferred features](#deferred-features), [multiple nodes](#multiple-nodes) and
[deliberate divergences](#deliberate-divergences) are skipped, each for the reason its section of
`tools/cql/conformance_tests/skiplist.txt` or `tools/cql/driver_tests/skiplist.txt` gives. The
open work on the current architecture is the tests both ScyllaDB and plexdb fail, which the
conformance suite marks xfail.

Counts are the tests each area keeps from passing, as xfails or skips. The tests of
[deferred features](#deferred-features) are not counted here.

| Area | Needs | Conformance | Driver |
|------|-------|------------:|-------:|
| [Expected failures](#expected-failures) | Fix now | ~110 xfail | — |
| [Native protocol](#native-protocol) | Fix now | — | 1 skipped |
| [Multiple nodes](#multiple-nodes) | Distributed database | — | 16 skipped |

---

## Fixes on the current architecture

### Expected failures

Tests ScyllaDB also fails are marked xfail upstream, so they do not count as failures, but each
one is Cassandra behaviour plexdb lacks:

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
- **Roles** (`create_and_alter_role_test`, 2; `grant_and_revoke_test`, 1): `HASHED PASSWORD`
  takes only plexdb's own PBKDF2 hashes, not Cassandra's bcrypt, and `GRANT`/`REVOKE` that change
  nothing return no client warning.
- `ALTER TABLE` type compatibility and compression options (`alter_test`, 6;
  `testCreateTableWithCompression`, `testInvalidCompactionOptions`).
- Range deletes over two clustering columns (`delete_test`, 4); `GROUP BY` without paging and
  time ranges (3); default TTLs (`insert_test`, `update_test`, 3); index edge cases (5); prepared
  statement warnings (2); and single tests in `user_types_test`, `json_test`, `tuple_type_test`,
  `keywords_test` and `cql_vector_test`.

### Native protocol

- **Request timeouts** (`TODO.md`). No request ever times out, so a client never sees ReadTimeout
  or WriteTimeout. `test_no_connection_refused_on_timeout` checks that the driver keeps its
  connection when requests time out, and asserts that at least one of 2,000 concurrent
  conditional writes to one row does. In Cassandra they contend through Paxos across three
  replicas; plexdb serialises them on one node and completes them all. The test is skipped: it
  would pass only with request timeouts and a load that exceeds them.

Tracing records a session row and two events (`Executing statement`, `Request complete`) per
traced request; there are no per-step events from the planner or storage.

---

## Redesigns and new subsystems

### Redesigns

Described in [`cql-conformance-plan.md`](cql-conformance-plan.md).

| Redesign | Tests it closes |
|----------|-----------------|
| [Message spec](cql-conformance-plan.md#message-spec) | None today: the v5 metadata id and flags are fixed by hand |
| [Structured errors](cql-conformance-plan.md#structured-errors) | None today: each message is matched by hand, which the class-wide fix would replace |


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

The driver tests that need more than one host are skipped (16, under "more than one node" in
the driver skiplist):
- `test_authentication_misconfiguration`, `SingleInterfaceTest` and `CustomClusterTests` start
  clusters of their own.
- `test_can_connect_with_{plain,ssl}auth` count one connection per node of three;
  `test_clone_shared_lbp`, `HostFilterPolicyTests::test_predicate_changes`,
  `test_get_control_connection_host` and `test_control_connection_port_discovery` need other
  hosts to move to or filter.
- `test_replicas_are_queried`, `test_token_map`, `test_prepare_on_all_hosts`,
  `test_prepare_batch_statement*` and `test_reprepare_after_host_is_down` address each of three
  nodes.
- `test_trace_cl` expects consistency `THREE` to be unavailable.

Beyond those, Cassandra and ScyllaDB parity needs:
- **Replication and consistency:** replication factor and real `SimpleStrategy`/
  `NetworkTopologyStrategy` placement; per-request consistency levels (accepted and ignored
  today); read repair, anti-entropy repair, hinted handoff.
- **Paxos per partition** for LWT, with `SERIAL`/`LOCAL_SERIAL`.
- **Topology metadata:** populated `system.peers`/`peers_v2`; `TOPOLOGY_CHANGE` and
  `STATUS_CHANGE` events (accepted, never fired); tokens per node. `system.local` reports the
  address given by `--listen-address`.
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
| [Materialized views](#materialized-views) | 123 conformance, 11 driver | `view_*` files and the two other tests that create a view in the conformance skiplist; `MaterializedView*`, `test_refresh_metadata_for_mv` and `test_table_extensions` in the driver skiplist |
| [User-defined functions and aggregates](#user-defined-functions-and-aggregates) | 112 conformance, 16 driver | `uf_*` files and the tests that create or drop functions or aggregates in both skiplists |
| [Vector search](#vector-search) | 66 conformance | Search tests in `vector_*_test` and `vector_fcts_test` in the conformance skiplist. `vector` type tests still run. |
| [Cassandra 6 features](#cassandra-6-features) | 225 conformance | `conftest.py` skips every test that requests upstream's `new_to_cassandra_6` fixture |
| [Custom types](#custom-types) | 2 driver | `test_can_read_composite_type` and `test_dct_alias` in the driver skiplist |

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

`uf_auth_test` (25 tests) is skipped with them, although the roles and grants it sets up work.

### Vector search

`CREATE CUSTOM INDEX`, `CREATE INDEX … USING '…'`, `ORDER BY v ANN OF …` and calls to
`similarity_*` fail with `InvalidRequest`. Supporting them needs an ANN index
(`StorageAttachedIndex`), ANN ordering, and the `similarity_*` functions.

### Custom types

A column or field type given as a quoted class name, such as
`'org.apache.cassandra.db.marshal.CompositeType(AsciiType, Int32Type)'`, fails `CREATE` and
`ALTER` with `InvalidRequest`. In Cassandra the class name is a Java class (an `AbstractType`)
that Cassandra loads to validate, order and print the column's values, and Cassandra's
documentation keeps custom types only for backward compatibility and discourages them. plexdb
runs no Java, so it could only accept the classes it reimplements. The two driver tests need
`CompositeType` and `DynamicCompositeType`, which would each need their literal syntax
(`'abc:123'`), their ordering, a stored class name per column, and the class name in result
metadata and `system_schema.columns`.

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
  (`testsingleValueClustering`, skiplisted). Lifting it needs keys that overflow onto their own pages.
- An empty value of a non-text type (`blobAsInt(0x)`) is rejected in a primary key column, which
  Cassandra allows in a clustering column or a composite partition key: keys are encoded per
  component with no empty form. As a regular column it is stored and returned as in Cassandra.
- A non-frozen UDT is one cell, not one per field. `SET v.a = …` and `DELETE v.a` rewrite the
  whole value, so a field write carries the timestamp of the latest write to any field; with
  client timestamps an older field write can replace a newer one.
- Protocol versions v3 to v5 only, as in ScyllaDB. v6 is a beta without a final specification;
  a v6 request gets the ProtocolError drivers downgrade from. The two tests that connect at v6
  explicitly (`test_prepared_metadata_generation`,
  `test_valid_protocol_version_beta_options_connect`) are skipped.
- Key values are capped at 64 KiB, as in Cassandra. Collection elements are not: Cassandra
  rejects map keys and set elements over 64 KiB only in unprepared statements, and never limits
  list elements or bind values (scylladb/scylladb#7745), so matching it exactly is not worth it.

## Harness gaps

Upstream runs the driver suite against three nodes. Tests that leave the driver without a
connection to one host pass there, because the session's next requests go to another host while
it reconnects (after 1 s at first). Against one host they fail instead, so the harness runs each
such test in a pytest process of its own (`ISOLATED_TESTS` in `run_python_driver.sh`):
- `test_row_error_message` reads a timestamp past year 9999, which the driver cannot decode. The
  driver marks a connection defunct whenever it fails to decode a response, and the test passes
  when it sees that failure.
