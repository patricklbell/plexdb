# Preparing for thread-per-shard

plexdb will run one thread per shard, routing each request to the thread (later, the node) that
owns its partition. This plan gets the codebase there in phases that each ship on their own.
Every phase keeps today's behaviour with one shard. Threads only appear in phase 5. By then,
routing, scatter-gather and per-shard storage have already been tested on a single thread.

`partitioning-plan.md` describes the end state. This plan is the path to it, and it revises a
few of that plan's choices (§2).

## 1. Where we are

**Already shard-shaped**
- **Engine per shard:** one writer at a time, readers that never block it (`Tx` handles), and
  group commit.
- **Per-concern state:** `engine::Database` (a pager and the schema versions committed in it,
  which requests pin) and `prepared::PreparedCache`, owned by the protocol layer.
- **Request concurrency:** a connection runs many requests at once, and responses go back out
  of order by stream id.
- **Token order:** the partition B-tree is ordered by the Cassandra Murmur3 token
  (`cql/engine/storage/token.cpp`), so a token range is one range walk.
- **Prepared metadata:** PREPARED results carry partition-key indexes, so drivers can compute
  tokens.
- **Threads:** process statics and the plugin registry are thread-safe; two complete databases
  run on two threads under ThreadSanitizer in CI.

**Still single-instance**
- `cql/entry/main.cpp` builds one `Pager`, one `os::Poll` and one file ring, driven on the main
  thread.
- `core/shard/token.cppm` (xxhash64) and `spsc.cppm` are not called anywhere; that token does
  not match the engine's Murmur3 token (D1).

## 2. Decisions to make first

**D1. Token: Cassandra Murmur3 (the existing `cql::token`).**
- Delete the xxhash64 token in `core/shard/token.cppm` and route on `S64` Murmur3 tokens.
- Token-aware drivers then already send requests to the right node.
- The token also fixes on-disk placement, so this decision cannot be changed later.

**D2. Token → shard: ScyllaDB's `biased-token-round-robin`.**
- The formula, from ScyllaDB's `docs/dev/protocol-extensions.md`:
  `shard = (((u64)(token + 2^63) << ignore_msb) * nr_shards) >> 64`, using a 128-bit multiply
  (ScyllaDB's default `ignore_msb` is 12).
- Each shard owns many small, interleaved token ranges rather than one contiguous block. One
  B-tree per shard simply holds that union.
- Matching ScyllaDB exactly means stock ScyllaDB drivers route to the right *thread* (D6).
- This replaces the plan's contiguous `token / (2^64 / N)` split.

**D3. Storage: one pager file and one WAL per shard.**
- Layout: `<db>/shard-NNN.db` and `.wal`, plus a `node` metadata file recording the shard
  count and the sharding parameters.
- A shard's group commit, checkpoint and recovery stay independent.
- Changing the shard count is an offline tool at first. It rewrites by token range, which is
  cheap because the trees are token-ordered.
- Cost: at low load each shard's fsync batches are smaller. Measure before considering a
  shared WAL.

**D4. Schema inside one process: an immutable, versioned snapshot plus a barrier, not Raft.**
- Shard 0 coordinates DDL. It builds a new immutable `SchemaVersion`, then publishes it to every
  shard at a barrier.
- Requests pin the version they started with.
- Raft is only needed to agree on schema across nodes. This replaces the intra-process Raft in
  `partitioning-plan.md`.
- The schema is persisted in shard 0's file (its system keyspace pages).

**D5. Prepared statements: one node-wide registry.**
- Drivers prepare on one connection and execute on any, so an id must work on every shard.
- Entries are immutable, keyed by query hash plus keyspace, and tied to a schema version.
  A schema change makes them stale; the client re-prepares as it does today.

**D6. How connections land on shards.**
- The main port (9042) is one `SO_REUSEPORT` listener per shard, so the kernel spreads
  connections across shards.
- A shard-aware port (default 19042) puts each connection on shard
  `client_port % nr_shards`.
- SUPPORTED advertises `SCYLLA_SHARD`, `SCYLLA_NR_SHARDS`, `SCYLLA_PARTITIONER`,
  `SCYLLA_SHARDING_ALGORITHM`, `SCYLLA_SHARDING_IGNORE_MSB` and `SCYLLA_SHARD_AWARE_PORT`.
- ScyllaDB drivers then open one connection per shard, and most requests never need
  forwarding.

**D7. Memory: split per shard.**
- Page cache pages and io_uring locked-memory budgets are divided by the shard count.
- The mlock limit is per process, so today's ring budget would be over-committed N times.

## 3. Phases

| Phase | Threads? | Outcome | Size |
|---|---|---|---|
| 1 | no | No shared mutable globals; split node-wide from per-shard state | done |
| 2 | no | Immutable schema versions; node-wide prepared registry | done |
| 3 | no | Routing seam and scatter-gather, tested with K logical shards on one thread | L |
| 4 | no | One event loop, pager and WAL per shard; storage layout | M |
| 5 | **yes** | Shard threads, mailboxes, cross-shard DDL and events | L |
| 6 | yes | Shard-aware protocol (D6) | S |

### Phase 3: routing seam (the de-risking step)

- **Unify the token** (D1). Add the D2 shard function with tests against ScyllaDB's published
  examples.
- **Classify each request at dispatch.**
  - *Single-partition:* INSERT/UPDATE/DELETE, SELECT with the full partition key, LWT. These
    route to one shard. An LWT is serialised by that shard's single writer, which is all
    Paxos-per-partition needs on one node.
  - *Multi-partition:* `pk IN (…)` and BATCH across partitions. These split by shard.
  - *Unrestricted:* scans, aggregates and `token()` ranges. These scatter-gather and merge in
    token order. Paging state carries the token position plus each shard's position.
  - *Node-level:* DDL, `system.*` and virtual tables, USE, PREPARE.
- **One execution path.** Introduce `execute_on(shard, request) -> result` and send every data
  request through it, even with one shard.
  - Results crossing a shard are owned, encoded rows or bytes, never pointers into another
    shard's arena or pages.
- **Logical-shards mode.** `--logical-shards K` runs K `Shard` instances, each with its own
  file, on the single thread.
  - "Forwarding" becomes a coroutine call that stands in for a mailbox hop.
  - This tests routing, scatter-gather, paging and batches before any concurrency exists.
- **Exit criteria:** with `K = 1, 4, 7`, conformance mustpass and the driver suite pass, and
  results equal `K = 1` (row order where the query defines one).

### Phase 4: per-shard event loop and storage

- **Event loop per shard.** Each shard gets its own `os::Poll`, file ring and network ring.
  Signals are handled on the main thread only, which then tells shards to stop.
- **Storage.**
  - Create the D3 directory layout, plus a `node` metadata file that refuses to start on a
    mismatched shard count.
  - Each shard runs its own WAL recovery. A migration tool converts today's single-file
    database.
- **Memory split** per D7.
- **Exit criteria:** logical-shards mode runs with per-shard loops (still one thread, loops
  driven in turn); crash-recovery tests pass per shard.

### Phase 5: threads

- **Mailboxes.**
  - `core/shard/spsc.cppm` queues, one per ordered shard pair.
  - A per-shard eventfd is written only when a queue goes from empty to non-empty, so idle
    shards sleep in `poll`.
- **Forwarding.** The connection's request coroutine suspends on a reply slot; the owning
  shard runs the request and posts an owned result back.
  - Backpressure comes from bounded queues plus the existing per-connection in-flight limit.
- **Cross-shard work.**
  - The DDL barrier (D4).
  - Schema-change events fan out to every shard's registered connections.
  - Shutdown drains in-flight forwards before closing pagers.
- **Exit criteria:**
  - N threads pass conformance and the driver suite.
  - TSan is clean under a concurrent load test.
  - cassandra-stress scaling is measured for 1/2/4/8 shards, on tmpfs and on disk.

### Phase 6: shard-aware protocol

- **Protocol.** Add the SUPPORTED keys and the shard-aware port (D6).
  `SCYLLA_LWT_ADD_METADATA_MARK` lets drivers route LWT to the owner.
- **Exit criteria:** with a ScyllaDB driver, the forwarded-request counter stays near zero
  under stress.

## 4. Risks and open questions

- **Multi-shard BATCH atomicity.**
  - Each shard's part is atomic, but the batch as a whole is not.
  - Cassandra's logged batches give eventual all-or-nothing through a batchlog. Until plexdb
    has one, document the gap or reject multi-shard logged batches.
- **Hot partitions** are limited to one core, and nothing rebalances them.
- **Scans across shards** see no common snapshot. Cassandra doesn't guarantee one either, so
  this is acceptable, but tests must not assume it.
- **Group commit at low load.** Batches shrink per shard (D3); measure in phase 5.
- **Changing the shard count** is offline until a range-move tool exists. Per D2, ranges are
  interleaved, so a count change moves data in every shard.
- **Plugin consumers** that block (gRPC export) must not run on shard threads. Give them a
  queue to an exporter thread.
- **Testing strategy.** Logical-shards mode (phase 3) is the main way to test correctness;
  threads add only concurrency bugs, which is what TSan and the load test cover.
