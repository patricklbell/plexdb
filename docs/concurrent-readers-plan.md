# Concurrent readers: a transaction handle for page access

The pager already keeps immutable committed page versions and gives each reader a snapshot
(`group-commit-plan.md` §2). What it cannot do yet is run **several transactions at once**, because
the active transaction's state (`tx_mode`, `tx_snap`, private pages) lives on `Pager`. Page
access (`rpage(Pager&, idx)`) finds "the" transaction implicitly.

Goal:
- Readers run concurrently with each other and with the writer, each at its own snapshot, and
  never take the lock.
- Writers stay one at a time, under a writer-only lock.

Gain:
- A read stops waiting for other transactions' bodies and **cache misses**. On a larger-than-cache
  dataset, reads today are effectively queue depth 1 (~100 µs per NVMe miss, so ~10k misses/s);
  concurrent readers let misses overlap.
- In mixed workloads, reads stop queuing behind writers.

---

## 1. Options for "which transaction is this access in?"

| Option | How | Verdict |
|---|---|---|
| Ambient current transaction (thread- or fiber-local) | `rpage(pager, idx)` looks up the current tx | **No.** Coroutines interleave on one thread, so a thread-local is wrong across suspensions. The fiber state that could carry it only exists in Tracy builds (`coroutine::fiber::enabled`), and implicit context hides which snapshot code reads |
| Raw pointer to the transaction state | `rpage(TxState*, idx)` | Works, but `deferred_tx` and results move transactions around, so a pointer needs stable storage, and use-after-end is silent |
| **Handle** | `rpage(pager::Tx, idx)` where `Tx = {Pager*, slot, generation}` | **Recommended.** Copyable POD, safe to store in cursors, iterators and results, no lifetime coupling, stale use asserts. It is the "handle into a per-thread pager" idea, and stays correct if a thread ever holds more than one pager |

```cpp
// pager-owned, one per active transaction
struct TxState {
    TxMode                       mode;
    U64                          snap;         // reader: durable_seq at begin
    U64                          base_seq;     // writer: visible_seq at begin
    U64                          reader_ticket;
    DynamicMap<U64, PrivatePage> pages;        // writer private copies
    bool                         hold_lock_until_durable;
    U32                          generation;
};

struct Tx {                // value handle, 16 bytes
    Pager* pager = nullptr;
    U32    slot  = 0;
    U32    generation = 0;
};

Tx                begin_read(Pager& p);                        // never waits
coroutine::Task<Tx> begin_write(Pager& p, WriteOptions opts);  // waits for the writer lock
coroutine::Task<> commit(Tx tx);
void              rollback(Tx tx);

coroutine::Task<const U8*> rpage(Tx tx, U64 idx);
coroutine::Task<U8*>       rwpage(Tx tx, U64 idx);
coroutine::Task<U64>       new_page(Tx tx);
coroutine::Task<>          delete_page(Tx tx, U64 idx);
```

`pager::Transaction` stays as the RAII wrapper that owns a `Tx`, so `begin` / `commit` / `rollback`
call sites keep their shape.

## 2. Binding long-lived structures to a transaction

The difficulty is not the pager. It is that page access is reached through structures that
outlive a transaction:

| Holder of `Pager*` today | Lifetime | Change |
|---|---|---|
| `BTreePaged` inside `schema::Table` / index entries (`engine.schema`) | process | stores an **unbound** tree (`tx` empty); code calls `btree::bind(table->btree, tx)`, which copies a 24-byte POD. ~50 use sites (`engine.cpp` 32, `it.cpp` 14, `schema.cpp` 4) |
| `BlobStaticPaged` / `BlobDynamicPaged` / `BlobCursor` | one operation | hold `Tx` instead of `Pager*`; `create_cursor(tx, page)` |
| `RowIterator` / `ColumnIterator` | one request (may outlive `engine::execute` through `deferred_tx`) | hold `Tx`. Delete the **`own_tx` pattern** (33 sites in `it.cpp`, 6 in `blob.cppm`): an iterator always runs in its request's transaction, never opening a short one per step. Today a multi-step iteration can span several transactions, which is a consistency bug that this removes |
| `Engine::pager`, `schema::load(…, Pager*)` | process | unchanged: the shared pager. Transactions begin from it |

The `btree.paged.detail` accessors (`read_node`, `update_node`, `read_header`, …) become one-line
changes (`b.pager` → `b.tx`). The btree algorithms are untouched.

## 3. Pager changes

- **Per-transaction state moves into `TxState` slots** (a small free-listed array). `Pager` keeps
  the shared state: the cache, `visible_seq` / `durable_seq`, batches, the flusher, a writer lock
  and the reader registry.
- **Reader registry:** an intrusive list in start order. `min_active_snap` is the front reader's
  snap (or `durable_seq` when there are none). That is O(1) to begin, end and query.
- **Reclamation.** Readers now hold raw pointers into versions while others run, so eviction and
  version trimming may no longer free immediately:
  - a freed version is **retired** with the current reader ticket;
  - it is released once every reader that began before it has ended (front reader's ticket >
    retire ticket).
  - This is epoch-based reclamation over the list that already exists. Writers are unaffected:
    they read through private copies taken synchronously.
- **Eviction runs at any suspension point** (the "only between transactions" rule goes). The
  checkpoint's eviction pause becomes a retire-list hold too.
- **Long readers:** `max_retained_version_bytes` (plan §3) starts to matter. Past it, the oldest
  reader is restarted on a fresh snapshot (point reads restart cheaply; a scan resumes from its
  last key).

## 4. Engine state outside the pager

With readers no longer excluded by the lock, `hold_lock_until_durable` stops protecting
`engine.schema` from them.

- **Step 1 (simple): schema gate.** Readers take a shared gate at begin, which costs nothing
  unless a DDL is pending; DDL takes it exclusively, draining readers. DDL is rare, so the cost is
  a brief read stall per DDL.
- **Step 2 (if DDL frequency ever matters): versioned schema.** DDL publishes an immutable schema
  copy tagged with its commit `seq`. Readers pin the newest copy with `seq ≤ snap`, and old copies
  are reclaimed by the same reader tickets.

Everything else the read path touches must be read-only or synchronous (no suspension between its
read and write): `cached_virtual_rows`, the prepared cache, statistics. Audit these once.

## 5. Phases

| Phase | Change | Risk |
|---|---|---|
| 1 | `TxState` slots + `Tx` handle; `rpage(Tx, …)` etc.; keep the exclusive lock, so behaviour is identical | low (mechanical) |
| 2 | bind btrees / blobs / iterators to `Tx`; delete `own_tx`; results keep their `Tx` alive | medium (~100 sites, mechanical) |
| 3 | reader registry, retire list, eviction at any point | **high**: pointer lifetime |
| 4 | readers skip the lock; writer-only lock; schema gate | medium |
| 5 | retained-version cap and reader restart | low |

Phases 1–2 can land independently of everything else and are most of the diff. Phases 3–4 are
the risky core, so they get dedicated tests:
- a reader suspended on a cache miss while writers commit, flush and checkpoint still sees
  `S(snap)` and its pointers stay valid (manual io ctx, `page_cache_pages = 1`);
- interleaved readers at different snapshots;
- a reader across a DDL waits on the gate;
- a stress test of random reader/writer interleavings checked against a model.

This composes with `native-request-concurrency-plan.md`. That plan supplies many concurrent
requests per connection; this one lets their reads proceed in parallel instead of serializing on
the pager lock.
