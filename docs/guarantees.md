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
| `CQL`   | `plexdb_cql_server`                 | db file + WAL                              |
| `KV`    | RESP server `--in-memory`           | process memory (the only implemented mode) |

## Assumptions

- A1. Only plexdb opens its files (`<db>`, `<db>.wal1`, `<db>.wal2`). A second server on the
  same `<db>` refuses to start (it is locked), but other programs are not stopped.
- A2. A completed `fsync` or `fdatasync` means the file's contents and size survive power loss, and
  synced data is never altered afterwards except as covered by G6. Nothing is assumed of a write
  or resize before that: a crash may keep it, drop it, reorder it or leave garbage in its place.
  Nor is anything assumed after a failed sync: the file may read as if it had succeeded, and later
  syncs report success, without the data being durable.
- A3. The directory containing `<db>` already exists durably. The server syncs it after creating
  its files and before using them, but not its ancestors.

## Model

- A request `s` (a CQL statement or a RESP command) is received at time `inv(s)` and answered at
  time `resp(s)`. `ok(s)` holds if the response is not an error.
- The writes that change the database (DML, DDL, mutating commands) have a commit order
  `1, 2, …`. `S_n` is the state after commits `1..n`.
- On `CQL`, each cell, row deletion, range deletion and partition deletion carries a write
  timestamp, and a write merges into `S_{n-1}` by last-write-wins: the higher timestamp wins, a
  deletion wins a tie, and a deletion hides everything it covers with an equal or lower
  timestamp. Each element of a non-frozen collection, and each field of a non-frozen user type, is
  a cell of its own. The timestamp is `USING TIMESTAMP`, else the request's protocol default timestamp,
  else the server's clock, which increases with commit order. A counter update instead adds to
  the stored value, and a deletion hides a counter whatever the timestamps.

## Guarantees

| Id | Guarantee | Holds in |
|----|-----------|----------|
| G1 | **Strict serializability.** There is a total order `<` over all requests, DDL included, in which each request takes effect atomically, and `resp(a) < inv(b) ⇒ a < b`. Every request reads one `S_n` across all tables, partitions and keys, and uses the schema and permissions of that `S_n`. | all |
| G2 | **Durability.** If `ok(w)` and the crash comes after `resp(w)`, the recovered state includes `w`. | `CQL` |
| G3 | **Crash atomicity.** Recovery produces some `S_n` (a prefix of the commit order), so no request survives a crash in part. A crash at any point while the database is being created leaves files the next start opens or creates again. | `CQL` |
| G4 | **Failed requests.** If `¬ok(w)`, `w` has no effect. A request that gets no response (lost connection, crash) takes effect entirely or not at all. | all |
| G5 | **Connection order.** A connection's requests take effect in the order they were sent, and are answered in that order, pipelined or not. | `KV` |
| G6 | **WAL corruption detection.** If a WAL record that was already synced is damaged, or a WAL file is missing, empty or another database's, the server refuses to start rather than drop committed requests. An unsynced torn tail is discarded. | `CQL` |
| G7 | **Fail-stop on I/O errors.** A failed file read, write or sync aborts the process before any request that depends on it is answered. | `CQL` |
| G8 | **Conditional writes.** A statement or batch with `IF`, `IF EXISTS` or `IF NOT EXISTS` writes exactly when its conditions hold in the `S_n` it reads, and no commit comes between that read and its write. `[applied]` reports which. | `CQL` |

## Not guaranteed

Each item is a property a client might assume that the code does not provide.

- Liveness: there are no timeouts, and an I/O error ends the process (G7).
- On `CQL`: order among requests in flight at the same time, including pipelined
  requests on one connection. Only `resp < inv` orders them.
- Time-consistent snapshots: TTL expiry and `WRITETIME` use the wall clock when the statement
  runs, so expiry can change what a SELECT returns from its `S_n`.
- Detection of damage to the db file. Only the WAL, and the db file's header and page count, are
  checksummed; storage that checksums its blocks (e.g. btrfs or ZFS) provides this for the db file.
- Opening a database written by a build with another storage or WAL format. It is refused, not
  converted.
- On `CQL`, that a later commit overwrites an earlier one. That holds only between writes that
  both use server timestamps; a client-supplied timestamp can lose to, or hide, writes that
  committed after it.
- On `CQL`, that a list keeps the order its elements were added in. An element's position is the
  server's clock when it was added, so elements appended after a restart sort before older ones if
  the clock was set back in between. `USING TIMESTAMP` does not change the position. Within one
  server process the order holds.
- On `CQL`, that a deleted counter can be used again. Updates to it have no effect until the
  deletion is purged (see `gc_grace_seconds` below).
- On `CQL`, that a deletion keeps hiding late writes with older timestamps forever. Its tombstone
  may be purged once `gc_grace_seconds` have passed, the next time its partition is written.
- On `CQL`, that the pages of a paged SELECT read one `S_n`. Each page is a request of its own
  in G1 and resumes after the last row the previous page returned, so a row written between
  pages is returned only if it comes after that row.
- On `CQL`, that the rows of `system_traces` survive a process exit, or that they stay for long. They
  are kept in memory, for the latest traced requests only.
- On `CQL` without `--auth-file`, `CREATE`, `ALTER` and `DROP ROLE`, `GRANT`, `REVOKE` and `LIST`
  fail as unauthorized: they need a logged-in role.
- On `CQL` with `--auth-file`, that a login takes effect in the order of G1 with an `ALTER` or
  `DROP ROLE` in flight at the same time: the password is checked against the state when the login
  arrived. A role's permissions, unlike its password, are read for every request.
- On `CQL` without `--tls-cert`, that passwords and data are hidden or safe from change on the
  network. With it every client must use TLS 1.2 or later; client certificates are not checked.
- Any data surviving a `KV` process exit.
- Replication, or anything across more than one process.
