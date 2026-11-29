# Group commit and persistent page cache

Batch the WAL write + fsync of many transactions into one flush, keep the page cache alive
across transactions, and expose every knob as a pager config / server flag. This is the
concrete, code-level version of "Phase 1 — group commit" in `concurrency-isolation-plan.md`.

---

## 1. Where we are today

Write path per `INSERT` (`engine::execute` → `pager::Transaction` → `commit_transaction`):

| Step | Code | I/O ops |
|---|---|---|
| take the single tx lock (reads and writes) | `begin_transaction` / `tx_waiters` | — |
| btree descent, row blob alloc | `rpage` / `rwpage` / `new_page` | 1 read per page **not in the cache** (cache is empty at tx start); WAL-resident pages cost 2 preads (`read_frame`) |
| grow file | `new_page` → `os::file_resize_zero` | 1 synchronous `ftruncate` per new page |
| append frames | `wal::append_frames` | 1 pwrite |
| commit point | `wal::commit` | fdatasync, pwrite(frame_count), fdatasync |
| checkpoint | `checkpoint` | N pwrites to db, ftruncate, fdatasync, pwrite(WAL reset), fdatasync |
| drop the cache | `clear(pager.page_cache)` | — |
| release the lock | `finish_transaction` | — |

The lock is held across **all** of the above, including every fsync, so throughput is
`1 / (per-tx I/O latency)` no matter how many clients are connected.

### Existing defects that must be fixed first

1. **`--checkpoint-interval` is ignored when the WAL is on.** The `pager::init(..., wal_file, ...)`
   overloads (`pager.cpp:182`, `:191`) never set `checkpoint_interval`. A default-constructed `Pager`
   keeps `0`, so `wal_transaction_count >= checkpoint_interval` is always true and **every commit
   checkpoints**. In practice each write tx pays 4 fdatasyncs plus a db-file write of every dirty page.
2. **Read-only transactions can fsync.** `commit_transaction` runs `wal::commit` whenever
   `wal.header.frame_count > 0`, not when *this* transaction wrote frames. Today defect 1 hides
   this (the WAL is always empty after a commit). Once checkpoints really are deferred, every
   `SELECT` would pay 2 fsyncs and count towards the checkpoint interval.
3. **The page cache dies on every commit**, so each request re-reads the schema/btree interior
   pages and bitset pages. Once (1) is fixed, any page not yet checkpointed is re-read from the WAL
   at 2 preads per page. **Fixing (1) without the persistent cache makes the tmpfs benchmark
   slower**, so the two must land together.

### Measured fsync cost on the dev box (Ryzen 5 9600X)

`pwrite` + `fdatasync` loop, measured 2026-11-30:

| Filesystem | Size | p50 | p99 |
|---|---|---|---|
| tmpfs (`/tmp`, where `tools/bench/run.sh` puts the db) | 16 KiB | **2 µs** | 3 µs |
| btrfs on Crucial P3 NVMe (`/home`) | 16 KiB | **1.72 ms** | 2.04 ms |
| btrfs on Crucial P3 NVMe (`/home`) | 256 KiB | **1.75 ms** | 1.96 ms |

Two consequences:

- Flush cost on real storage is **flat in size**. A 16× larger batch costs the same fsync, which is
  why batching pays off.
- The committed baseline (`tools/bench/baseline/amd-ryzen-5-9600x-6-core-12t.json`) runs on tmpfs.
  **It measures CPU and syscall overhead, not durability.** Group commit can only show its real effect
  on a disk-backed run (see §6).

---

## 2. Design

### 2.1 Persistent page cache

`page_cache` becomes a bounded cache that survives commits.

```cpp
struct PageCacheEntry {
    UniquePtr<U8> data;
    U64           staged_seq = 0;     // last batch this page was staged into; pinned while > durable_seq
    U32           tx_epoch   = 0;     // last tx that touched it; pinned while == active epoch
    bool          dirty      = false; // modified by the active tx, not yet staged
    bool          referenced = false; // CLOCK bit
};
```

- **Eviction:** CLOCK over clean, unpinned entries. Eviction runs only between transactions
  (in `finish_transaction`) once `length(page_cache) > config.page_cache_pages`. No raw page
  pointer is outstanding at that moment: the tx lock is exclusive and `deferred_tx` keeps the
  SELECT's tx alive until its rows are serialized. This keeps the "returned `U8*` stays valid
  for the life of the tx" contract without refcounts.
- **Pinning:** a page is never evicted while `dirty`, while `staged_seq > durable_seq` (its only
  up-to-date copy is in an unflushed batch), or while it belongs to the active tx.
- **Rollback:** rollback can no longer `clear()` the whole cache. On the first `rwpage` /
  `new_page` / `delete_page` of a page in a tx, push a before-image (`page_size` memcpy into a
  per-tx undo arena) when the entry existed and was clean. Rollback restores the before-images
  and drops entries that were created by the tx. That is ≈1 µs per tx for 3–5 pages.
  `@profile`: pages that are neither staged nor dirty can be evicted instead of copied.
- **Oversized transactions:** if the dirty set of one tx exceeds `page_cache_pages`, the cache
  grows past its limit for that tx (it cannot spill uncommitted pages; there is no undo for the
  WAL). Log a `Warn` and stat it.
- Stats: `cache.hit`, `cache.miss` (existing), plus `cache.evicted` and gauge `cache.pages`.

`rpage` and `rwpage` already share a body; fold them into one `fetch_page(pager, idx, bool write)`
while touching this code.

### 2.2 Commit pipeline (group commit with early lock release)

Split commit into **stage** (in memory, under the tx lock) and **flush** (I/O, not under the tx
lock).

```cpp
struct CommitBatch {
    DynamicArray<U8>     frames;          // [Frame][page] * n, exactly the append_frames layout
    DynamicMap<U64, U64> slot_of_page;    // page_idx → frame slot, coalesces repeated writes
    Header               header;          // pager header as of the last tx staged
    bool                 has_header = false;
    U64                  tx_count   = 0;
    U64                  seq        = 0;  // batch sequence number
    Deque<std::coroutine_handle<>> waiters;
};

struct CommitPipeline {
    CommitBatch open;                     // being staged into
    CommitBatch flushing;                 // being written + fsynced
    bool        flush_in_progress = false;
    U64         staged_seq  = 0;          // seq of `open`
    U64         durable_seq = 0;          // last seq whose frame_count write is fsynced
    Deque<std::coroutine_handle<>> backpressure_waiters;
};
```

**`commit_transaction` (WAL mode):**

1. **Read-only fast path.** If no page is dirty and `!header_in_write_set`, release the lock and
   return (fixes defect 2). With `read_durability = wait`, first wait for
   `durable_seq >= tx.observed_seq` (see §2.4).
2. **Stage.** Copy each dirty page into `open.frames`. If the page already has a slot in this
   batch, overwrite that slot in place, so repeated writes to hot pages (bitset page, btree root,
   interior nodes) produce one frame per batch, not one per tx. Snapshot `pager.header` into
   `open.header`. Set `entry.staged_seq = open.seq`, clear `dirty`. The memcpy already happens
   today in `append_frames`; it just moves earlier.
3. **Release the tx lock** (`finish_transaction`). The next transaction's body now runs while
   this batch flushes. That is safe because commit order equals staging order, and a batch is
   all-or-nothing on disk.
4. **Leader or follower.**
   - If `!flush_in_progress`, this coroutine becomes the leader: run `flush_loop`.
   - Otherwise suspend on `open.waiters` (follower). The tx's reply is sent only after wake-up,
     so **no client is acked before its data is durable**.

**`flush_loop` (leader):**

```
while open.tx_count > 0:
    if group_commit_max_wait_us > 0 and open.tx_count < group_commit_min_batch_tx:
        timer wait (bounded)            # off by default: see §4
    swap(open, flushing); open.seq = ++staged_seq
    append frames + header frame        # 1 pwrite (one SQE)
    fdatasync; pwrite(frame_count); fdatasync        # or 1 fdatasync in wal_sync = single (§2.5)
    update wal_index for flushing slots
    durable_seq = flushing.seq
    wake flushing.waiters; wake backpressure_waiters
    if checkpoint due: checkpoint (§2.3)
flush_in_progress = false
```

The leader keeps flushing while followers stage the next batch, so a batch forms naturally during
each fsync with **no artificial delay**. At low concurrency the batch has one tx and
latency equals today's minus the checkpoint (§3).

**Backpressure:** staging blocks (on `backpressure_waiters`, before step 2 so the lock is not held
while waiting) when `open.tx_count >= group_commit_max_batch_tx` or
`open.frames.length >= group_commit_max_batch_bytes`. Memory stays bounded and batches stay
under one large write.

**Failure handling:** an fsync/pwrite error during flush is unrecoverable for the batch: the
in-memory cache now holds state that may not be on disk. Mark the pager failed, return an error
to all waiters of `flushing` and `open`, and refuse new write transactions (PostgreSQL's
fsync-panic stance). Do **not** retry fsync (Linux clears the error after it is reported once).

**`commit_no_wal`** keeps its current semantics. Group commit requires the WAL, because the db file
has no atomic commit point.

### 2.3 Checkpointing with a pipeline

The current checkpoint reads the page cache and the WAL under the tx lock. With early lock
release, the cache may hold pages newer than the WAL's durable state, and a checkpoint must not
write those into the db file.

- A checkpoint takes the tx lock as a pseudo-transaction and **drains** the pipeline
  (`durable_seq == staged_seq`, no flush in progress). Every cached page is then exactly the
  durable version, so the existing "prefer the cached copy, else `read_frame`" logic stays correct,
  and the persistent cache makes nearly every page a hit.
- Trigger on `checkpoint_wal_bytes` (WAL size) **or** `checkpoint_interval` (committed tx count),
  whichever comes first. Counting transactions alone is misleading once batches coalesce frames.
- Run the checkpoint from the leader *after* waking the batch's waiters, so the checkpoint never
  adds to the latency of the transactions that triggered it. The next writers still block on the
  lock, and that stall is the p99.9 cost (§3.3). `@todo` incremental checkpoint (write back
  `checkpoint_pages_per_step` pages per flush) to spread the stall out.
- In WAL mode, the db-file `ftruncate` moves from `new_page`/`delete_page` into the checkpoint
  only. The db file is not read past the checkpointed `page_count`, so pages past it come from the
  WAL or the cache. This removes one synchronous `ftruncate` syscall per row in the write benchmark.

### 2.4 Reads during a pipeline

A SELECT that runs after tx A has staged but before A is durable sees A's writes. If the server
crashes before the flush, the reader saw data that never became durable. Make this tunable:

- `read_durability = wait` (default): each tx records `observed_seq = staged_seq` at begin. A
  reader that observed a non-durable batch waits for `durable_seq >= observed_seq` before
  replying. Cost: up to one flush cycle of extra latency, **only** for reads issued while a flush
  is in flight. It is 0 on tmpfs and in read-only phases.
- `read_durability = none`: reply immediately, which matches Cassandra's default
  (`commitlog_sync: periodic`).

Readers still take the exclusive tx lock. Snapshot reads that bypass it (Phase 1 of
`concurrency-isolation-plan.md`) are a separate change that this design does not block.

### 2.5 Single-fsync commit (optional second step)

Two fdatasyncs per batch exist only because a frame's checksum covers the first 8 bytes of the
page, so a torn frame write can't be detected and `frame_count` must be written after the data
is durable. With a real checksum the WAL can commit with one fsync:

- Frame checksum = `xxh3_64(salt ‖ prev_checksum ‖ page_idx ‖ full page)`, chained like SQLite's
  WAL (`core/third_party/xxhash` is already vendored). xxh3 runs at ~30 GB/s, so a 16 KiB batch
  costs <1 µs.
- The last frame of each batch carries a commit marker (the header frame already appears once per
  batch and can be that marker).
- Recovery scans frames from 0 and stops at the first checksum mismatch, then applies everything
  up to the last commit marker. The `frame_count` header field becomes a hint, and resetting the
  WAL means rotating `salt`.
- Bump `wal::CURRENT_VERSION`. Keep `wal_sync = double` as an option.

This halves flush latency on real storage (≈3.5 ms → ≈1.75 ms here), which roughly doubles
throughput at a fixed client count.

### 2.6 Periodic mode

`commit_mode = periodic` acks right after staging and flushes every `periodic_sync_ms`. That is
Cassandra's default semantics, and the only apples-to-apples comparison against Cassandra on a real
disk. A crash loses up to `periodic_sync_ms` of acked writes. Not the default.

---

## 3. Tunables

All of these live in one POD the pager is constructed with, replacing the positional
`checkpoint_interval` constructor argument. Passing the whole struct through every `init` overload
is also the fix for defect 1.

```cpp
enum class CommitMode : U8 { Sync, Group, Periodic };
enum class WalSync    : U8 { Double, Single };
enum class ReadDurability : U8 { Wait, None };

struct Config {
    CommitMode     commit_mode                  = CommitMode::Group;
    WalSync        wal_sync                     = WalSync::Double;
    ReadDurability read_durability              = ReadDurability::Wait;
    U64            group_commit_max_batch_tx    = 256;
    U64            group_commit_max_batch_bytes = 8_mb;
    U64            group_commit_max_wait_us     = 0;
    U64            group_commit_min_batch_tx    = 1;
    U64            periodic_sync_ms             = 10;
    U64            page_cache_pages             = 65536;    // 256 MiB at 4 KiB pages
    U64            checkpoint_interval          = 1000;     // committed transactions
    U64            checkpoint_wal_bytes         = 64_mb;
};
```

| Server flag | Default | Effect / when to change |
|---|---|---|
| `--commit-mode sync\|group\|periodic` | `group` | `sync` = today's behaviour minus the bugs (A/B baseline); `periodic` = Cassandra semantics |
| `--wal-sync double\|single` | `double` | `single` after §2.5 lands; halves durable latency |
| `--read-durability wait\|none` | `wait` | `none` trades crash-visibility for read latency during flushes |
| `--group-commit-max-batch-tx` | 256 | caps per-batch memory and the follower wake-up burst |
| `--group-commit-max-batch-bytes` | 8 MiB | caps the single pwrite size; ≥ ~256 KiB is flat on NVMe |
| `--group-commit-max-wait-us` | **0** | a deliberate delay to grow batches. Only useful for IOPS-limited devices (cloud volumes, HDD) at low concurrency. **Every µs is added to the p50 of every write** |
| `--group-commit-min-batch-tx` | 1 | wait (up to max-wait) until this many tx are staged |
| `--periodic-sync-ms` | 10 | flush period in `periodic` mode = max acked-data loss window |
| `--page-cache-pages` | 65536 | the working-set knob; the 100k-row stress table is ~100k row pages + interior pages, so 256 MiB covers ~60% of it |
| `--checkpoint-interval` / `-c` | 1000 | existing flag, now actually applied |
| `--checkpoint-wal-bytes` | 64 MiB | bounds WAL size, recovery time and checkpoint stall |

Expose `commit.batch_tx` (gauge, per flush), `commit.batch_frames`, `commit.coalesced_frames`,
`commit.flush_us`, `commit.wait_us`, and `checkpoint.us` as `plugin::Stat`s so tuning is done from
data, not guesses.

---

## 4. Expected results

Assumptions: single shard, cassandra-stress `write`/`read`, n=100k, default schema (one row
blob page per partition, ~3–5 dirty pages per INSERT ≈ 16–20 KiB of WAL), closed-loop clients
(each thread has one request in flight). Disk numbers come from the measured 1.75 ms
write+fdatasync. These are **model estimates to validate**, not measurements.

### 4.1 Current harness: tmpfs, `-t 16` (what the baseline measures)

Here fsync costs 2 µs, so group commit itself adds little; batches stay at 1–3 tx. The gains come
from the bug fixes and the cache: no per-commit checkpoint (≈5 db pwrites + ftruncate + 2 fsyncs),
no per-row ftruncate, and no re-reads of interior/bitset pages. That cuts io_uring round-trips per
write from roughly 12–15 to roughly 3–4 (amortized further when batches form).

| Metric | Baseline | Expected | Notes |
|---|---|---|---|
| write ops/s | 18 325 | **24 000 – 28 000** (+30–50%) | the ceiling is the stress client: real Cassandra hits 26 320 on the same harness |
| write p50 / p99 | 0.30 / 0.80 ms | **0.15–0.20 / 0.5–0.7 ms** | p99.9 depends on checkpoint stalls every 1000 tx (≈1–2 ms on tmpfs) |
| read ops/s | 22 193 | **23 000 – 25 000** (+5–15%) | already close to the client ceiling (Cassandra 23 900); the gain is from cache hits |
| read p50 | 0.15 ms | **0.10–0.15 ms** | |
| server CPU per write tx | ~45–55 µs (implied) | **~15–20 µs** | shows up as headroom, so run `-t 64/128` to see it |

### 4.2 Durable: btrfs on the P3 NVMe, `-t 16` (needs the new bench variant, §6)

| Stage | fsyncs / write tx | write ops/s | write p50 | write p99 |
|---|---|---|---|---|
| today (checkpoint every commit) | 4 | **~140** | ~110 ms (16-deep queue × 7 ms) | ~130 ms |
| defects fixed + cache, `commit_mode=sync` | 2 | ~280 | ~55 ms | ~65 ms |
| + group commit (`double`) | 2 / batch of ~16 | **~4 000 – 4 500** | **~3.5–4 ms** | ~7 ms (≈2 flush cycles) |
| + `wal_sync=single` | 1 / batch | **~8 000 – 9 000** | **~1.8–2.2 ms** | ~4 ms |
| `commit_mode=periodic` | 0 on the ack path | ≈ tmpfs numbers | ≈ tmpfs | ≈ tmpfs |

How the group-commit numbers arise: with N closed-loop clients and a flush cycle of T, throughput
≈ N / T (all clients ride each flush) until the CPU limit, and latency ≈ T to 2T (arriving just
after a flush starts means waiting for it and then for your own). That gives:

- **`-t 64`:** ~15–18k ops/s with `double` and ~30k with `single`, where the CPU (~50k tx/s per
  shard) or the client becomes the limit. p50 stays ≈ T, because a bigger batch is ~free in fsync
  time.
- **`-t 1`:** no batching is possible. Latency drops from ~7 ms to 3.5 ms (`double`) / 1.75 ms
  (`single`) only because the extra checkpoint fsyncs disappear.

### 4.3 Per-request latency: what gets better and what gets worse

- **Better under concurrency:** today a write waits for *every queued tx's* fsyncs (queueing
  latency = N × T). With group commit it waits for at most ~2 flush cycles, regardless of N.
  This is the largest latency win, about 25× at `-t 16` on disk.
- **Reads no longer queue behind fsyncs.** The tx lock is released before the flush, so in a
  mixed workload a SELECT waits at most for an in-memory staging step, plus one flush only when
  `read_durability = wait` and it observed un-flushed data.
- **Slightly worse at the tail:** a tx that arrives just after a flush started waits ~2T instead
  of T. Followers are woken in a burst of up to `max_batch_tx`, and the last connection to be
  resumed pays the serialization of the others' responses (~µs each, which is negligible at 256).
- **Never set `group_commit_max_wait_us` > 0 on NVMe.** At 16 clients, batches already fill during
  the fsync, so a timer only adds its own duration to every write's p50.
- **Checkpoint stall** (p99.9): with `-c 1000` on disk, ~2 fsyncs plus ~1–3k distinct page writes
  every ~0.25 s, so expect ~5–10 ms spikes until the incremental checkpoint `@todo` lands.
  `checkpoint_wal_bytes` caps it.

---

## 5. Implementation phases

Each phase lands with Catch2 tests in `core/pager/pager.test.cpp` and passes
`core_tests` / `cql_tests` / conformance before the next one.

**Phase 0: measure (½ day).** Bring the tracy zones from `worktree-io-path-diagrams`
(`9f5acc2`) onto master. Add the `commit.*` stats. Record per-tx io-op counts and server µs/tx on
the current tmpfs harness to confirm the 12–15 → 3–4 estimate.

**Phase 1: correctness fixes + `pager::Config` (½ day).**
- `pager::Config` threaded through `Pager{}`, all `init` overloads, `cql/entry/main.cpp`,
  `keyvalue` entry, and the tests. Honour `checkpoint_interval` (defect 1).
- Read-only commit skips `wal::commit` and does not count towards the checkpoint (defect 2).
- Tests: interval honoured on the create and reopen paths; a read-only tx issues no sync (count
  `ctx.sync` calls with a wrapping `FileIOContext`).

**Phase 2: persistent page cache (2–3 days).** Must ship together with Phase 1 in the same PR or
release (§1, defect 3).
- Bounded CLOCK cache, pin rules, per-tx undo log for rollback, eviction at tx boundaries.
- Defer the db-file `ftruncate` to the checkpoint in WAL mode.
- Tests: rollback after modifying a page cached from a previous tx restores the old bytes;
  eviction never frees a page returned in the active tx (`page_cache_pages = 1` stress); the
  cache survives commit (hit counters); recovery after a crash mid-tx is unchanged.

**Phase 3: group commit, `double` sync (3–4 days).**
- `CommitPipeline`: stage/coalesce, early lock release, leader/follower, backpressure,
  `read_durability`, flush-failure poisoning, checkpoint drain.
- `commit_mode = sync` stays as the A/B switch (stage, then flush inline, with the lock held).
- Tests: N concurrent tx form one batch (assert one sync pair, N acks); coalescing (two tx
  writing the same page produce one frame); no ack before durable (fault-inject a failing sync →
  all batch members get errors, and nothing is acked); a crash between `append` and `frame_count`
  loses the whole batch and nothing else; checkpoint during an in-flight flush waits for drain;
  `max_wait_us` and `min_batch_tx` honoured; reads with `wait` block on a pending batch.

**Phase 4: `wal_sync = single` (2 days).** Full xxh3 chained checksums, commit marker, scanning
recovery, WAL version bump. Torn-write tests: truncate or corrupt the tail of the last batch and
recovery stops at the previous commit marker.

**Phase 5: `commit_mode = periodic` + incremental checkpoint (optional).**

---

## 6. Benchmark changes needed to see any of this

- `tools/bench/run.sh -d <dir>` already exists, but the default is tmpfs. Add a documented
  **durable profile** (`-d ~/.cache/plexdb-bench-data`, or any non-tmpfs path) and record a second
  baseline JSON per machine (`*-durable.json`). Without it, group commit is invisible.
- Run thread sweeps (`-t 1, 16, 64, 128`). At `-t 16` the tmpfs run is client-bound for both plexdb
  and Cassandra, so server-side gains need higher concurrency to show.
- Pass the tunables through `run.sh` (`PLEXDB_ARGS="--commit-mode group ..."`) so `tune.sh` can
  sweep `page_cache_pages`, `max_batch_tx` and `max_wait_us`.
- For a fair durable comparison, run Cassandra with `commitlog_sync: batch` (or `group`) against
  plexdb `group`, and Cassandra's default `periodic` against plexdb `periodic`.
