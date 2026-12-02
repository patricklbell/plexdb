module;
#include <plexdb/macros/macros.h>
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

static_assert(PLEXDB_ARCH_LITTLE_ENDIAN, "storage format assumes little-endian byte order");

module plexdb.pager;

import plexdb.base;
import plexdb.os;
import plexdb.plugin;
import plexdb.aio;
import plexdb.threads;
import plexdb.arena;

// Every committed write gets a sequence number; S(n) is the state after commits 1..n.
// Committed page versions are never modified: a writer works on private copies that become new
// versions at commit, readers select the newest version at or below their snapshot, and a
// flush only advances durable_seq. A writer leaves the writer lock once its versions are in
// the open batch; the flush loop writes each batch with one WAL commit.
namespace plexdb::pager {
    static void rollback_transaction(Pager& pager);

    // ========================================================================
    // plugin instrumentation
    // ========================================================================
    static plugin::Producer pager_producer{"otlp.db.pager"};

    static plugin::Stat stat_tx_committed{&pager_producer, "transaction.committed", plugin::StatType::Counter};
    static plugin::Stat stat_tx_rolled_back{&pager_producer, "transaction.rolled_back", plugin::StatType::Counter};
    static plugin::Stat stat_checkpoint{&pager_producer, "checkpoint.executed", plugin::StatType::Counter};
    static plugin::Stat stat_cache_hit{&pager_producer, "cache.hit", plugin::StatType::Counter};
    static plugin::Stat stat_cache_miss{&pager_producer, "cache.miss", plugin::StatType::Counter};
    static plugin::Stat stat_cache_evicted{&pager_producer, "cache.evicted", plugin::StatType::Counter};
    static plugin::Stat stat_cache_pages{&pager_producer, "cache.pages"};
    static plugin::Stat stat_cache_versions{&pager_producer, "cache.versions"};
    static plugin::Stat stat_commit_batch_tx{&pager_producer, "commit.batch_tx"};
    static plugin::Stat stat_commit_batch_pages{&pager_producer, "commit.batch_pages"};
    static plugin::Stat stat_commit_coalesced{&pager_producer, "commit.coalesced_pages", plugin::StatType::Counter};

    // ========================================================================
    // page versions
    // ========================================================================
    // Nodes come from the pager's arena and are reused; there are never more than the peak
    // number of versions. Page buffers are allocated individually so a transient peak (a large
    // transaction, a long reader) is returned once its spares exceed MAX_SPARE_PAGES.
    static constexpr U64 MAX_SPARE_PAGES = 1024;

    static VersionNode* alloc_version(Pager& pager, U64 seq, bool zero) {
        VersionNode* node = pager.free_versions.top;
        if (node) {
            pop_front(pager.free_versions);
        } else {
            node             = arena::push_array_no_zero<VersionNode>(pager.arena, 1);
            node->value.data = nullptr;
        }
        if (node->value.data == nullptr) {
            node->value.data = zero ? os::allocate_zero(pager.header.page_size) : os::allocate(pager.header.page_size);
        } else {
            pager.spare_pages--;
            if (zero) {
                os::memory_zero(node->value.data, pager.header.page_size);
            }
        }
        node->value.seq = seq;
        node->next      = nullptr;
        pager.version_count++;
        return node;
    }

    static void free_version(Pager& pager, VersionNode* node) {
        if (pager.spare_pages < MAX_SPARE_PAGES) {
            pager.spare_pages++;
        } else {
            os::deallocate(node->value.data);
            node->value.data = nullptr;
        }
        push_front(pager.free_versions, node);
        pager.version_count--;
    }

    static void deallocate_pages(PageVersions& versions) {
        for (VersionNode* node = versions.top; node; node = node->next) {
            os::deallocate(node->value.data);
            node->value.data = nullptr;
        }
    }

    static void free_versions(Pager& pager, PageVersions& versions) {
        while (VersionNode* node = versions.top) {
            pop_front(versions);
            free_version(pager, node);
        }
    }

    static VersionNode* newest(const PageCacheEntry& entry) {
        return entry.versions.top;
    }

    // the oldest snapshot any reader can select a version for
    static U64 min_active_snap(const Pager& pager) {
        return pager.readers.length > 0 ? pager.readers.head->value->snap : pager.durable_seq;
    }

    // An evicted entry's versions may still be pointed at by readers that began before the
    // eviction, so they are freed once every such reader has ended.
    static void retire_versions(Pager& pager, PageVersions& versions) {
        if (pager.readers.length == 0) {
            free_versions(pager, versions);
            return;
        }
        push_back(pager.retired, RetiredVersions{.versions = versions, .ticket = pager.reader_ticket});
        versions = {};
    }

    static void release_retired(Pager& pager) {
        U64 oldest = pager.readers.length > 0 ? pager.readers.head->value->ticket : MAX_U64;
        for (U64 i = 0; i < pager.retired.length;) {
            if (pager.retired[i].ticket < oldest) {
                free_versions(pager, pager.retired[i].versions);
                pager.retired[i] = pager.retired[pager.retired.length - 1];
                pop_back(pager.retired);
            } else {
                i++;
            }
        }
    }

    static VersionNode* version_at(const PageCacheEntry& entry, U64 snap) {
        VersionNode* node = entry.versions.top;
        while (node && node->value.seq > snap) {
            node = node->next;
        }
        return node;
    }

    // drops versions older than the newest one visible at `min_snap`; no snapshot can select them
    static void trim_versions(Pager& pager, PageCacheEntry& entry, U64 min_snap) {
        VersionNode* keep = version_at(entry, min_snap);
        if (!keep) {
            return;
        }
        VersionNode* node = keep->next;
        keep->next        = nullptr;
        while (node) {
            VersionNode* next = node->next;
            entry.versions.length--;
            free_version(pager, node);
            node = next;
        }
    }

    static void release_private_pages(Pager& pager) {
        for (auto& pair : pager.tx_pages) {
            free_version(pager, pair.second.node);
        }
        clear(pager.tx_pages);
    }

    // @note nodes and reader states are the arena's, released with the pager
    static void free_cache(Pager& pager) {
        for (auto& pair : pager.tx_pages) {
            os::deallocate(pair.second.node->value.data);
        }
        for (U64 i = 0; i < pager.retired.length; i++) {
            deallocate_pages(pager.retired[i].versions);
        }
        for (auto& pair : pager.page_cache) {
            deallocate_pages(pair.second.versions);
        }
        deallocate_pages(pager.free_versions);
        pager.spare_pages = 0;
        clear(pager.tx_pages);
        clear(pager.retired);
        clear(pager.reader_states);
        clear(pager.free_reader_slots);
        clear(pager.page_cache);
        pager.free_versions = {};
        pager.version_count = 0;
    }

    // sweeps the cache down to 7/8 of its limit; a referenced entry gets a second chance
    static void evict_if_needed(Pager& pager) {
        U64 limit = pager.config.page_cache_pages;
        // @note a checkpoint holds pointers into cached versions across suspensions
        if (length(pager.page_cache) <= limit || pager.checkpoint_in_progress) {
            return;
        }
        ZoneScopedN("pager::evict");
        U64 target   = limit - limit / 8;
        U64 min_snap = min_active_snap(pager);

        threads::Scope sc        = threads::scratch();
        U64            max_evict = length(pager.page_cache);
        U64*           evict     = arena::push_array_no_zero<U64>(*sc.arena, max_evict);

        for (U64 pass = 0; pass < 2 && length(pager.page_cache) > target; pass++) {
            U64 evict_count = 0;
            U64 remaining   = length(pager.page_cache);
            for (auto& pair : pager.page_cache) {
                if (remaining - evict_count <= target) {
                    break;
                }
                PageCacheEntry& entry = pair.second;
                trim_versions(pager, entry, min_snap);
                bool pinned = entry.versions.length > 1 || newest(entry)->value.seq > min_snap || find(pager.tx_pages, pair.first) != nullptr;
                if (pinned) {
                    continue;
                }
                if (entry.referenced) {
                    entry.referenced = false;
                    continue;
                }
                evict[evict_count++] = pair.first;
            }
            for (U64 i = 0; i < evict_count; i++) {
                PageCacheEntry* entry = find(pager.page_cache, evict[i]);
                retire_versions(pager, entry->versions);
                remove(pager.page_cache, evict[i]);
            }
            plugin::stat(stat_cache_evicted, evict_count);
        }
        plugin::stat(stat_cache_pages, length(pager.page_cache));
        plugin::stat(stat_cache_versions, pager.version_count);
    }

    // ========================================================================
    // internal helpers
    // ========================================================================
    static coroutine::Task<> read_header(Pager& pager) {
        co_await aio::file_read(
            *pager.file_io_ctx,
            pager.file,
            Rng1U64{
                .start = pager.base_offset,
                .end   = pager.base_offset + sizeof(pager.header),
            },
            &pager.header
        );
        pager.durable_header = pager.header;
    }

    coroutine::Task<Header> create(aio::FileIOContext& file_io_ctx, os::Handle file, U64 page_size, U64 base_offset) {
        assert_true(sizeof(Header) <= page_size, "header does not fit in root page");

        Header header{
            .magic      = HEADER_MAGIC,
            .version    = HEADER_CURRENT_VERSION,
            .page_size  = page_size,
            .page_count = 1, // header page
            .root_page  = MAX_U64,
        };

        os::file_resize_zero(file, base_offset + header.page_count * header.page_size);
        co_await aio::file_write(file_io_ctx, file, Rng1U64{.start = base_offset, .end = base_offset + sizeof(header)}, &header);

        co_return header;
    }

    // ========================================================================
    // waiting
    // ========================================================================
    static coroutine::Task<> wait_on(Deque<std::coroutine_handle<>>& waiters) {
        Deque<std::coroutine_handle<>>::Node node{};
        co_await coroutine::Awaitable{
            [w = &waiters, n = &node](std::coroutine_handle<> h) { n->value = h; push_back(*w, n); },
            []() {},
            [w = &waiters, n = &node]() {
                remove(*w, n);
            }
        };
    }

    static void wake_all(Deque<std::coroutine_handle<>>& waiters) {
        while (waiters.length > 0) {
            auto h = *front(waiters);
            pop_front(waiters);
            h.resume();
        }
    }

    static coroutine::Task<> wait_durable(Pager& pager, U64 seq) {
        if (pager.durable_seq >= seq) {
            co_return;
        }
        Deque<DurableWaiter>::Node node{};
        co_await coroutine::Awaitable{
            [p = &pager, n = &node, seq](std::coroutine_handle<> h) { n->value = DurableWaiter{.handle = h, .seq = seq}; push_back(p->durable_waiters, n); },
            []() {},
            [p = &pager, n = &node]() {
                remove(p->durable_waiters, n);
            }
        };
    }

    static void wake_durable(Pager& pager) {
        DynamicArray<std::coroutine_handle<>> ready;
        auto*                                 node = pager.durable_waiters.head;
        while (node) {
            auto* next = node->next;
            if (node->value.seq <= pager.durable_seq) {
                remove(pager.durable_waiters, node);
                push_back(ready, node->value.handle);
            }
            node = next;
        }
        for (U64 i = 0; i < ready.length; i++) {
            ready[i].resume();
        }
    }

    // ensures the cache holds a committed version of `idx`, loading the durable copy on a miss
    // @note the durable copy is correct for every active snapshot: an entry is only evicted once
    // nothing newer than the oldest snapshot exists, and wal_index only holds durable frames
    static coroutine::Task<> ensure_cached(Pager& pager, U64 idx) {
        if (find(pager.page_cache, idx)) {
            plugin::stat(stat_cache_hit, 1);
            co_return;
        }
        plugin::stat(stat_cache_miss, 1);
        ZoneScopedNC("pager::page_miss", 0xC0A040);
        ZoneValue(idx);

        VersionNode* node   = alloc_version(pager, 0, false);
        U8*          data   = node->value.data;
        bool         loaded = false;
        if (pager.wal) {
            if (wal::FrameRef* ref = find(pager.wal.wal_index, idx)) {
                // @note counted so a checkpoint does not reset the WAL under an in-flight read
                pager.wal_reads_in_flight++;
                co_await wal::read_frame(pager.wal, *pager.file_io_ctx, idx, *ref, data);
                pager.wal_reads_in_flight--;
                if (pager.wal_reads_in_flight == 0) {
                    wake_all(pager.wal_read_waiters);
                }
                loaded = true;
            }
        }
        if (!loaded) {
            U64 offset = pager.base_offset + pager.header.page_size * idx;
            co_await aio::file_read(*pager.file_io_ctx, pager.file, Rng1U64{.start = offset, .end = offset + pager.header.page_size}, data);
        }

        // @note a concurrent load of the same page may have finished first
        if (find(pager.page_cache, idx)) {
            free_version(pager, node);
            co_return;
        }
        PageCacheEntry& entry = insert(pager.page_cache, idx, PageCacheEntry{});
        push_front(entry.versions, node);
    }

    // a write transaction's private copy of `idx`; every access in the transaction returns it
    static coroutine::Task<U8*> writer_page(Pager& pager, U64 idx, bool write) {
        if (PrivatePage* page = find(pager.tx_pages, idx)) {
            page->dirty |= write;
            co_return page->node->value.data;
        }
        co_await ensure_cached(pager, idx);
        if (PrivatePage* page = find(pager.tx_pages, idx)) {
            page->dirty |= write;
            co_return page->node->value.data;
        }

        PageCacheEntry* entry = find(pager.page_cache, idx);
        entry->referenced     = true;
        VersionNode* node     = alloc_version(pager, 0, false);
        os::memory_copy(node->value.data, newest(*entry)->value.data, pager.header.page_size);
        insert(pager.tx_pages, idx, PrivatePage{.node = node, .dirty = write});
        co_return node->value.data;
    }

    // gives `idx` a zeroed, dirty private copy without reading it
    static void private_page_zeroed(Pager& pager, U64 idx) {
        if (PrivatePage* page = find(pager.tx_pages, idx)) {
            os::memory_zero(page->node->value.data, pager.header.page_size);
            page->dirty = true;
            return;
        }
        insert(pager.tx_pages, idx, PrivatePage{.node = alloc_version(pager, 0, true), .dirty = true});
    }

    // publishes the active writer's dirty pages as versions `seq`, adding them to `batch` if given
    // @note a version from the still-open batch is replaced in place: no snapshot can see it
    // (seq > durable_seq) and no writer holds it, so the batch writes one frame per page
    static void publish(Pager& pager, U64 seq, CommitBatch* batch) {
        U64 min_snap = min_active_snap(pager);
        for (auto& pair : pager.tx_pages) {
            if (!pair.second.dirty || pair.first >= pager.header.page_count) {
                free_version(pager, pair.second.node);
                continue;
            }
            PageCacheEntry* entry = find(pager.page_cache, pair.first);
            if (!entry) {
                entry = &insert(pager.page_cache, pair.first, PageCacheEntry{});
            }
            VersionNode* replaced = newest(*entry);
            if (batch && replaced && replaced->value.seq >= pager.open_batch_first_seq) {
                pop_front(entry->versions);
                free_version(pager, replaced);
                plugin::stat(stat_commit_coalesced, 1);
            }
            VersionNode* node = pair.second.node;
            node->value.seq   = seq;
            push_front(entry->versions, node);
            entry->referenced = true;
            trim_versions(pager, *entry, min_snap);
            if (batch) {
                insert(batch->pages, pair.first, node);
            }
        }
        clear(pager.tx_pages);
    }

    // @warn only use when wal is disabled
    static coroutine::Task<> commit_no_wal(Pager& pager, TArrayView<const wal::PageWrite> writes) {
        aio::FileIOContext& ctx = *pager.file_io_ctx;

        auto write_one = [&ctx, &pager](const wal::PageWrite& w) -> coroutine::Task<> {
            if (w.page_idx == MAX_U64) {
                co_await aio::file_write(ctx, pager.file, Rng1U64{.start = pager.base_offset, .end = pager.base_offset + sizeof(pager.header)}, w.data);
                co_return;
            }
            U64 offset = pager.base_offset + pager.header.page_size * w.page_idx;
            co_await aio::file_write(ctx, pager.file, Rng1U64{.start = offset, .end = offset + pager.header.page_size}, w.data);
        };
        co_await coroutine::when_all(writes, write_one);

        os::file_resize_zero(pager.file, pager.base_offset + pager.header.page_count * pager.header.page_size);
        co_await aio::file_sync(ctx, pager.file);
    }

    static wal::Sizing wal_sizing(const Config& config) {
        return wal::Sizing{.initial_bytes = config.wal_initial_bytes, .max_bytes = config.wal_max_bytes};
    }

    static coroutine::Task<> maybe_recover_wal(Pager& pager) {
        if (!pager.wal) {
            co_return;
        }
        aio::FileIOContext& ctx = *pager.file_io_ctx;
        wal::LoadResult     res = co_await wal::load(pager.wal, ctx, pager.header.page_size);
        assert_true_always(res != wal::LoadResult::Unsupported, "WAL was written by another format version: checkpoint it with the build that wrote it, or delete it if the database was shut down cleanly");
        assert_true_always(res != wal::LoadResult::Corrupt, "WAL is corrupt: committed records or its current header were damaged after they were written");
        if (res == wal::LoadResult::Empty) {
            co_await wal::create(pager.wal, ctx, pager.header.page_size);
            co_return;
        }
        // @note always reset, even with nothing committed, so a new generation never follows stale records
        if (length(pager.wal.wal_index) == 0) {
            co_await wal::reset(pager.wal, ctx);
            co_return;
        }

        U64 page_size = pager.header.page_size;
        {
            UniquePtr<U8> buf{os::allocate(page_size)};
            for (auto& pair : pager.wal.wal_index) {
                co_await wal::read_frame(pager.wal, ctx, pair.first, pair.second, buf.ptr);
                if (pair.first == MAX_U64) {
                    co_await aio::file_write(ctx, pager.file, Rng1U64{.start = pager.base_offset, .end = pager.base_offset + sizeof(Header)}, buf.ptr);
                } else {
                    U64 db_start = pager.base_offset + page_size * pair.first;
                    co_await aio::file_write(ctx, pager.file, Rng1U64{.start = db_start, .end = db_start + page_size}, buf.ptr);
                }
            }
        }

        co_await aio::file_sync(ctx, pager.file);
        co_await wal::reset(pager.wal, ctx);

        co_await read_header(pager);
        // truncate file to the page count recorded in the recovered header
        os::file_resize_zero(pager.file, pager.base_offset + pager.header.page_count * pager.header.page_size);
    }

    Pager::Pager(aio::FileIOContext* file_io_ctx, os::Handle file, const Header& header, Config config, U64 base_offset)
        : file_io_ctx(file_io_ctx)
        , file(file)
        , base_offset(base_offset)
        , config(config)
        , header(header)
        , durable_header(header) {
    }

    coroutine::Task<> init(Pager& p, aio::FileIOContext* file_io_ctx, os::Handle file, Config config, U64 base_offset) {
        p.file_io_ctx = file_io_ctx;
        p.file        = file;
        p.base_offset = base_offset;
        p.config      = config;
        co_await read_header(p);
    }

    coroutine::Task<> init(Pager& p, aio::FileIOContext* file_io_ctx, os::Handle file, os::Handle wal_file, Config config, U64 base_offset) {
        p.file_io_ctx = file_io_ctx;
        p.file        = file;
        p.base_offset = base_offset;
        p.config      = config;
        p.wal         = Wal{wal_file, wal_sizing(config)};
        co_await read_header(p);
        co_await maybe_recover_wal(p);
    }

    coroutine::Task<> init(Pager& p, aio::FileIOContext* file_io_ctx, os::Handle file, os::Handle wal_file, const Header& header, Config config, U64 base_offset) {
        p.file_io_ctx    = file_io_ctx;
        p.file           = file;
        p.base_offset    = base_offset;
        p.config         = config;
        p.header         = header;
        p.durable_header = header;
        p.wal            = Wal{wal_file, wal_sizing(config)};
        co_await wal::create(p.wal, *file_io_ctx, header.page_size);
    }

    coroutine::Task<> destroy(Pager& p) {
        assert_true(p.file_io_ctx != nullptr, "destroy requires file_io_ctx");
        assert_true(p.readers.length == 0, "pager destroyed with read transactions active");
        if (p.writer_active) {
            rollback_transaction(p);
        }
        while (p.flush_in_progress) {
            co_await wait_durable(p, p.visible_seq);
        }
        clear(p.flusher);
        free_cache(p);
        p.file_io_ctx = nullptr;
    }

    Pager::Pager(Pager&& other)
        : file_io_ctx(other.file_io_ctx)
        , file(other.file)
        , base_offset(other.base_offset)
        , config(other.config)
        , header(other.header)
        , saved_header(other.saved_header)
        , durable_header(other.durable_header)
        , header_in_write_set(other.header_in_write_set)
        , writer_active(other.writer_active)
        , writer_generation(other.writer_generation)
        , tx_waiters(move(other.tx_waiters))
        , visible_seq(other.visible_seq)
        , durable_seq(other.durable_seq)
        , open_batch(move(other.open_batch))
        , open_batch_first_seq(other.open_batch_first_seq)
        , wal_transaction_count(other.wal_transaction_count)
        , page_cache(move(other.page_cache))
        , tx_pages(move(other.tx_pages))
        , arena(move(other.arena))
        , free_versions(other.free_versions)
        , spare_pages(other.spare_pages)
        , version_count(other.version_count)
        , wal(move(other.wal)) {
        assert_true(!other.flush_in_progress && other.durable_waiters.length == 0, "pager moved during a flush");
        assert_true(other.readers.length == 0 && other.reader_states.length == 0, "pager moved with read transactions");
        other.file          = os::zero_handle();
        other.file_io_ctx   = nullptr;
        other.writer_active = false;
        other.version_count = 0;
    }

    Pager::~Pager() {
        assert_true(file_io_ctx == nullptr, "pager destroyed without destroy()");
    }

    Pager& Pager::operator=(Pager&& other) {
        if (this == &other) {
            return *this;
        }

        assert_true(file_io_ctx == nullptr, "pager overwritten without destroy()");
        assert_true(!other.flush_in_progress && other.durable_waiters.length == 0, "pager moved during a flush");

        file                  = other.file;
        base_offset           = other.base_offset;
        file_io_ctx           = other.file_io_ctx;
        config                = other.config;
        header                = other.header;
        saved_header          = other.saved_header;
        durable_header        = other.durable_header;
        header_in_write_set   = other.header_in_write_set;
        writer_active         = other.writer_active;
        writer_generation     = other.writer_generation;
        tx_waiters            = move(other.tx_waiters);
        visible_seq           = other.visible_seq;
        durable_seq           = other.durable_seq;
        open_batch            = move(other.open_batch);
        open_batch_first_seq  = other.open_batch_first_seq;
        wal_transaction_count = other.wal_transaction_count;
        page_cache            = move(other.page_cache);
        tx_pages              = move(other.tx_pages);
        arena                 = move(other.arena);
        free_versions         = other.free_versions;
        spare_pages           = other.spare_pages;
        version_count         = other.version_count;
        wal                   = move(other.wal);

        assert_true(other.readers.length == 0 && other.reader_states.length == 0, "pager moved with read transactions");
        other.file          = os::zero_handle();
        other.file_io_ctx   = nullptr;
        other.writer_active = false;
        other.version_count = 0;

        return *this;
    }

    // ========================================================================
    // internal transaction helpers
    // ========================================================================

    static void finish_transaction(Pager& pager) {
        evict_if_needed(pager);
        if (pager.tx_hold_lock_until_durable) {
            pager.exclusive_writer = false;
            wake_all(pager.reader_gate_waiters);
        }
        pager.writer_active              = false;
        pager.tx_hold_lock_until_durable = false;
        if (pager.tx_waiters.length > 0) {
            auto h = *front(pager.tx_waiters);
            pop_front(pager.tx_waiters);
            h.resume();
        }
    }

    static coroutine::Task<> begin_write(Pager& pager, bool exclusive) {
        if (pager.writer_active) {
            ZoneScopedNC("pager::tx_lock_wait", 0xC04040);
            TracyPlot("pager.tx_waiters", S64(pager.tx_waiters.length + 1));
            // Block scope ensures node outlives ~Awaitable (reverse construction order).
            Deque<std::coroutine_handle<>>::Node node{};
            co_await coroutine::Awaitable{
                [p = &pager, n = &node](std::coroutine_handle<> h) { n->value = h; push_back(p->tx_waiters, n); },
                []() {},
                [p = &pager, n = &node]() {
                    remove(p->tx_waiters, n);
                }
            };
        }
        pager.writer_active = true;
        pager.writer_generation++;
        pager.tx_hold_lock_until_durable = exclusive;
        if (exclusive) {
            pager.exclusive_writer = true;
            while (pager.readers.length > 0) {
                co_await wait_on(pager.readers_drained_waiters);
            }
        }
        pager.saved_header = pager.header;
        pager.tx_base_seq  = pager.visible_seq;
    }

    static coroutine::Task<Tx> begin_read(Pager& pager) {
        while (pager.exclusive_writer) {
            co_await wait_on(pager.reader_gate_waiters);
        }
        if (pager.free_reader_slots.length == 0) {
            auto* fresh = arena::push_array_no_zero<ReaderState>(pager.arena, 1);
            *fresh      = ReaderState{.slot = U32(pager.reader_states.length)};
            push_back(pager.reader_states, fresh);
            push_back(pager.free_reader_slots, fresh->slot);
        }
        U32 slot = pager.free_reader_slots[pager.free_reader_slots.length - 1];
        pop_back(pager.free_reader_slots);

        ReaderState& state = *pager.reader_states[slot];
        state.active       = true;
        state.snap         = pager.durable_seq;
        state.ticket       = ++pager.reader_ticket;
        state.header       = pager.durable_header;
        state.node.value   = &state;
        push_back(pager.readers, &state.node);
        co_return Tx{.pager = &pager, .slot = slot, .generation = state.generation};
    }

    static ReaderState& reader_state(Tx tx) {
        Pager& pager = *tx.pager;
        assert_true(tx.slot < pager.reader_states.length, "invalid transaction handle");
        ReaderState& state = *pager.reader_states[tx.slot];
        assert_true(state.active && state.generation == tx.generation, "transaction handle used after its transaction ended");
        return state;
    }

    static void end_read(Tx tx) {
        Pager&       pager = *tx.pager;
        ReaderState& state = reader_state(tx);
        remove(pager.readers, &state.node);
        state.active = false;
        state.generation++;
        push_back(pager.free_reader_slots, state.slot);
        release_retired(pager);
        evict_if_needed(pager);
        if (pager.readers.length == 0) {
            wake_all(pager.readers_drained_waiters);
        }
    }

    static void check_writer(Tx tx) {
        Pager& pager = *tx.pager;
        assert_true(tx.slot == WRITER_TX_SLOT, "operation requires a write transaction");
        assert_true(pager.writer_active, "no active write transaction");
        assert_true(tx.generation == 0 || tx.generation == pager.writer_generation, "write transaction handle used after its transaction ended");
    }

    // writes sealed batches until none is open: one WAL write and one fsync per batch
    static coroutine::Task<> flush_loop(Pager& pager) {
        ZoneScopedN("pager::flush");
        pager.flush_in_progress = true;
        while (pager.open_batch.tx_count > 0) {
            CommitBatch batch          = move(pager.open_batch);
            pager.open_batch           = CommitBatch{};
            pager.open_batch_first_seq = pager.visible_seq + 1;
            wake_all(pager.batch_space_waiters);

            // @note heap, not scratch: other transactions run while this suspends
            DynamicArray<wal::PageWrite> writes;
            for (auto& pair : batch.pages) {
                push_back(writes, wal::PageWrite{.page_idx = pair.first, .data = pair.second->value.data});
            }
            if (batch.has_header) {
                push_back(writes, wal::PageWrite{.page_idx = MAX_U64, .data = reinterpret_cast<const U8*>(&batch.header)});
            }

            // overrun: past wal_max_bytes, a checkpoint empties the WAL first; a single batch larger
            // than the maximum then grows it to fit
            if (!co_await wal::reserve(pager.wal, *pager.file_io_ctx, writes.length, false)) {
                ZoneScopedN("pager::checkpoint_wal_full");
                co_await checkpoint(pager);
                co_await wal::reserve(pager.wal, *pager.file_io_ctx, writes.length, true);
            }
            ZoneScopedNC("wal::commit (write,fsync)", 0x4040C0);
            ZoneValue(writes.length);
            co_await wal::commit(pager.wal, *pager.file_io_ctx, TArrayView<const wal::PageWrite>{writes.ptr, writes.length});

            pager.durable_seq = batch.max_seq;
            if (batch.has_header) {
                pager.durable_header = batch.header;
            }
            // versions this batch superseded are garbage once no reader snapshot predates it
            U64 min_snap = min_active_snap(pager);
            for (auto& pair : batch.pages) {
                if (PageCacheEntry* entry = find(pager.page_cache, pair.first)) {
                    trim_versions(pager, *entry, min_snap);
                }
            }
            plugin::stat(stat_commit_batch_tx, batch.tx_count);
            plugin::stat(stat_commit_batch_pages, length(batch.pages));
            wake_durable(pager);

            pager.wal_transaction_count += batch.tx_count;
            if (pager.wal_transaction_count >= pager.config.checkpoint_interval) {
                co_await checkpoint(pager);
            }
        }
        pager.flush_in_progress = false;
    }

    // @note owned by the pager, so a writer's commit waits only for its own batch
    static void start_flush(Pager& pager) {
        clear(pager.flusher);
        push_back(pager.flusher, flush_loop(pager));
        pager.flusher[0].resume();
    }

    static bool open_batch_full(const Pager& pager) {
        U64 bytes = length(pager.open_batch.pages) * pager.header.page_size;
        return pager.open_batch.tx_count >= pager.config.group_commit_max_batch_tx || bytes >= pager.config.group_commit_max_batch_bytes;
    }

    static coroutine::Task<> commit_transaction(Pager& pager) {
        assert_true(pager.writer_active, "no active write transaction");

        // @note gathering does not suspend so page state cannot change
        U64 dirty_count = 0;
        for (auto& pair : pager.tx_pages) {
            dirty_count += U64(pair.second.dirty && pair.first < pager.header.page_count);
        }
        U64 write_count = dirty_count + U64(pager.header_in_write_set);

        if (write_count == 0) {
            // a writer that wrote nothing may still have read commits that are not yet durable
            U64 base_seq = pager.tx_base_seq;
            release_private_pages(pager);
            finish_transaction(pager);
            co_await wait_durable(pager, base_seq);
            co_return;
        }

        if (!pager.wal) {
            threads::Scope             sc            = threads::scratch();
            wal::PageWrite*            write_storage = arena::push_array_no_zero<wal::PageWrite>(*sc.arena, write_count);
            TArrayView<wal::PageWrite> writes{write_storage, write_count};
            U64                        n = 0;
            for (auto& pair : pager.tx_pages) {
                if (pair.second.dirty && pair.first < pager.header.page_count) {
                    writes[n++] = wal::PageWrite{.page_idx = pair.first, .data = pair.second.node->value.data};
                }
            }
            if (pager.header_in_write_set) {
                writes[n++] = wal::PageWrite{.page_idx = MAX_U64, .data = reinterpret_cast<const U8*>(&pager.header)};
            }
            assert_true(n == write_count, "commit_transaction: dirty-page count changed between counting and gathering pass");
            co_await commit_no_wal(pager, writes);

            U64 seq                   = pager.visible_seq + 1;
            pager.visible_seq         = seq;
            pager.durable_seq         = seq;
            pager.durable_header      = pager.header;
            pager.header_in_write_set = false;
            publish(pager, seq, nullptr);
            finish_transaction(pager);
            plugin::stat(stat_tx_committed, 1);
            co_return;
        }

        while (open_batch_full(pager)) {
            co_await wait_on(pager.batch_space_waiters);
        }

        U64 seq = ++pager.visible_seq;
        publish(pager, seq, &pager.open_batch);
        if (pager.header_in_write_set) {
            pager.open_batch.header     = pager.header;
            pager.open_batch.has_header = true;
        }
        pager.header_in_write_set = false;
        pager.open_batch.tx_count++;
        pager.open_batch.max_seq = seq;

        bool hold_lock = pager.tx_hold_lock_until_durable;
        if (!hold_lock) {
            finish_transaction(pager);
        }
        if (!pager.flush_in_progress) {
            start_flush(pager);
        }
        co_await wait_durable(pager, seq);
        if (hold_lock) {
            finish_transaction(pager);
        }

        plugin::stat(stat_tx_committed, 1);
    }

    static void rollback_transaction(Pager& pager) {
        plugin::message(pager_producer, plugin::Level::Error, "pager: transaction rolled back");
        plugin::stat(stat_tx_rolled_back, 1);
        pager.header              = pager.saved_header;
        pager.header_in_write_set = false;
        // committed versions are never modified by a writer, so dropping its private copies is the whole rollback
        release_private_pages(pager);
        finish_transaction(pager);
    }

    // ========================================================================
    // RAII Transaction
    // ========================================================================
    Transaction::Transaction()
        : p(nullptr) {
    }

    Transaction::Transaction(Pager* in_pager, TxMode mode)
        : p(in_pager)
        , mode(mode) {
        assert_true(in_pager != nullptr, "cannot create a Transaction from a nullptr");
    }

    Transaction::Transaction(Transaction&& other)
        : started_transaction(other.started_transaction)
        , p(other.p)
        , mode(other.mode)
        , hold_lock_until_durable(other.hold_lock_until_durable)
        , handle(other.handle) {
        other.started_transaction = false;
        other.p                   = nullptr;
    }

    Transaction& Transaction::operator=(Transaction&& other) {
        this->started_transaction     = other.started_transaction;
        this->p                       = other.p;
        this->mode                    = other.mode;
        this->hold_lock_until_durable = other.hold_lock_until_durable;
        this->handle                  = other.handle;
        other.started_transaction     = false;
        other.p                       = nullptr;
        return *this;
    }

    Transaction::~Transaction() {
        if (started_transaction && p) {
            if (mode == TxMode::Write) {
                plugin::message(pager_producer, plugin::Level::Error, "pager: Transaction destroyed with active transaction — rolling back");
            }
            rollback();
        }
    }

    coroutine::Task<> Transaction::begin() {
        assert_true(p != nullptr, "Transaction::begin called with null pager");
        assert_true(!started_transaction, "Transaction::begin called on already-started transaction (double-begin)");
        if (mode == TxMode::Read) {
            handle = co_await begin_read(*p);
        } else {
            co_await begin_write(*p, hold_lock_until_durable);
            handle = Tx{.pager = p, .slot = WRITER_TX_SLOT, .generation = p->writer_generation};
        }
        started_transaction = true;
    }

    coroutine::Task<> Transaction::commit() {
        assert_true(started_transaction, "Transaction::commit called before begin");
        started_transaction = false;
        if (mode == TxMode::Read) {
            end_read(handle);
            co_return;
        }
        co_await commit_transaction(*p);
    }

    void Transaction::rollback() {
        started_transaction = false;
        if (mode == TxMode::Read) {
            end_read(handle);
            return;
        }
        rollback_transaction(*p);
    }

    // ========================================================================
    // checkpoint
    // ========================================================================
    coroutine::Task<> checkpoint(Pager& pager) {
        ZoneScopedN("pager::checkpoint");
        assert_true(pager.wal, "checkpoint requires WAL");
        assert_true(pager.file_io_ctx != nullptr, "checkpoint requires file_io_ctx");

        aio::FileIOContext& ctx       = *pager.file_io_ctx;
        U64                 page_size = pager.wal.header.page_size;

        U64 entry_count = length(pager.wal.wal_index);

        pager.checkpoint_in_progress = true;
        if (entry_count > 0) {
            struct CheckpointWrite {
                U64       page_idx; // MAX_U64 = header entry
                const U8* data;     // durable cached version, or nullptr to read the frame back
                U64       buf_idx;
            };

            U64 buf_size = max(page_size, static_cast<U64>(sizeof(Header)));

            // @note heap, not scratch: other transactions run while this suspends
            DynamicArray<CheckpointWrite> write_storage;
            resize(write_storage, entry_count);
            TArrayView<CheckpointWrite> writes{write_storage.ptr, entry_count};

            U64 n          = 0;
            U64 buf_needed = 0;
            for (auto& pair : pager.wal.wal_index) {
                U64       page_idx = pair.first;
                const U8* data     = nullptr;
                if (page_idx == MAX_U64) {
                    data = reinterpret_cast<const U8*>(&pager.durable_header);
                } else if (PageCacheEntry* entry = find(pager.page_cache, page_idx)) {
                    if (VersionNode* v = version_at(*entry, pager.durable_seq)) {
                        data = v->value.data;
                    }
                }
                writes[n++] = CheckpointWrite{
                    .page_idx = page_idx,
                    .data     = data,
                    .buf_idx  = data ? MAX_U64 : buf_needed++,
                };
            }
            assert_true(n == entry_count, "wal index entry count changed between inside gathering pass");

            DynamicArray<U8> read_storage;
            resize(read_storage, buf_needed * buf_size);
            U8* read_bufs = read_storage.ptr;

            auto write_one = [&ctx, &pager, page_size, read_bufs, buf_size](const CheckpointWrite& w) -> coroutine::Task<> {
                if (w.page_idx == MAX_U64) {
                    co_await aio::file_write(ctx, pager.file, Rng1U64{.start = pager.base_offset, .end = pager.base_offset + sizeof(Header)}, w.data);
                    co_return;
                }
                U64 db_start = pager.base_offset + page_size * w.page_idx;
                if (w.data) {
                    co_await aio::file_write(ctx, pager.file, Rng1U64{.start = db_start, .end = db_start + page_size}, w.data);
                    co_return;
                }
                wal::FrameRef* ref = find(pager.wal.wal_index, w.page_idx);
                assert_true(ref != nullptr, "checkpoint: page missing from wal_index during write");
                U8* buf = read_bufs + w.buf_idx * buf_size;
                co_await wal::read_frame(pager.wal, ctx, w.page_idx, *ref, buf);
                co_await aio::file_write(ctx, pager.file, Rng1U64{.start = db_start, .end = db_start + page_size}, buf);
            };

            co_await coroutine::when_all(writes, write_one);
        }

        os::file_resize_zero(pager.file, pager.base_offset + pager.durable_header.page_count * page_size);
        co_await aio::file_sync(ctx, pager.file);
        // later misses read the db file, which now holds every durable page; wait out reads
        // already in flight against the WAL before its frames can be discarded
        clear(pager.wal.wal_index);
        while (pager.wal_reads_in_flight > 0) {
            co_await wait_on(pager.wal_read_waiters);
        }
        co_await wal::reset(pager.wal, ctx);
        pager.checkpoint_in_progress = false;
        pager.wal_transaction_count  = 0;
        plugin::stat(stat_checkpoint, 1);
    }

    // ========================================================================
    // page operations
    // ========================================================================
    coroutine::Task<> set_root(Tx tx, U64 page) {
        check_writer(tx);
        tx.pager->header.root_page    = page;
        tx.pager->header_in_write_set = true;
        co_return;
    }

    coroutine::Task<const U8*> rpage(Tx tx, U64 idx) {
        Pager& pager = *tx.pager;
        assert_true(pager.file_io_ctx != nullptr, "rpage requires file_io_ctx");
        assert_true(idx > 0, "page index must be > 0");

        if (tx.slot == WRITER_TX_SLOT) {
            check_writer(tx);
            assert_true(idx < pager.header.page_count, "page out of range");
            co_return co_await writer_page(pager, idx, false);
        }

        U64 snap = reader_state(tx).snap;
        assert_true(idx < reader_state(tx).header.page_count, "page out of range for reader snapshot");
        co_await ensure_cached(pager, idx);
        PageCacheEntry* entry = find(pager.page_cache, idx);
        entry->referenced     = true;
        VersionNode* v        = version_at(*entry, snap);
        assert_true(v != nullptr, "no page version visible to reader snapshot");
        co_return v->value.data;
    }

    coroutine::Task<U8*> rwpage(Tx tx, U64 idx) {
        check_writer(tx);
        Pager& pager = *tx.pager;
        assert_true(idx > 0, "page index must be > 0");
        assert_true(idx < pager.header.page_count, "page out of range");
        assert_true(pager.file_io_ctx != nullptr, "rwpage requires file_io_ctx");
        co_return co_await writer_page(pager, idx, true);
    }

    // bitset is stored as a page of U64s at the beginning of a block eg.
    // +--------+----------+--------+--------+-----------+--------+----------+------------+
    // | header | bitset 0 | page 2 | page 3 |    ...    | page x | bitset 1 |    ...     |
    // +--------+----------+--------+--------+-----------+--------+----------+------------+
    // if occupied pages are 0, 1, 8, and 68, relative to the bitset's page, then the
    // bitset stored is represented as the following in little endian byte order
    // +----------------------------------------------------------------------------------+
    // | 00000011 00000001 00000000 00000000 00000000 00000000 00000000 00000000 00000000 |
    // +----------------------------------------------------------------------------------+
    // | 00010000 00000000 00000000 00000000 00000000 00000000 00000000 00000000 00000000 |
    // +----------------------------------------------------------------------------------+
    //                                         ....
    constexpr inline U64 get_bitset_entry_count(Pager& pager) {
        static_assert(sizeof(pager.header) > sizeof(U64));
        return pager.header.page_size / sizeof(U64);
    }
    constexpr inline U64 get_pages_per_entry() {
        return sizeof(U64) * 8;
    }
    inline static coroutine::Task<const U64*> rbitset(Pager& pager, U64 idx) {
        co_return reinterpret_cast<const U64*>(co_await writer_page(pager, idx, false));
    }
    inline static coroutine::Task<U64*> rwbitset(Pager& pager, U64 idx) {
        co_return reinterpret_cast<U64*>(co_await writer_page(pager, idx, true));
    }

    // @note in WAL mode the db file only grows at checkpoint; pages past it live in the WAL or cache
    static void grow_file(Pager& pager) {
        if (!pager.wal) {
            os::file_resize_zero(pager.file, pager.base_offset + pager.header.page_count * pager.header.page_size);
        }
    }

    coroutine::Task<U64> new_page(Tx tx) {
        ZoneScopedN("pager::new_page");
        check_writer(tx);
        Pager&    pager              = *tx.pager;
        const U64 ENTRIES_PER_BITSET = get_bitset_entry_count(pager);
        const U64 BITSET_PAGE_STRIDE = ENTRIES_PER_BITSET * get_pages_per_entry() + 1;
        auto&     h                  = pager.header;

        for (U64 bitset_page = 1; bitset_page < h.page_count; bitset_page += BITSET_PAGE_STRIDE) {
            U64* bitset = co_await rwbitset(pager, bitset_page);

            for (U64 entry_idx = 0; entry_idx < ENTRIES_PER_BITSET; entry_idx++) {
                if (~bitset[entry_idx] != 0) {
                    U64 bit_idx = bit_count_trailing_zeros(~bitset[entry_idx]);
                    bitset[entry_idx] |= 1_u64 << bit_idx;

                    U64 free_page = bitset_page + 1 + get_pages_per_entry() * entry_idx + bit_idx;
                    if (free_page >= h.page_count) {
                        h.page_count              = free_page + 1;
                        pager.header_in_write_set = true;
                        grow_file(pager);
                    }
                    private_page_zeroed(pager, free_page);
                    co_return free_page;
                }
            }
        }

        assert_true((h.page_count - 1) % BITSET_PAGE_STRIDE == 0, "bitset correctly aligned");

        U64 bitset_page           = h.page_count++;
        U64 free_page             = h.page_count++;
        pager.header_in_write_set = true;
        grow_file(pager);

        private_page_zeroed(pager, bitset_page);
        U64* bitset = co_await rwbitset(pager, bitset_page);
        bitset[0] |= 1_u64;

        private_page_zeroed(pager, free_page);
        co_return free_page;
    }

    coroutine::Task<> delete_page(Tx tx, U64 idx) {
        ZoneScopedN("pager::delete_page");
        check_writer(tx);
        Pager& pager = *tx.pager;
        assert_true(idx < pager.header.page_count && idx > 0, "page out of range");
        const U64 PAGES_PER_BITSET = get_bitset_entry_count(pager) * get_pages_per_entry() + 1;
        auto&     h                = pager.header;

        U64 bitset_page = ((idx - 1) / PAGES_PER_BITSET) * PAGES_PER_BITSET + 1;
        assert_true(idx != bitset_page, "invalid delete page");
        U64* bitset = co_await rwbitset(pager, bitset_page);

        U64 bitset_idx = idx - bitset_page - 1;
        U64 entry_idx  = bitset_idx / get_pages_per_entry();
        U64 bit_idx    = bitset_idx % get_pages_per_entry();
        assert_true(bitset[entry_idx] & 1_u64 << bit_idx, "trying to delete page marked as deleted");
        bitset[entry_idx] &= ~(1_u64 << bit_idx);

        // Zero the page so future allocations of the same page index (in the same or a later
        // transaction) always start with clean state instead of stale node data (e.g. non-zero
        // key_count). Mark dirty so the zeroed content is committed to the WAL, ensuring cross-
        // transaction reuse also sees zeroed data (not old file contents).
        // @note goes through writer_page so the pre-delete version stays cached for older snapshots
        os::memory_zero(co_await writer_page(pager, idx, true), pager.header.page_size);

        if (idx != h.page_count - 1) {
            co_return;
        }

        const U64* bitset_r = bitset;
        PLEXDB_DEBUG_X(U64 old_page_count = h.page_count);
        while (true) {
            for (;; entry_idx--) {
                if (bitset_r[entry_idx] != 0) {
                    U64 occupied_count = get_pages_per_entry() - bit_count_leading_zeros(bitset_r[entry_idx]);
                    h.page_count       = bitset_page + 1 + entry_idx * get_pages_per_entry() + occupied_count;
                    break;
                }
                if (entry_idx == 0) {
                    h.page_count = bitset_page;
                    break;
                }
            }

            if (h.page_count != bitset_page || h.page_count <= PAGES_PER_BITSET) {
                break;
            }
            bitset_page -= PAGES_PER_BITSET;
            bitset_r  = co_await rbitset(pager, bitset_page);
            entry_idx = get_bitset_entry_count(pager) - 1;
        }
        PLEXDB_DEBUG_X(assert_true(h.page_count < old_page_count, "trimming actually trimmed"));
        // @note file is actually truncated at checkpoint / commit
        pager.header_in_write_set = true;
    }
}
