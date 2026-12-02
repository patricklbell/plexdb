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

### 2.1 Consistency semantics

Every committed write transaction gets a sequence number `seq` (1, 2, 3, …). `S(n)` is the
database after commits `1..n`. The pager tracks two watermarks:

- `visible_seq`: the newest commit in memory.
- `acked_seq`: the newest commit clients may be told about. In group commit this is
  `durable_seq`, the newest fsynced commit. In periodic mode (§2.7) it is `visible_seq`.

`acked_seq ≤ visible_seq`. The gap between them is the in-flight batches. The rules:

1. **Writers** run one at a time, on `S(visible_seq)` plus their own changes. A writer commits as
   `visible_seq + 1` and is acknowledged once `acked_seq ≥ seq`.
2. **Readers** take `snap = acked_seq` when they start and see exactly `S(snap)` for their whole
   life, across any number of suspensions, concurrent commits and flushes. A reader takes no lock
   and never waits for a writer or a flush.
3. **Committed page versions are never modified after commit.** A writer only changes private
   copies, which become new versions at commit. A buffer that a reader or the WAL write can
   reference never changes.
4. **A flush only advances `durable_seq`.** It moves or clears nothing in the cache. New readers see
   newer versions simply because their snapshot is newer.
5. **A version is garbage** once a newer version of the same page is visible to every active
   reader. CLOCK reclaims it lazily, so older versions age out on their own.

What clients observe, per shard:

- An acknowledged write is durable, and every read that starts after the ack sees it
  (read-your-writes and monotonic reads, across clients).
- A read never returns data that a crash could erase, because `snap ≤ durable_seq`.
- Writes are totally ordered by `seq`, and each read is ordered at its `snap`, so the shard is
  strictly serializable for single-statement requests.
- A read does not see a write that has not been acknowledged yet. That is correct, because the
  write has not completed. The read can lag the in-memory state by at most the in-flight batches
  (~1–2 fsyncs: ≈2–4 ms on this NVMe, µs on tmpfs), but never lags an acknowledged write.

#### Read/write transactions

Every request that can write is a writer, even when it also reads. That covers counters
(`c = c + n`), collection updates, `BATCH`, deletes and DDL with `IF [NOT] EXISTS`. The CQL
engine rejects LWT (`INSERT ... IF NOT EXISTS`) today, and keyvalue has no MULTI. Classification
happens before execution: `SELECT` is a reader, everything else is a writer.

- **Isolation:** a writer runs alone under the writer lock, on `S(visible_seq)` plus its own
  private copies. A read-modify-write therefore sees no concurrent writer and commits on exactly
  the state it read, which makes it serializable without validation or retries.
- **Reading non-durable state is safe** when the writer writes: its ack waits for its own `seq`,
  which is later than every version it read, so it cannot report anything a crash could undo.
- **A writer that ends up writing nothing still waits.** A no-op `CREATE TABLE IF NOT EXISTS`,
  or a `DELETE` that matched nothing, replies with a result derived from `S(visible_seq)`. If that
  includes an unflushed commit, a crash could undo what the reply claimed. Each writer records
  `base_seq = visible_seq` at begin. If it wrote nothing, it waits for `acked_seq ≥ base_seq`
  before replying. That is a no-op unless a batch is in flight, and still costs no fsync of its own.
- **State outside the page cache is versioned the same way.** `pager.header` (`root_page`,
  `page_count`) and the engine's in-memory `schema` are changed by writers. A reader at an older
  `snap` must see the header and schema of `S(snap)`, otherwise it pairs new schema with old pages,
  for example after a `DROP` or `ALTER`.
  - At publish, each commit that changes them pushes an immutable copy tagged with its `seq` onto
    a short list. A reader takes the newest copy with `seq ≤ snap`, and old copies are reclaimed by
    `min_active_snap` like page versions.
  - Header copies are 40 bytes. Schema copies only happen on DDL, which is rare.
  - Writers mutate a private copy of the schema and publish it on commit, so a rolled-back DDL
    leaves the published schema untouched.

### 2.2 Why this is fast

- **Reads are never blocked and almost always hit memory.** There is no lock, no fsync wait and no
  gated reply. Every page touched by a recent commit stays in the cache, both the version readers
  need and the newer one, so everything between two syncs is served from memory. A miss only
  happens for a page untouched since every active snapshot, and then the disk copy is exactly
  the right version.
- **Writers hold their lock only for in-memory work.** That is µs on a warm cache. The fsync is
  outside the lock and shared by the whole batch (§2.4), so write throughput scales with the
  number of concurrent clients rather than with fsync latency.
- **A flush does O(1) cache work:** it publishes by bumping `durable_seq`. Because committed
  versions never change, the WAL write reads straight from the version buffers while new writers
  and readers continue.
- **Checkpoints** read the durable version of each page from the cache and never stop readers
  or writers (§2.5).

**Costs, and where to push back:**

| Cost | Size | Mitigation |
|---|---|---|
| Writer copies each page on first access (needed for rule 3 and for the btree's pointer aliasing, §2.3) | 4 KiB memcpy ≈ 100 ns; ≈0.6–1 µs per INSERT (6–8 pages) | Later, audit the btree so copies are taken on first *write* only. That is worth it for multi-page batch/blob writes, not for point INSERTs |
| Retained old versions | pages written in the last ~2 flush cycles; a few MiB under the stress load | `max_retained_version_bytes`: when exceeded, restart the oldest reader (cheap for point reads) |
| A long scan pins its snapshot | memory grows with the scan duration × write rate | the same cap; scans that are restarted take a new snapshot |
| Read freshness | ≤ in-flight batches | none needed: never older than an acknowledged write |

The one thing to avoid is reading at `visible_seq` instead of `acked_seq`. That is fresher by a
millisecond or two, but every reply would then have to wait for the fsync of the data it saw. That
puts the fsync back on the read path, which is exactly what this design removes.

### 2.3 Mechanics: versioned page cache

```cpp
struct PageVersion {
    UniquePtr<U8> data;
    U64           seq;            // commit that produced it; 0 = loaded from disk (base)
    PageVersion*  older = nullptr;
};

struct PageCacheEntry {
    PageVersion* newest     = nullptr; // chain newest → oldest, usually 1–3 long
    bool         referenced = false;   // CLOCK bit
};
```

**Lookup.** A reader at `snap` walks the chain and takes the first version with
`seq ≤ snap`. A writer uses its private copy of the page if it has one, otherwise it takes
`newest` and makes a private copy (below).

**Miss.** Load from the WAL (via `wal_index`) or the db file and insert it as the base version
(`seq = 0`). This is safe because of one eviction invariant: **an entry whose newest version has
`seq > min_active_snap` is never evicted**. So a page absent from the cache has not changed since
every active snapshot, and its disk copy is correct for all of them. `wal_index` only gains entries
after their fsync, so a miss never reads a non-durable frame.

**Writer private copies.** On a writer's first access to a page (`rpage` or `rwpage`), copy the
version it sees into a buffer from a free-list, record it in the tx's `page_idx → buffer` map, and
return that buffer for every later access in the tx. `rwpage` marks the copy dirty.

- This preserves the btree's assumption that the read and write pointers of one page alias. In
  `btree.algorithm.cppm`, `insert` holds `h0` from `read_header` while `update_header` writes
  `root` / `depth`, and the descent holds `n` / `child` across `split_child`.
- It also keeps every version that others can see unchanged (rule 3). Writing in place, as the
  earlier ping-pong design did, would change a buffer a suspended reader may be holding.
- **Commit:** each dirty copy becomes a new `PageVersion{seq = commit seq}` linked as `newest`.
  Clean copies go back to the free-list.
- **Rollback:** return every copy to the free-list. Nothing else to undo.

**Coalescing.** If `newest` belongs to the batch that is still open (staged, not yet flushing),
no reader can see it (`seq > acked_seq`) and no writer still points at it. The new version
replaces it in the batch slot, and the old one is freed immediately. Hot pages (bitset, root,
interior nodes) therefore cost one version and one WAL frame per batch, however many transactions
touched them.

**Reader registry and reclamation.** Active readers sit in an intrusive list in start order, so the
front holds `min_active_snap` (`acked_seq` when there are none). That is O(1) to register,
unregister and query. A version is garbage once a newer version in its chain has
`seq ≤ min_active_snap`. A reader's chosen version is the newest with `seq ≤ snap`, and
`snap ≥ min_active_snap`, so a version still in use is never garbage.

The CLOCK sweep trims garbage versions from each chain it visits. It evicts a whole entry when
the entry is down to one version with `seq ≤ min_active_snap`, is not part of an unflushed batch,
and has `referenced == 0`. Neither readers nor writers can hold a pointer into anything the sweep
frees, so eviction can run at any suspension point, not only between transactions.

**Sizing.** The pin floor is the unflushed batches (≤ `group_commit_max_batch_bytes` each) plus
the versions retained for active readers. `page_cache_pages` (default 65536 = 256 MiB) bounds
everything else.

**Stats.** `cache.hit`, `cache.miss`, `cache.evicted`, `cache.pages`, `cache.versions_retained`,
`cache.reader_restarts`.

### 2.4 Mechanics: commit pipeline (group commit)

The **writer lock** is taken by writers only; readers never touch it.

1. **Nothing written:** release the lock and return. No fsync, and no count towards the
   checkpoint interval (already implemented, §2.6).
2. **Publish:** `seq = ++visible_seq`. Link each dirty private copy as a version, and add the page to
   the open batch, coalescing as described in §2.3. Snapshot `pager.header` into the batch.
3. **Release the writer lock.** The next writer starts at once on `S(visible_seq)`.
4. **Leader or follower:** if no flush is in progress, become the leader. Otherwise suspend on the
   open batch's waiters.

```
leader:
while open batch non-empty:
    if group_commit_max_wait_us > 0 and open.tx_count < group_commit_min_batch_tx:
        timer wait (bounded)                           # off by default
    seal open → flushing; start a new open batch
    wal::commit(frames from flushing's version buffers) # 1 pwrite + 1 fdatasync (§2.6)
    add flushing pages to wal_index
    durable_seq = acked_seq = flushing.max_seq          # this is the whole "flush" for the cache
    wake flushing's writers
    if checkpoint due: checkpoint (§2.5)
```

A batch forms naturally while the previous fsync is in flight, so there is no artificial delay. At
one client the batch is one transaction.

**Backpressure:** a writer blocks before taking the writer lock when the open batch reaches
`group_commit_max_batch_tx` or `group_commit_max_batch_bytes`.

**Failure:** a failed pwrite or fsync poisons the pager. Every waiter in `flushing` and `open`
gets an error, **the writer currently executing is aborted** (it may have read the failed batch's
versions), new writers are refused, and `acked_seq` never advances past the failed batch, so no
reader ever sees its versions or anything built on them. Never retry the fsync (Linux reports the
error once).

**`commit_no_wal`** keeps its current semantics. Group commit needs the WAL's atomic commit point.

### 2.5 Mechanics: checkpoint

The WAL is two segment files (`<db>.wal`, `<db>.wal2`), like SQLite's wal2 mode. Commits append
to the active segment. When a checkpoint is due, the flush loop seals the active segment, switches
commits to the other (always empty) one, and starts the checkpoint as a pager-owned background task.
Flushing and acks continue; a checkpoint still running when the next one is due defers it, and the
active segment keeps doubling until it ends (§2.6). There is no maximum WAL size, so writers never
wait for a checkpoint; `checkpoint.lag_seq` and `wal.bytes` show a checkpoint falling behind. With a single WAL file the checkpoint runs inline in the
flush loop as before, and acks wait for it.

1. The checkpoint pins `snap = durable_seq` at the switch. For a page in the sealed segment's
   `wal_index`, trimming keeps the version visible at `snap` and eviction skips the entry; every
   other page is trimmed and evicted as usual, so the cache stays bounded. For each page in the sealed segment's
   `wal_index` it writes the version visible at `snap`: from the cache (nearly always), otherwise
   via `read_frame` from the sealed segment.
2. Pages are written in page order, adjacent pages merged into one write of up to
   `checkpoint_max_write_bytes`, by at most `checkpoint_max_writes_in_flight` workers. This keeps
   most of the file ring's registered buffers free for WAL writes, instead of queueing the
   checkpoint's thousand-odd page writes ahead of the next commit.
3. `ftruncate` the db file to the snapshot's `page_count`, `fdatasync` it, clear the sealed
   segment's `wal_index`, wait out reads in flight against it, then `wal::reset` it (rotates the
   salt) with a generation one past the active segment's.
4. A reader that misses checks the active segment, then the sealed one, then the db file. Each
   holds the newest durable copy not in the one before it.

Each segment header carries a 64-bit generation, raised on every reset; the empty segment's is
always ahead of the active one's. Recovery replays the lower generation first, then the higher, and
resets them in that order to generations past both, so a crash between the two resets never
replays an older segment over a newer one. Two files with the same generation, or either file
corrupt or of another format version, stop recovery. A missing second file is created ahead of the
first, so a database can move from one WAL file to two.

`checkpoint()` asks a running flush loop to start a checkpoint after its current commit instead of
waiting for it to go idle, and waits for any checkpoint already running. `destroy` waits for the
flush and checkpoint tasks, then frees them from outside their frames.

The trigger is `checkpoint_interval`. In WAL mode, the per-page `ftruncate` in `new_page` /
`delete_page` moves here, because the db file is never read past the checkpointed `page_count`.

### 2.6 Mechanics: single-fsync WAL (implemented)

Commit is one `fdatasync` per transaction (per batch once group commit lands). This is not
configurable.

WAL format version `0.4` (`core/pager/pager.wal.cppm` has the layout): the file is preallocated with
real zeros at `wal_initial_bytes` and only ever overwritten in place, so syncing a commit writes no
file metadata. A record that does not fit doubles the file; a reset after a generation that used
under a quarter of it shrinks it back to the smallest doubling of the initial size with room for
twice that use. Records are block aligned (header blocks with per-frame descriptors and checksums,
then page-aligned data), and the header is kept in two copies. An invalid record followed by a
valid one from a later sync group is corruption, not a torn tail. A WAL of another format version
is refused rather than discarded.

Format `0.2`, which `0.4` replaces:

- `Frame = {page_idx, flags, checksum}`. `flags` carries `FRAME_FLAG_COMMIT` on the last frame of a
  transaction. `checksum = xxh64(seed = salt)` over `frame_idx ‖ page_idx ‖ flags ‖ full data`,
  so torn data is detected, a frame validates only at its own position, and frames from another
  salt generation are rejected.
- The WAL header no longer stores `frame_count`. Recovery scans from frame 0, stops at the first
  checksum mismatch, and keeps everything up to the last commit frame before it.
- `wal::commit(wal, ctx, pages)` writes the frames and fsyncs once. `wal::append_frames` writes
  frames without a commit flag, and they become durable with the next commit (spilling large
  transactions).
- `wal::reset` rotates the salt. Opening a WAL **always** resets it after replay, even when nothing
  was committed. That way one salt generation is only ever written sequentially from frame 0 by one
  process, and stale but checksum-valid frames left by a crashed generation can never follow newer
  frames. (Appends do `ftruncate` the stale tail, but that is not ordered before the frame writes on
  disk.) A missing or invalid WAL header is recreated on open.
- Read-only transactions no longer fsync (defect 2, §1).

Per-frame (position-salted) checksums replace SQLite's chained ones, because recovery scans
sequentially and stops at the first bad frame. That gives the same guarantee, while letting
`read_frame` verify a single frame without its predecessor.

### 2.7 Periodic mode

`commit_mode = periodic` acknowledges writers right after publish (step 2) and flushes every
`periodic_sync_ms`. Then `acked_seq = visible_seq`, so readers see unflushed data, matching what
was acknowledged. That is Cassandra's default semantics, and the only apples-to-apples comparison
against Cassandra on a real disk. A crash loses up to `periodic_sync_ms` of acknowledged writes.
Not the default.

---

## 3. Tunables

All of these live in one POD the pager is constructed with, replacing the positional
`checkpoint_interval` constructor argument. Passing the whole struct through every `init` overload
is also the fix for defect 1.

```cpp
enum class CommitMode : U8 { Sync, Group, Periodic };

struct Config {
    CommitMode     commit_mode                  = CommitMode::Group;
    U64            group_commit_max_batch_tx    = 256;
    U64            group_commit_max_batch_bytes = 8_mb;
    U64            group_commit_max_wait_us     = 0;
    U64            group_commit_min_batch_tx    = 1;
    U64            periodic_sync_ms             = 10;
    U64            page_cache_pages             = 65536;    // 256 MiB at 4 KiB pages, all versions
    U64            max_retained_version_bytes   = 64_mb;    // old versions kept for active readers
    U64            checkpoint_interval          = 1000;     // committed transactions
    U64            checkpoint_wal_bytes         = 64_mb;
};
```

| Server flag | Default | Effect / when to change |
|---|---|---|
| `--commit-mode sync\|group\|periodic` | `group` | `sync` = today's behaviour minus the bugs (A/B baseline); `periodic` = Cassandra semantics |
| `--group-commit-max-batch-tx` | 256 | caps per-batch memory and the follower wake-up burst |
| `--group-commit-max-batch-bytes` | 8 MiB | caps the single pwrite size; ≥ ~256 KiB is flat on NVMe |
| `--group-commit-max-wait-us` | **0** | a deliberate delay to grow batches. Only useful for IOPS-limited devices (cloud volumes, HDD) at low concurrency. **Every µs is added to the p50 of every write** |
| `--group-commit-min-batch-tx` | 1 | wait (up to max-wait) until this many tx are staged |
| `--periodic-sync-ms` | 10 | flush period in `periodic` mode = max acked-data loss window |
| `--page-cache-pages` | 65536 | the working-set knob; the 100k-row stress table is ~100k row pages + interior pages, so 256 MiB covers ~60% of it |
| `--checkpoint-interval` / `-c` | 1000 | existing flag, now actually applied |
| `--checkpoint-wal-bytes` | 64 MiB | bounds WAL size, recovery time and checkpoint stall |
| `--max-retained-version-bytes` | 64 MiB | memory for old versions pinned by active readers; past it the oldest reader restarts on a fresh snapshot |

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
| single-fsync WAL (§2.6, implemented; checkpoint bug still present) | 3 | ~190 | ~85 ms | ~100 ms |
| + defects fixed + cache, `commit_mode=sync` | 1 | ~570 | ~28 ms | ~35 ms |
| + group commit | 1 / batch of ~16 | **~8 000 – 9 000** | **~1.8–2.2 ms** | ~4 ms (≈2 flush cycles) |
| `commit_mode=periodic` | 0 on the ack path | ≈ tmpfs numbers | ≈ tmpfs | ≈ tmpfs |

How the group-commit numbers arise: with N closed-loop clients and a flush cycle of T, throughput
≈ N / T (all clients ride each flush) until the CPU limit, and latency ≈ T to 2T (arriving just
after a flush starts means waiting for it and then for your own). That gives:

- **`-t 64`:** ~30k ops/s, where the CPU (~50k tx/s per shard) or the client becomes the limit. p50 stays ≈ T, because a bigger batch is ~free in fsync
  time.
- **`-t 1`:** no batching is possible. Latency drops from ~7 ms to ~1.75 ms only because the
  checkpoint fsyncs and the second commit fsync disappear.

### 4.3 Per-request latency: what gets better and what gets worse

- **Better under concurrency:** today a write waits for *every queued tx's* fsyncs (queueing
  latency = N × T). With group commit it waits for at most ~2 flush cycles, regardless of N.
  This is the largest latency win, about 25× at `-t 16` on disk.
- **Reads never wait.** A SELECT takes no lock and reads the acknowledged snapshot, so in a mixed
  workload read latency is that of a cache hit (or one disk read), independent of the write rate,
  fsync latency and checkpoints. Today a SELECT queues behind every pending write's fsyncs.
- **Slightly worse at the tail:** a tx that arrives just after a flush started waits ~2T instead
  of T. Followers are woken in a burst of up to `max_batch_tx`, and the last connection to be
  resumed pays the serialization of the others' responses (~µs each, which is negligible at 256).
- **Never set `group_commit_max_wait_us` > 0 on NVMe.** At 16 clients, batches already fill during
  the fsync, so a timer only adds its own duration to every write's p50.
- **Checkpoint stall** (p99.9): with two WAL segments the checkpoint no longer runs in the flush
  loop, so acks do not wait for it. What remains is contention: its writes and fsync share the
  device and the file ring with WAL writes, bounded by `checkpoint_max_writes_in_flight`.

---

## 5. Implementation phases

Each phase lands with Catch2 tests in `core/pager/pager.test.cpp` and passes
`core_tests` / `cql_tests` / conformance before the next one.

**Phase 0: measure (½ day).** Bring the tracy zones from `worktree-io-path-diagrams`
(`9f5acc2`) onto master. Add the `commit.*` stats. Record per-tx io-op counts and server µs/tx on
the current tmpfs harness to confirm the 12–15 → 3–4 estimate.

**Phase 1: correctness fixes + `pager::Config` (½ day).**
- `pager::Config` threaded through `Pager{}`, all `init` overloads, `cql/entry/main.cpp`,
  (flags), and the tests. Honour `checkpoint_interval` (defect 1).
- Read-only commit skips `wal::commit` and does not count towards the checkpoint (defect 2).
- Tests: interval honoured on the create and reopen paths; a read-only tx issues no sync (count
  `ctx.sync` calls with a wrapping `FileIOContext`).

**Phase 2: versioned page cache and lock-free readers (3–4 days).** Must ship together with
Phase 1 in the same PR or release (§1, defect 3). Commit is still inline here (`sync` mode), so
`acked_seq = durable_seq = visible_seq` after each commit, and the snapshot rules are exercised
before the pipeline exists.
- `PageVersion` chains, writer private copies with a free-list, reader registry and
  `min_active_snap`, CLOCK with version trimming, `max_retained_version_bytes` restarts.
- Versioned `pager.header` and engine `schema` (publish-on-commit, readers pick by `snap`).
- Split engine execution into a reader path (SELECT: snapshot, no lock; replaces `deferred_tx`
  holding the tx lock) and a writer path (everything else).
- Defer the db-file `ftruncate` to the checkpoint in WAL mode.
- Tests:
  - A reader started before a commit sees the old bytes after the commit, across a forced
    suspension (manual io ctx), while a reader started after it sees the new bytes.
  - A writer's `rpage` pointer taken before an `rwpage` of the same page sees the written bytes
    (aliasing), and readers never see a writer's private copy, before or after a rollback.
  - Rollback leaves every cached version untouched.
  - A reader started before a `DROP TABLE` / `ALTER` commit still resolves the old schema and
    reads its pages, and a rolled-back DDL leaves the published schema unchanged.
  - Version trimming happens only once `min_active_snap` passes the newer version.
  - A miss with an older active reader never loads a newer version (eviction invariant, with
    `page_cache_pages = 1`).
  - The cache survives commit (hit counters), steady-state commits allocate nothing (free-list),
    and recovery after a crash mid-tx is unchanged.

**Phase 3: group commit (3–4 days).**
- Pipeline: publish/coalesce, early writer-lock release, leader/follower, backpressure,
  flush-failure poisoning (`acked_seq` never passes a failed batch), checkpoint inside the leader.
- `commit_mode = sync` stays as the A/B switch (stage, then flush inline, with the lock held).
- Tests: N concurrent tx form one batch (assert one sync, N acks); coalescing (two tx
  writing the same page produce one frame); no ack before durable (fault-inject a failing sync →
  all batch members get errors, and nothing is acked); a torn batch loses the whole batch and nothing
  else; a reader started during a flush sees `S(durable_seq)`, not the batch being flushed, and
  never blocks; a reader started after the flush sees the batch; `max_wait_us` and `min_batch_tx`
  honoured; coalescing frees the superseded open-batch version immediately; a writer that writes
  nothing (`CREATE ... IF NOT EXISTS` on a table created in the in-flight batch) replies only after
  that batch is durable; a failed fsync aborts the writer currently executing.

**Phase 4: single-fsync WAL: done** (§2.6, branch `wal-single-sync`). Tests cover one sync per
write commit and none per read-only commit, a torn frame dropping its transaction and all later ones,
appended frames becoming durable with the next commit, reset discarding frames, and stale frames
from a crashed generation never being replayed.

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

---

## 7. Implementation status (2026-11-30, updated 2026-12-01)

> **Update 2026-12-01 (merged to `master`):** re-architecture issues 1 and 2 below are resolved.
> Read transactions run concurrently and lock-free through `Tx` handles (`2e42780`, `0e02be6`;
> see `concurrent-readers-plan.md` phases 1–4); only a DDL write (`begin_write(exclusive)`)
> drains readers, which is the schema gate. `cql/native` runs up to
> `max_in_flight_per_connection` (128) requests per connection (`1e85fd3`; see
> `native-request-concurrency-plan.md`). The "one transaction at a time" deviation below is
> therefore historical. Still open: the "Not yet done" list below, and concurrent-readers
> phase 5 (retained-version cap and reader restart). The durable-write numbers in the table
> predate request concurrency and should be re-measured.

Branch `group-commit`: Phases 1–4 are implemented: `55c6a9b` (config, versioned cache, read
transactions), `c776994` (group commit), `710fb70` (pager-owned flush loop). The single-fsync
WAL was merged earlier.

### Deviations from §2

- **One transaction at a time, still.** A reader runs exclusively, like a writer, so the pager
  holds the active transaction's snapshot itself (`tx_snap`) instead of threading a snapshot
  handle through every page access (see re-architecture issue 1). The rules of §2.1 still hold:
  readers read the durable snapshot and never wait for an fsync. Writers release the lock before
  the fsync, so a reader waits only for other transactions' in-memory work and their cache misses.
- **Transactions declare their mode.** A transaction is `TxMode::Read` or `Write` at begin. SELECT
  and the iterator / blob short transactions are reads; everything else is a write.
- **DDL keeps the lock until durable** (`Transaction::hold_lock_until_durable`) instead of
  versioning `engine.schema`. DDL is rare.
- **Eviction is a batch sweep with a second-chance bit** (down to 7/8 of `page_cache_pages`) rather
  than a CLOCK hand. Writers copy each page on first access.
- **Not yet done:**
  - flush-failure poisoning (I/O errors still assert);
  - `group_commit_max_wait_us` / `min_batch_tx`;
  - `commit_mode` sync/periodic switch;
  - `max_retained_version_bytes` and reader restarts (they only matter once readers run
    concurrently);
  - `checkpoint_wal_bytes`;
  - incremental checkpoint.

### Measured (Ryzen 5 9600X, cassandra-stress natively over Docker host networking)

`tmpfs` is `/tmp`; `disk` is btrfs on the Crucial P3 NVMe. The baseline is `master` at `9d33b5a`,
which already has the single-fsync WAL but still checkpoints every commit.

| Run | baseline | + cache, config fix (`55c6a9b`) | + group commit (`710fb70`) |
|---|---|---|---|
| tmpfs write, 16 threads | 19.5k op/s, p50 0.8 ms | 27.4k, p50 0.5 ms | 24.3k–28.7k, p50 0.5 ms |
| tmpfs read, 16 threads | 28.1k, p50 0.4 ms | 29.6k | 25.5k–33.3k, p50 0.5 ms |
| disk write, 16 threads (driver default connections) | **180 op/s, p50 87 ms** | 512, p50 30 ms | **2.1k, p50 7.5 ms** |
| disk write, 16 threads, 16 connections | — | — | **3.9k, p50 3.9 ms** |
| disk write, 64 threads, 64 connections | — | — | **10.7k, p50 5.3 ms** |
| disk read, 16 threads | — | — | 31.3k, p50 0.4 ms |

- tmpfs runs vary by about ±15% between identical runs; the stress client is the limit there.
- Server-side counters on the 16-thread disk run:
  - flush (WAL write + fsync) 1.9 ms;
  - batch 4.0 tx (12 tx at 64 connections);
  - writer body under the lock **6 µs**;
  - no lock contention.

### Re-architecture issues found

1. **Lock-free concurrent readers.** `rpage` / `rwpage` take only a `Pager&`. The btree, blob,
   iterator and engine layers pass a bare `Pager*` (46 sites in 12 files), and iterators open their
   own short transactions. Letting several readers run at once, each at its own snapshot, means
   threading a transaction/snapshot handle through all of them. The pager side (version chains,
   `min_active_snap`) is ready for it.
2. **Per-connection request serialization in `cql/native`.** `connection_loop` reads one envelope
   and awaits its handler before reading the next, although CQL allows many streams in flight
   per connection. Group commit therefore batches across *connections*, not requests: with the
   driver's default connection count, 16 client threads give batches of ~4 and 2.1k op/s. One
   connection per thread gives 3.9k; 64 gives 10.7k.
   - Fix: handle envelopes concurrently per connection (bounded in-flight count; responses
     are already tagged by stream; serialized frame writes; drain before close).
   - That is the single largest remaining win for durable writes.
