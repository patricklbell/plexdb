# Architecture and style issues

Known structural problems: the places where simple changes touch many sites, where state has
collected in one struct, or where the code no longer meets `AGENTS.md`. Each entry says what is
wrong, where, and the direction of the fix. Delete an entry once it is fixed.

## Pager

### `Pager` holds every pager concern
`core/pager/pager.cppm` `struct Pager` has ~40 fields covering file I/O, the writer lock, the
reader registry, version retention (retired versions, reader tickets), group-commit batching, the
checkpoint, the page cache, the WAL segments and eight waiter queues. Every pager change edits
this struct.

Split into per-concern structs passed explicitly: page cache / version store, reader registry,
writer lock, commit pipeline (open batch, flusher, durable waiters), checkpoint, WAL.

### Does an exclusive write still need to drain readers?
`WriteKind::Exclusive` (DDL) keeps the writer lock until its schema version is published
(`commit_and_hold`, then `release`), waits for every reader to finish, and holds new ones back.
Readers stall on DDL, fsync included. The drain is what makes a reader's pinned schema match its
snapshot: `SchemaVersions` holds only the current version. To let readers run through DDL, tag
each published version with its commit seq and have a reader pin the newest version at or below
its snapshot, as pages do (`version_at`); then the drain can go.

### Page accesses take an untyped handle
`ReadTx` and `WriteTx` are separate types, but both hand page accesses the same `Tx`, so `rwpage`
on a read transaction's handle is an assert rather than a type error.

## CQL engine

The engine is split by statement kind: `engine.cpp` classifies each statement by storage access
and opens its transaction, then dispatches to `select`, `mutation`, `ddl` or `execute_use`.
Results are a tagged union (`result.cppm`); a SELECT streams its rows to the request's `RowSink`.

### Prepared statements are re-parsed on every execute
`execute(…, prepared_id, …)` (`engine.cpp`) re-parses the query string, re-qualifies it and
substitutes the bound values into the tree on every execution. The prepared cache stores only the
query text and bind specs. Caching a bound plan is part of R1 in `cql-conformance-plan.md`.

### Row decoding suspends per column
`ColumnIterator` (`it.cpp`) `co_await`s `io::read_column_value` for each column, so decoding a
row resumes the coroutine once per column even when the row's pages are already resident. Decode
a whole row from its pinned pages once the pager's page access API settles.

### `mutation.cpp` holds collection patching and read-modify-write together
`mutation.cpp` (~1,600 lines) is the largest unit: USING parameters, collection patch
application, read-modify-write of a row, and the four statement functions. Collection patching
(`apply_collection_patch`, `apply_merged_{map,set}_patches`) is independent of storage and can
move to its own unit with direct tests.

### ALTER KEYSPACE does not persist
`execute_ddl(…, const AlterKeyspace&)` (`ddl.cpp`) validates the options, logs and returns
success without changing anything. `schema::alter_keyspace` (`schema.cpp`) writes the new
options but has no caller, so `system_schema.keyspaces` keeps the old replication settings.

### No direct tests for the planner or mutations
`engine.select.test.cpp` tests the SELECT pipeline through a collecting sink. `planner.cpp`, and
INSERT/UPDATE/DELETE beyond what a SELECT can observe, are still tested only through the native
protocol (`cql/native/*.test.cpp`).

## CQL native

### Keyspace strings outlive their owner by hand
`ConnectionState::retired_keyspaces` (`connection.cppm`) keeps replaced keyspaces alive because
in-flight requests hold `String8` views of the connection's keyspace. Copy the keyspace into each
request at dispatch and delete the retired list.

### Manual connection lifetime
`ConnectionState` is reference-counted by hand (`refs`, `retain`/`release`, `RequestHold`,
`ConnectionHold`, plus the schema-change subscriber list). Revisit once requests own what they
read from the connection (above); the remaining shared state may fit a single owner.

### Every envelope is copied twice
`connection_loop` copies each v4 envelope out of the read buffer (`env`), then
`dispatch_envelope` copies it again (`copy`) for the request task. Hand the first copy to the
request.

### Copy-pasted module imports
The units from the native split (`connection`, `decode`, `encode`, `framing`, `protocol`,
`native`) each import the same ~25 modules, including `btree`, `lz4`, `xxhash` and the parsers
where they are unused. Trim each to what it uses so module dependencies show the real layering.

## Process

### Broken and no-op commits on `master`
- `93eea27` ("WIP … does not build") is in master's first-parent history, which breaks bisect.
- `d2f19a1` and `61ca911` merge superseded branches with empty diffs, only to keep them as a
  record.
- `3190f4f` duplicates `8baed59`.

Squash or drop WIP and superseded branches before merging instead of merging them for the record.

### Format failures reach CI
The latest `master` push (`951b398`) failed the format check, and `4bc9bd7` was a follow-up
clang-format fix after a merge. Run `clang-format-19 --dry-run --Werror` before pushing
(a pre-push hook, or the same `find … | xargs` command as `.github/workflows/test.yml`).

### Plans outlive their implementation
Plans in `docs/` stayed after landing and accumulated "status" and "this session" narrative.
When a plan lands, delete it, or reduce it to what is still open.
