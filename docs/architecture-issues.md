# Architecture and style issues

Known structural problems: the places where simple changes touch many sites, where state has
collected in one struct, or where the code no longer meets `AGENTS.md`. Each entry says what is
wrong, where, and the direction of the fix. Delete an entry once it is fixed.

## CQL engine

### Statements are re-parsed on every EXECUTE
`prepared::reparse` parses the stored query text again for each EXECUTE and BATCH child, and
the engine plans it again. Store a bound plan in `PreparedStatement` instead (R1 in
`cql-conformance-plan.md`).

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
