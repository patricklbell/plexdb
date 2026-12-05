# Guarantees

**Descriptive, not prescriptive.** This file records what the current code provides to clients.
It is not a requirement: a change may weaken or drop a guarantee. When it does, edit this file in
the same commit. Do not reject or constrain a change, or add code, only to preserve something
listed here.

Each guarantee is kept simple enough for a client to rely on. Where the code provides more under
extra conditions, only the simpler, weaker statement is given.

## Scope and assumptions

- Applies to `plexdb_cql_server` only. The RESP server (`keyvalue`) is in-memory and guarantees
  nothing about durability.
- A1. One server process owns `<db>`, `<db>.wal` and `<db>.wal2`.
- A2. A completed `fdatasync` means the written data survives power loss, and synced data is
  never altered afterwards except as covered by G5.
- A3. The WAL is enabled (the default). With `--no-wal`, G2's prefix clause does not hold.

## Model

- A statement `s` is received at time `inv(s)` and answered at time `resp(s)`. `ok(s)` holds if
  the response is not an error.
- Each statement runs as one pager transaction. Writes (DML and DDL) get a commit order
  `1, 2, …`. `S_n` is the database state after commits `1..n`.

## Guarantees

- **G1. Strict serializability.** There is a total order `<` over all statements in which each
  statement takes effect atomically, and
  `resp(a) < inv(b) ⇒ a < b`.
  In particular, every SELECT reads one `S_n` across all tables and partitions.
- **G2. Durability.** If `ok(w)` and the crash comes after `resp(w)`, then the state after
  recovery includes `w`. Recovery always produces some `S_n` (a prefix of the commit order), so
  no statement survives a crash in part.
- **G3. Failed statements.** If `¬ok(w)`, which of `w`'s mutations take effect is unspecified.
  For example, the children of a BATCH before the failing child may be applied. Whatever does
  take effect is still one step under G1 and G2.
- **G4. Schema.** If `ok(d)` for a DDL statement `d` and `resp(d) < inv(s)`, then `s` runs
  against a schema that includes `d`. G1 does not cover statements that run concurrently with a
  DDL statement.
- **G5. Corruption detection.** If a WAL record that was already synced is damaged, the server
  refuses to start rather than drop committed statements. An unsynced torn tail is discarded.

## Not guaranteed

Each item is a property a client might assume that the code does not provide.

- Liveness: there are no timeouts, and behaviour on I/O errors is unspecified.
- Order among requests in flight at the same time, including pipelined requests on one
  connection. Only `resp < inv` orders them.
- Distinct partition keys stay separate: keys with the same Murmur3 token share one partition.
- Time-consistent snapshots: TTL expiry and `WRITETIME` use the wall clock when the statement
  runs, so expiry can change what a SELECT returns from its `S_n`.
- Detection of damage to the db file. Only the WAL is checksummed.
- Conditional writes (`IF`, `IF NOT EXISTS`) and `USING TIMESTAMP`. Both are rejected, and
  conflicting writes resolve by commit order.
- Replication, or anything across more than one process.
