- Pack small rows and trees into shared pages. Every row, static row and tree takes whole pages, so
  most of each is unused. The cost is in the page cache (it counts pages), the db file, the WAL
  (whole-page frames) and checkpoints.
    - Measured: `cassandra-stress` with 400k rows of a few hundred bytes at most fills a 1.7 GB db
      file. The default cache of 65536 pages holds a sixth of the rows; a cache that holds them all
      raises random reads from 11.7k to 20k/s and cuts server CPU per read from 95 to 53 us.
    - Rows: each is a `blob::create_paged_dynamic` page of its own
      (`cql/engine/storage/rows.cpp`). Either store rows as B-tree leaf values, with
      large ones in the tree's overflow pages, or put rows in slotted heap pages addressed by (page, slot).
      Inline saves the extra page read per row, but puts fewer rows in a leaf and moves rows on
      splits, which index entries that point at a row's page must follow.
    - Partitions with clustering keys: each has a B-tree of its own with a header page and a root
      page, so a partition of one row takes three pages. Keep the header beside the partition entry,
      and small partitions inline.
    - Changes the storage format. Benchmark cache hit rate, file and WAL size, and point reads,
      updates and partition scans, with rows of about 100 B, 1 KB and over a page.
- Default page cache size from the memory available, not a fixed 65536 pages (`--page-cache-pages`)
- BTree prefix optimization: extend the BTree API to avoid serializing the full key
    - Keys use the same serialization as column values, compared by a type-aware comparator policy on
      `VarlenKeyPolicy` (`core/btree/btree.policy.cppm`). This deliberately gives up the
      byte-lexicographic prefix optimizations, which plexdb does not implement today anyway
      (separators are full key copies).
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
- Cache parsed statements and their plans for unprepared queries
- Thread-per-shard: see `docs/multithreading-prep-plan.md`.
- Pager commit pipeline:
    - flush failure poisons the pager instead of asserting on an I/O error
    - `commit_mode = sync | group | periodic`. Periodic acknowledges writers once their versions
      are published and flushes every `periodic_sync_ms` (readers then see unflushed data). That is
      Cassandra's default semantics and the only like-for-like comparison against it on a real
      disk; a crash loses up to `periodic_sync_ms` of acknowledged writes.
    - `max_retained_version_bytes`: cap the memory old versions pinned by long readers can hold;
      past it the oldest reader restarts on a fresh snapshot
    - grow the WAL off the commit path: `wal::grow` zero-fills and syncs inside a flush
- CQL native protocol: v3/v4 responses are never LZ4-compressed (requests are decompressed).
- CQL: server-side request timeouts (`read_request_timeout`, `write_request_timeout`). No request
  ever times out, so clients never see ReadTimeout or WriteTimeout.
- CQL: let a client read a large result as of one moment (an extension to Cassandra's semantics).
  Each page reads the newest data, so only a result that fits in one page is consistent.
    - Opt in per query, e.g. through the protocol's custom payload, so drivers and other queries
      behave as before.
    - Either keep the snapshot open between pages, or stream the result from one snapshot as the
      client takes it. Streaming needs no state between requests, but does not fit the
      protocol's one response per request.
    - A client may never ask for the next page: limit the snapshot's age and the memory its old
      versions hold (`max_retained_version_bytes`), and fail the next page with a clear error once it
      is gone. Never continue on a newer snapshot.
    - Snapshots do not survive a restart, so a paging state must name the one it belongs to.
- Avoid storing pager pointer per btree/blob
- avoid allocation in iterator
- COMPACT STORAGE: deprecated Cassandra 2.x wire format; currently accepted and ignored
- @perf Patch-supplied diff for collection-index maintenance. `update_indexes` diffs
  old/new column values element-by-element (O(n+m) on the nested loop in
  `cql/engine/storage/indexes.cpp`).

# Dev notes
- Signal cannot interrupt in-progress `event_loop::run` startup calls (pager init, engine init) — the event loop does not watch the signal notifier until the `event_loop::Interrupt` is created, so a signal during e.g. a slow WAL recovery queues but does not abort the operation
