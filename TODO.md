- Pager algorithm insert/delete should be modified for varlen key case to use two passes which avoids pre-emptive splitting
- BTree prefix optimization: extend the BTree API to avoid serializing the full key
    - Keys use the same serialization as column values, compared by a type-aware comparator policy on
      `VarlenKeyPolicy` (`core/btree/btree.policy.cppm:84,98`). This deliberately gives up the
      byte-lexicographic prefix optimizations, which plexdb does not implement today anyway
      (separators are full key copies, `core/btree/btree.types.cppm:24`).
    - Prefix compression (front-code shared leading bytes of adjacent leaf keys) and separator
      suffix truncation (store only the shortest distinguishing prefix in internal-node
      separators) both shrink internal nodes → higher fanout → shallower tree → fewer page
      reads. Both need only the ability to compare/store a *partial* key, so the BTree API must
      stop assuming a separator is a full serialized key.
    - Byte-level (memcmp + order-preserving encoding, à la RocksDB/CockroachDB) truncates to the
      exact distinguishing byte; column-level (type-aware comparator, à la PostgreSQL PG-12
      attribute suffix truncation) can only drop whole trailing key columns. Byte-level packs
      tighter when individual column values are long and share prefixes.
    - Tradeoff to benchmark: memcmp-over-encoded-bytes comparison cost + order-preserving codec
      complexity (the `key.cppm` surface) vs. type-aware comparator cost on the hot path +
      weaker (column-granular) truncation. Need a key-comparison microbench and an
      internal-node-fanout/tree-depth measurement on representative composite keys (long text
      prefixes, wide clustering keys) before choosing.
    - Conformance constraint on any memcmp path: the order-preserving encoding must reproduce
      Cassandra's `AbstractType.compare` per clustering type, including the non-lexicographic
      ones — `timeuuid` by embedded timestamp (not raw bytes), `decimal`/`varint` numerically,
      `float`/`double` sign-magnitude. That codec is the cost the type-aware comparator avoids; a
      prefix-optimized memcmp path must pay it back.
- BTree hybrid comparator model: once the API no longer serializes full keys, allow the
  comparator policy to be chosen per table/index (`VarlenKeyPolicy`'s comparator is already a
  stateful template parameter). E.g. memcmp + order-preserving encoding for tables whose keys
  are long and prefix-heavy (best fanout), type-aware wire-format keys elsewhere (format
  unification, memcpy key projection). Also covers a PostgreSQL-style abbreviated-key fast path
  (fixed-width proxy compared first, full comparator on tie). Gated on the same benchmarks as
  the prefix-optimization item; only worth the two-path complexity if a workload shows one
  policy is not uniformly best.
- Proper prepared (and non-prepared) query caching
- Thread-per-shard: see `docs/multithreading-prep-plan.md`.
- Pager commit pipeline:
    - flush failure poisons the pager instead of asserting on an I/O error
    - `group_commit_max_wait_us` / `group_commit_min_batch_tx`, for IOPS-limited devices at low
      concurrency (every µs of wait is added to every write's p50)
    - `commit_mode = sync | group | periodic`. Periodic acknowledges writers once their versions
      are published and flushes every `periodic_sync_ms` (readers then see unflushed data). That is
      Cassandra's default semantics and the only like-for-like comparison against it on a real
      disk; a crash loses up to `periodic_sync_ms` of acknowledged writes.
    - `max_retained_version_bytes`: cap the memory old versions pinned by long readers can hold;
      past it the oldest reader restarts on a fresh snapshot
    - checkpoint by WAL size (`checkpoint_wal_bytes`) as well as by transaction count
    - stats: flush, commit-wait and checkpoint durations
- CQL native protocol: result paging. `result_page_size` is read but every result is returned in
  one page and `paging_state` is rejected (`native.cpp` handle_query / handle_execute).
- CQL native protocol: request tracing (envelope flag 0x02) is ignored; responses carry no tracing id.
- CQL native protocol: v3/v4 responses are never LZ4-compressed (requests are decompressed).
- `system.local` reports 127.0.0.1 for rpc/broadcast/listen addresses regardless of the bound interface.
- Write timestamps: per-cell timestamp reconciliation and timestamped (range) tombstones, so
  `USING TIMESTAMP` and client default timestamps can be honoured instead of rejected / treated
  as arrival time.
- Partition BTree is keyed by token only (`schema.cppm` PartitionBTree): key by (token, pk bytes)
  so distinct partition keys with colliding tokens stay separate.
- Avoid storing pager pointer per btree/blob
- avoid allocation in iterator
- immutability check for cql frozen type
- COMPACT STORAGE: deprecated Cassandra 2.x wire format; currently accepted and ignored
- @perf Patch-supplied diff for collection-index maintenance. `update_indexes` diffs
  old/new column values element-by-element (O(n+m) on the nested loop in
  `engine.cpp`).
- `CUSTOM INDEX ... USING '...'` (SASI/SAI) and per-index `WITH OPTIONS`.** SASI and SAI
  are Cassandra-internal index implementations whose on-disk format and query semantics
  are tied to specific JVM-side data structures. Replicating them duplicates the role of
  the built-in B-tree index plus the collection indexes already in place, while adding
  large surface area for a single test category. Return `Invalid` with a clear error
  message and refuse the statement.
- Conditional BATCH and standalone LWT (`IF` on UPDATE / DELETE). Compare-and-swap
  semantics modeled on Paxos consensus. The unconditional Phase 9 path covers every
  unblocked BATCH test; LWT only unblocks a small number of conformance tests that all
  depend on multi-replica semantics plexdb is not designed for. Returning
  `assert_not_implemented` is the agreed behavior; standalone LWT applies the same
  rationale to single-statement `UPDATE … IF` / `DELETE … IF`.


# Dev notes
- aio proper separation between ownership, caller passes ring/ctx and arena
- Signal cannot interrupt in-progress `aio::drive` startup calls (pager init, engine init) — the signal notifier fd is not registered with `io_poll` until `create_notifier_consumer` is called, so a signal during e.g. a slow WAL recovery queues but does not abort the operation
- correlation or guarantees of primary key -> node mapping could improve conflict avoidance
