# Concurrency and Isolation Plan

## Philosophy

plexdb's shared-nothing, per-shard architecture (one shard per core, disjoint token ranges) means **write throughput scales with shard count** — each shard owns its token range independently. Within a shard, a single write lock serializes writers; the cooperative coroutine scheduler ensures within-shard interleavings only occur at explicit `co_await` yield points (I/O operations).

The performance strategy for the early phases has two parts. First, minimize the write lock hold time: private write buffers keep the transaction body lock-free; non-suspending cache reads eliminate yield points on the warm-cache path. Second, amortize the unavoidable I/O cost across concurrent clients: group commit batches multiple transactions' WAL records into one fsync; batched io_uring submission lets NVMe service multiple concurrent reads in parallel. Reads are decoupled from writes via committed-state snapshots, so read and write throughput scale independently.

Rather than picking a single isolation level and baking it in, this plan layers isolation so users can opt into stronger (more expensive) guarantees only where they need them. This mirrors Cassandra/ScyllaDB's approach: default to fast and loosely ordered, expose stronger primitives (LWT, timestamps) as explicit opt-ins.

---

## Isolation taxonomy (Kleppmann terminology)

| Level | Hazards prevented | Cost | plexdb mechanism |
|---|---|---|---|
| Read Uncommitted | — | Free | Not offered |
| Read Committed | Dirty reads | Low | Snapshot read from last committed pager state |
| Snapshot Isolation (SI) | Dirty/non-repeatable reads, read skew | Low–medium | Per-query pager header snapshot |
| Serializable (per shard) | Write skew, phantoms (within shard) | Low* | Serial execution — free with cooperative scheduler |
| Linearizable (per partition) | Stale reads, lost updates across clients | Medium | Per-partition LWT via Paxos |
| Causal consistency | Cross-partition ordering | Low | Lamport timestamps propagated via SPSC queues |
| Serializable (cross-partition) | Full ACID across partitions | High | Stretch goal: 2PC + Paxos |

\* Free because within a shard the scheduler is cooperative and write operations on a partition are sequential once the write lock is held.

---

## Phase 1 — Snapshot reads and group commit (in place)

Within a shard:
- Committed page versions are immutable and tagged with their commit sequence. A read
  transaction takes no lock and reads the snapshot that was durable when it began.
- Before it takes the write lock, a write binds its values and reads the pages it will look at into
  the cache, through a read snapshot. It binds again under the lock if the schema or roles changed or
  another write overtook it.
- Writers run one at a time on private page copies. A writer publishes its versions into the
  open commit batch and releases the lock before any I/O; one WAL write and one fsync make the
  whole batch durable.
- DDL is an exclusive write: readers wait until it is durable, then pin the new immutable
  schema version.
- Requests on one connection run concurrently.

Isolation provided:
- Reads: **Snapshot Isolation** — a SELECT sees a consistent point-in-time view; it never
  observes partial writes from a concurrent writer.
- Writes: **Serializable** within a shard — writers execute one at a time. The critical section reads
  from disk only what the preload leaves out (index pages, rows in blobs, pages evicted since).
- Cross-shard: **Read Committed** — scatter-gather SELECTs fan out per-shard snapshot reads.
  No global snapshot across shards (see Phase 3 for causal reads).

Open: `rpage` is a coroutine call even on a cache hit. A synchronous fast path for cached
pages would cut that per-access cost from warm-cache transactions.

---

## Phase 2 — Per-partition linearizable operations (LWT)

**Goal:** compare-and-set and read-modify-write operations that are linearizable within a single partition, across concurrent clients and across nodes.

### Mechanism: Paxos per partition

Each partition (identified by its token) runs an independent Paxos instance. This is the same approach used by Cassandra LWT and ScyllaDB. Because tokens map to exactly one owning shard, the Paxos leader is always the owning shard — no cross-shard coordination is needed for the common case.

**CQL surface (existing syntax, implementing correct Cassandra semantics):**

```sql
-- Conditional insert (IF NOT EXISTS)
INSERT INTO orders (id, status) VALUES (uuid(), 'pending') IF NOT EXISTS;

-- Conditional update (IF <condition>)
UPDATE accounts SET balance = 900 WHERE id = 42 IF balance = 1000;
```

Both return a `[applied]` boolean column. These go through Paxos:
1. **Prepare** — owning shard broadcasts a prepare with ballot to all replicas (once replication exists; on single node, trivially self-prepares).
2. **Promise / read** — read current value.
3. **Propose** — send conditional write.
4. **Commit** — apply if condition holds.

For single-node deployments with no replication, Paxos degenerates to a simple in-memory CAS on the owning shard with a per-partition lock (no network round trips needed).

### OCC with user-managed version column

For optimistic read-modify-write patterns, users add an explicit version column and use the existing `IF condition` syntax:

```sql
SELECT version, balance FROM accounts WHERE id = 42;
-- returns version=7, balance=1000

UPDATE accounts SET balance = 900, version = 8 WHERE id = 42 IF version = 7;
-- succeeds only if no concurrent write has occurred since the read
```

No hidden system columns are introduced — this is standard CQL and works with existing drivers and conformance tests. The `IF condition` check and the Paxos path underneath give linearizability per partition.

### Isolation level provided

**Linearizability per partition** — operations on a single partition appear to take effect at a single point in real time. Concurrent clients see a total order.

---

## Phase 3 — Causal consistency via Lamport timestamps

**Goal:** cross-shard and cross-node causal ordering without a global serialization point.

### Lamport clock per shard

Each shard maintains a logical clock `U64 lamport_clock`. Every operation (read or write) increments the clock. Inter-shard messages (via SPSC queues) carry the sender's clock; the receiver advances to `max(local, received) + 1`.

### Client-facing timestamp API

`USING TIMESTAMP <value>` on writes is existing CQL syntax that sets the cell-level write timestamp for last-write-wins conflict resolution. Its semantics are unchanged.

For causal reads, new syntax is introduced on SELECT — `AFTER TIMESTAMP <value>` — which does not exist in CQL today:

```sql
-- Write: server returns the Lamport timestamp at which the write committed
-- (new response metadata field, no change to existing USING TIMESTAMP semantics)
INSERT INTO events (id, payload) VALUES (...);
-- server returns in response metadata: commit_timestamp=<lamport_ts>

-- Causal read: new syntax, stalls until shard clock >= lamport_ts
SELECT * FROM events WHERE id = ... AFTER TIMESTAMP <lamport_ts>;
```

The `AFTER TIMESTAMP T` clause stalls the coroutine (yields) until the shard's local Lamport clock reaches `T`. Because the SPSC message delivering the write also advances the receiving shard's clock, any read with `T` on any shard that has processed the message will see the write. This gives **causal consistency** (read-your-writes, monotonic reads, writes follow reads) without a global lock.

### Scatter-gather with timestamps

For a full-table scan across all shards, the coordinator issues reads to all shards with a common timestamp `T` (the max seen by the client). Each shard stalls until clock ≥ `T` before returning results. The coordinator merges. This prevents read-time skew.

### Isolation level provided

**Causal consistency** — all operations that causally precede a write are visible to reads that observe that write. Concurrent writes are not ordered (conflicts are possible; use Phase 2 LWT to detect them).

---

## Phase 4 (stretch) — Cross-partition atomic batches

**Goal:** atomically apply writes to multiple partitions without full distributed serializability.

This maps to Cassandra's **logged batch**: the coordinator writes a batch log entry before forwarding mutations. On failure, a batch replay mechanism ensures all mutations are eventually applied. This is **atomic** (all-or-nothing from a durability perspective) but **not isolated** — other readers may observe partial application during the batch.

CQL syntax (existing):
```sql
BEGIN BATCH
  INSERT INTO orders (id, status) VALUES (1, 'created');
  UPDATE inventory SET qty = qty - 1 WHERE sku = 'ABC';
APPLY BATCH;
```

Implementation sketch:
1. Coordinator shard writes batch to a dedicated batch-log table (local pager).
2. Forwards each mutation to its owning shard via SPSC mailbox.
3. Each shard executes independently (no coordination for isolation).
4. Once all shards acknowledge, coordinator marks batch log committed.
5. On recovery, uncommitted batch logs are replayed.

For serializable cross-partition transactions (e.g. Percolator-style), add a separate opt-in syntax and implement as a future phase. This requires 2PC and is intentionally left unscoped here given complexity concerns.

---

## Configuration API

`CONSISTENCY` is an existing CQL keyword that controls replication (how many replicas must agree). It is left unchanged. Isolation behaviour is controlled through separate new syntax that does not overlap with any existing CQL keywords.

### New syntax: `SET ISOLATION LEVEL`

A new session-level statement (not in Cassandra CQL):

```sql
-- default: fast path
SET ISOLATION LEVEL DEFAULT;

-- all writes on this connection go through the Paxos LWT path
SET ISOLATION LEVEL LINEARIZABLE;
```

### New syntax: statement-level isolation hint

```sql
-- SELECT with a causal barrier (new AFTER TIMESTAMP clause)
SELECT * FROM t WHERE pk = 1 AFTER TIMESTAMP <lamport_ts>;

-- Conditional writes use existing IF syntax — no new syntax needed
UPDATE t SET v = 2 WHERE pk = 1 IF v = 1;
```

Internally this maps to:

| Mechanism | Trigger | Guarantee |
|---|---|---|
| Phase 1 (default) | all reads/writes | SI reads, serializable writes per shard |
| Phase 2 Paxos LWT | `IF` clause on write, or `SET ISOLATION LEVEL LINEARIZABLE` | Linearizable per partition |
| Phase 3 Lamport stall | `AFTER TIMESTAMP <ts>` on SELECT (new syntax) | Causal consistency |
| Phase 4 logged batch | `BEGIN BATCH ... APPLY BATCH` (existing syntax) | Atomic (not isolated) cross-partition |

---

## Multi-node considerations

The plan maps cleanly onto multi-node because each shard (core) already maps to a token range:

- **Phase 1** — purely intra-shard; no change for multi-node.
- **Phase 2 LWT** — Paxos instance per partition; on multi-node, add replication factor to the quorum calculation. Single-node degenerates to a no-network CAS.
- **Phase 3 Lamport** — SPSC queues (intra-node) become TCP/io_uring connections (inter-node). Lamport clock propagation is identical; just adds network latency to the stall.
- **Phase 4 batches** — coordinator writes batch log locally; inter-node delivery uses the same message types as the partitioning plan's `CrossShardRequest`.

Linearizability across the whole cluster (every read sees the globally latest write) requires Raft consensus or a global sequencer and is not offered by default. It can be added per-partition once replication is implemented (RF > 1, QUORUM reads+writes gives linearizability per Cassandra's rule).

---

## Shared state summary

| State | Issue | Fix | Phase |
|---|---|---|---|
| per-partition row version | lost updates across clients | user-managed version column + LWT | 2 |
| shard `lamport_clock` | cross-shard causal ordering | propagate via SPSC / network messages | 3 |

---

## What is intentionally out of scope

- **Optimistic concurrency control (OCC) with read/write set tracking** — OCC helps when transaction body lock contention is the bottleneck. For the target workload (cassandra-stress, warm cache, distributed keys), transaction bodies on a warm cache have no yield points and already complete atomically; the bottleneck is fsync latency, not body contention. Group commit addresses the actual bottleneck. Revisit if profiling shows contention on hot keys.
- **Serializable Snapshot Isolation (SSI) with read/write set tracking** — requires full MVCC with conflict detection at commit time. Too complex for the current pager design. Revisit if the pager is refactored to support multiple concurrent write transactions.
- **Two-phase locking (2PL) across shards** — defeats the shared-nothing design. Not offered.
- **Global linearizability** — requires a global sequencer or full Raft consensus across all shards. Offered only per-partition via LWT.
- **Write-heavy workload optimization beyond group commit** — serial execution within a shard bounds write throughput per shard. If write throughput remains the bottleneck after group commit, the correct solution is more shards (more cores / more nodes), not concurrent writers to the same btree.
