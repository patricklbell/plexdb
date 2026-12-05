# Guarantees

**Descriptive, not prescriptive.** This file records what the current code provides to clients.
It is not a requirement: a change may weaken or drop a guarantee. When it does, edit this file in
the same commit. Do not reject or constrain a change, or add code, only to preserve something
listed here.

Each guarantee is kept simple enough for a client to rely on. Where the code provides more under
extra conditions, only the simpler, weaker statement is given.

## Configurations

| Id      | Server                              | Storage                                    |
|---------|-------------------------------------|--------------------------------------------|
| `CQL`   | `plexdb_cql_server` (default)       | db file + WAL                              |
| `CQL-W` | `plexdb_cql_server --no-wal`        | db file only                               |
| `KV`    | RESP server `--in-memory`           | process memory (the only implemented mode) |

## Assumptions

- A1. Only plexdb opens its files (`<db>`, `<db>.wal`, `<db>.wal2`). A second server on the
  same `<db>` refuses to start (it is locked), but other programs are not stopped.
- A2. A completed `fdatasync` means the written data survives power loss, and synced data is
  never altered afterwards except as covered by G6.
- A3. The directory containing `<db>` already exists durably. The server syncs it after creating
  its files, but not its ancestors.

## Model

- A request `s` (a CQL statement or a RESP command) is received at time `inv(s)` and answered at
  time `resp(s)`. `ok(s)` holds if the response is not an error.
- The writes that change the database (DML, DDL, mutating commands) have a commit order
  `1, 2, …`. `S_n` is the state after commits `1..n`.

## Guarantees

| Id | Guarantee | Holds in |
|----|-----------|----------|
| G1 | **Strict serializability.** There is a total order `<` over all requests, DDL included, in which each request takes effect atomically, and `resp(a) < inv(b) ⇒ a < b`. Every request reads one `S_n` across all tables, partitions and keys, and uses the schema of that `S_n`. | all |
| G2 | **Durability.** If `ok(w)` and the crash comes after `resp(w)`, the recovered state includes `w`. | `CQL`, `CQL-W` |
| G3 | **Crash atomicity.** Recovery produces some `S_n` (a prefix of the commit order), so no request survives a crash in part. | `CQL` |
| G4 | **Failed requests.** If `¬ok(w)`, `w` has no effect. A request that gets no response (lost connection, crash) takes effect entirely or not at all. | all |
| G5 | **Connection order.** A connection's requests take effect in the order they were sent, and are answered in that order, pipelined or not. | `KV` |
| G6 | **WAL corruption detection.** If a WAL record that was already synced is damaged, the server refuses to start rather than drop committed requests. An unsynced torn tail is discarded. | `CQL` |
| G7 | **Fail-stop on I/O errors.** A failed file read, write or sync aborts the process before any request that depends on it is answered. | `CQL`, `CQL-W` |

## Not guaranteed

Each item is a property a client might assume that the code does not provide.

- Liveness: there are no timeouts, and an I/O error ends the process (G7).
- On `CQL` and `CQL-W`: order among requests in flight at the same time, including pipelined
  requests on one connection. Only `resp < inv` orders them.
- Time-consistent snapshots: TTL expiry and `WRITETIME` use the wall clock when the statement
  runs, so expiry can change what a SELECT returns from its `S_n`.
- Detection of damage to the db file. Only the WAL is checksummed; storage that checksums its
  blocks (e.g. btrfs or ZFS) provides this for the db file.
- Opening a database written by a build with another storage or WAL format. It is refused, not
  converted.
- Conditional writes (`IF`, `IF NOT EXISTS`) and `USING TIMESTAMP`. Both are rejected, and
  conflicting writes resolve by commit order.
- Any data surviving a `KV` process exit.
- Replication, or anything across more than one process.
