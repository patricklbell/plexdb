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

### Hand-written move constructor and assignment drift
`Pager::Pager(Pager&&)` and `operator=` (`core/pager/pager.cpp`) list fields by hand and already
skip about half of them: `tx_hold_lock_until_durable`, `tx_base_seq`, `exclusive_writer`,
`reader_ticket`, `retired`, `checkpoint_state` (including `checkpointed_seq`),
`wal_reads_in_flight`, the waiter queues, and more. Asserts cover only readers, flushes and a
running checkpoint. A pager moved after use silently loses state.

The moves exist only so `cql/entry/main.cpp` and `core/test/pager_test_helpers.test.cppm` can
assign a constructed `Pager`. Construct in place and delete both, or make them fall out of the
per-concern split above.

### Two commit paths
`commit_transaction` has a no-WAL path (`commit_no_wal`, synchronous write + fsync, publish
without a batch) beside the group-commit path, and `wal_enabled` branches appear in recovery,
commit and checkpoint. Each pager feature is written and tested twice. Decide whether the no-WAL
mode is still needed outside tests.

### The writer escape hatch
`pager::writer(pager)` (generation 0) names "whichever write transaction is active" and bypasses
the stale-handle check. It remains in `btree.paged.cppm`, `blob.paged.cpp`, and eight times in
`cql/engine/engine.cpp` (`rmw_row`, `backfill_index`, `compact_after_column_drop`,
`read_old_row_for_reindex`, …) where the statement's `Tx` is in scope. Pass the request's `Tx`
and delete `writer()`.

### Does an exclusive write still need to drain readers?
`TxMode::ExclusiveWrite` (DDL) keeps the writer lock until its schema version is published
(`commit_and_hold`, then `release`), waits for every reader to finish, and holds new ones back.
Readers stall on DDL, fsync included. The drain is what makes a reader's pinned schema match its
snapshot: `SchemaVersions` holds only the current version. To let readers run through DDL, tag
each published version with its commit seq and have a reader pin the newest version at or below
its snapshot, as pages do (`version_at`); then the drain can go.

### `Transaction` branches on mode everywhere
`pager::Transaction` is one RAII type for reads and writes, with `mode` checked in `begin`,
`commit`, `rollback` and the destructor. Separate read and write transaction types would remove
the branches and make `rwpage` on a read transaction a type error instead of an assert.

## Coroutines

### No shared wait primitive
`wait_on` / `wake_all` are copied verbatim in `core/pager/pager.cpp` and
`cql/native/native.cpp`. `cql/native` also hand-rolls a FIFO mutex (`WriteLock`), and
`core/aio/aio.cpp` builds eight waiter queues inline with `coroutine::Awaitable`. Add
`coroutine::WaitQueue` (wait / wake one / wake all) and a `coroutine::Mutex` to
`core/coroutine` and use them everywhere.

### "At most one task" ownership
Background tasks owned by a struct (`Pager::flusher`, `CheckpointState::task`) must be reaped
from outside their own frame (`AGENTS.md`), so `destroy` polls `done()` and forces a completion
with a dummy `file_sync`. A small owned-background-task type (start, `done`, wait-for-done) would
replace the per-owner bookkeeping.

## CQL engine

### `engine.cpp` is ~5,000 lines; `execute_inside_transaction` is ~1,270
`cql/engine/engine.cpp` grew from ~1,300 lines (June) to ~5,000. `execute_inside_transaction` is
one `visit` lambda with an `if constexpr` arm per statement. Split into one function per
statement kind (DDL, DML, SELECT in separate units). The plan-tree redesign (R1 in
`cql-conformance-plan.md`) is the full fix.

### Parameter clumps in the SELECT executors
`execute_select_index`, `execute_select_pk_in{,_ordered}`, `execute_select_with_meta` and
`execute_select_aggregate` take the same 8–10 parameters (table, keyspace name, table name, plan,
column indices, aliases, limit, context). Replacing `Engine&` with `Tx` touched ~100 call sites
because of this. Bundle them into one `SelectRequest`.

### DDL is classified by exclusion
`execute` (`engine.cpp`) treats a statement as DDL when it is *not* one of
Select/Insert/Update/Delete/Batch/UseKeyspace. A new DML statement silently takes the exclusive
DDL path. Classify positively (a trait per statement type, or a compile error for unclassified
types).

### `ExecutionResult` is every result kind at once
`engine.cppm` `struct ExecutionResult` flattens status, message storage, schema-change target,
row range, virtual rows, resolved table, projection indices and aliases, filter predicates and
context, a schema pin and an open read transaction. Every result pays for every field and every
consumer must know which fields go with which `kind`. Make it a tagged union of result kinds; the
open transaction and schema pin belong to the request that streams the rows.

### ALTER KEYSPACE does not persist
The `AlterKeyspace` arm in `execute_inside_transaction` validates the options, logs and returns
success without changing anything. `schema::alter_keyspace` (`schema.cpp`) writes the new
options but has no caller, so `system_schema.keyspaces` keeps the old replication settings.

### No direct tests for the engine and planner
`engine.cpp` and `planner.cpp` are tested only through the native protocol
(`cql/native/*.test.cpp`). Engine-level tests would localise failures and make the R1 rewrite
safer.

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
