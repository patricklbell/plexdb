module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module plexdb.pager;

import :internal;

import plexdb.base;
import plexdb.os;
import plexdb.plugin;
import plexdb.aio;
import plexdb.threads;
import plexdb.arena;
import plexdb.coroutine;
import plexdb.pager.wal;

namespace plexdb::pager {
    static plugin::Stat stat_cache_hit{&pager_producer, "cache.hit", plugin::StatType::Counter};
    static plugin::Stat stat_cache_miss{&pager_producer, "cache.miss", plugin::StatType::Counter};
    static plugin::Stat stat_cache_evicted{&pager_producer, "cache.evicted", plugin::StatType::Counter};
    static plugin::Stat stat_cache_pages{&pager_producer, "cache.pages"};
    static plugin::Stat stat_cache_versions{&pager_producer, "cache.versions"};

    static constexpr U64 MAX_SPARE_PAGES = 1024;

    VersionNode* alloc_version(PageVersions& versions, U64 seq, bool zero) {
        VersionNode* node = versions.free.top;
        if (node) {
            pop_front(versions.free);
        } else {
            node             = arena::push_array_no_zero<VersionNode>(versions.arena, 1);
            node->value.data = nullptr;
        }
        if (node->value.data == nullptr) {
            node->value.data = zero ? os::allocate_zero(versions.page_size) : os::allocate(versions.page_size);
        } else {
            versions.spare_pages--;
            if (zero) {
                os::memory_zero(node->value.data, versions.page_size);
            }
        }
        node->value.seq = seq;
        node->next      = nullptr;
        versions.count++;
        return node;
    }

    void free_version(PageVersions& versions, VersionNode* node) {
        if (versions.spare_pages < MAX_SPARE_PAGES) {
            versions.spare_pages++;
        } else {
            os::deallocate(node->value.data, versions.page_size);
            node->value.data = nullptr;
        }
        push_front(versions.free, node);
        versions.count--;
    }

    static void deallocate_pages(VersionChain& chain, U64 page_size) {
        for (VersionNode* node = chain.top; node; node = node->next) {
            os::deallocate(node->value.data, page_size);
            node->value.data = nullptr;
        }
    }

    static void free_chain(PageVersions& versions, VersionChain& chain) {
        while (VersionNode* node = chain.top) {
            pop_front(chain);
            free_version(versions, node);
        }
    }

    VersionNode* version_at(const CachedPage& page, U64 snap) {
        VersionNode* node = page.versions.top;
        while (node && node->value.seq > snap) {
            node = node->next;
        }
        return node;
    }

    void trim(PageVersions& versions, CachedPage& page, U64 horizon) {
        VersionNode* keep = version_at(page, horizon);
        if (!keep) {
            return;
        }
        VersionNode* node = keep->next;
        keep->next        = nullptr;
        while (node) {
            VersionNode* next = node->next;
            page.versions.length--;
            free_version(versions, node);
            node = next;
        }
    }

    // An evicted page's versions may still be pointed at by readers that began before the
    // eviction, so they are freed once every such reader has ended.
    static void retire(PageVersions& versions, const Readers& readers, VersionChain& chain) {
        if (readers.active.length == 0) {
            free_chain(versions, chain);
            return;
        }
        push_back(versions.retired, RetiredVersions{.versions = chain, .ticket = readers.ticket});
        chain = {};
    }

    void release_retired(PageVersions& versions, const Readers& readers) {
        U64 oldest = readers.active.length > 0 ? readers.active.head->value->ticket : MAX_U64;
        for (U64 i = 0; i < versions.retired.length;) {
            if (versions.retired[i].ticket < oldest) {
                free_chain(versions, versions.retired[i].versions);
                versions.retired[i] = versions.retired[versions.retired.length - 1];
                pop_back(versions.retired);
            } else {
                i++;
            }
        }
    }

    // sweeps the cache down to 7/8 of its limit; a referenced page gets a second chance
    void evict_if_needed(PageVersions& versions, const Readers& readers, const Watermarks& marks, const WriteState& writer, const CheckpointState& checkpoint) {
        U64 limit = versions.limit;
        if (length(versions.pages) <= limit) {
            return;
        }
        ZoneScopedN("pager::evict");
        U64 target     = limit - limit / 8;
        U64 oldest     = horizon(readers, marks);
        U64 page_count = length(versions.pages);

        threads::Scope sc    = threads::scratch();
        U64*           evict = arena::push_array_no_zero<U64>(*sc.arena, page_count);

        for (U64 pass = 0; pass < 2 && length(versions.pages) > target; pass++) {
            U64 evict_count = 0;
            U64 remaining   = length(versions.pages);
            for (auto& pair : versions.pages) {
                if (remaining - evict_count <= target) {
                    break;
                }
                CachedPage& page = pair.second;
                trim(versions, page, page_horizon(checkpoint, oldest, pair.first));
                bool pinned = page.versions.length > 1 || page.versions.top->value.seq > oldest || find(writer.pages, pair.first) != nullptr
                           || checkpoint_holds(checkpoint, pair.first);
                if (pinned) {
                    continue;
                }
                if (page.referenced) {
                    page.referenced = false;
                    continue;
                }
                evict[evict_count++] = pair.first;
            }
            for (U64 i = 0; i < evict_count; i++) {
                CachedPage* page = find(versions.pages, evict[i]);
                retire(versions, readers, page->versions);
                remove(versions.pages, evict[i]);
            }
            plugin::stat(stat_cache_evicted, evict_count);
        }
        plugin::stat(stat_cache_pages, length(versions.pages));
        plugin::stat(stat_cache_versions, versions.count);
    }

    void free_all(PageVersions& versions, WriteState& writer) {
        for (auto& pair : writer.pages) {
            os::deallocate(pair.second.node->value.data, versions.page_size);
        }
        for (RetiredVersions& retired : versions.retired) {
            deallocate_pages(retired.versions, versions.page_size);
        }
        for (auto& pair : versions.pages) {
            deallocate_pages(pair.second.versions, versions.page_size);
        }
        deallocate_pages(versions.free, versions.page_size);
        clear(writer.pages);
        clear(versions.retired);
        clear(versions.pages);
        versions.free        = {};
        versions.spare_pages = 0;
        versions.count       = 0;
    }

    // a version still being read from disk, freed unless it is given to the cache
    struct LoadingVersion {
        PageVersions* versions;
        VersionNode*  node;

        explicit LoadingVersion(PageVersions& in)
            : versions(&in)
            , node(alloc_version(in, 0, false)) {
        }
        LoadingVersion(const LoadingVersion&)            = delete;
        LoadingVersion& operator=(const LoadingVersion&) = delete;
        ~LoadingVersion() {
            if (node) {
                free_version(*versions, node);
            }
        }
    };

    // keeps a checkpoint from resetting the WAL under a read
    struct WalRead {
        Storage* storage;
        U32      wal;

        WalRead(Storage& in, U32 in_wal)
            : storage(&in)
            , wal(in_wal) {
            storage->reads_in_flight[wal]++;
        }
        WalRead(const WalRead&)            = delete;
        WalRead& operator=(const WalRead&) = delete;
        ~WalRead() {
            storage->reads_in_flight[wal]--;
            if (storage->reads_in_flight[wal] == 0) {
                coroutine::wake_all(storage->read_waiters);
            }
        }
    };

    // @note the durable copy is correct for every active snapshot: a page is only evicted once
    // nothing newer than the oldest snapshot exists, and a WAL's index only holds durable frames
    static coroutine::Task<CachedPage*> load_page(PageVersions& versions, Storage& storage, U64 idx) {
        plugin::stat(stat_cache_miss, 1);
        ZoneScopedNC("pager::page_miss", 0xC0A040);
        ZoneValue(idx);

        LoadingVersion loading{versions};
        U8*            data   = loading.node->value.data;
        bool           loaded = false;
        // the active WAL holds newer frames than one being checkpointed, the only other with any
        for (U32 i = 0; i < storage.wals.cap && !loaded; i++) {
            U32  w   = U32((storage.active + i) % storage.wals.cap);
            Wal& wal = storage.wals[w];
            if (wal::FrameRef* ref = find(wal.wal_index, idx)) {
                WalRead read{storage, w};
                co_await wal::read_frame(wal, *storage.io, idx, *ref, data);
                loaded = true;
            }
        }
        if (!loaded) {
            U64 offset = storage.page_size * idx;
            co_await aio::file_read(*storage.io, storage.db, Rng1U64{.start = offset, .end = offset + storage.page_size}, data);
        }

        // @note a concurrent load of the same page may have finished first
        if (CachedPage* page = find(versions.pages, idx)) {
            co_return page;
        }
        CachedPage& page = insert(versions.pages, idx, CachedPage{});
        push_front(page.versions, loading.node);
        loading.node = nullptr;
        co_return &page;
    }

    coroutine::Task<CachedPage*> cached_page(PageVersions& versions, Storage& storage, U64 idx) {
        if (CachedPage* page = find(versions.pages, idx)) {
            plugin::stat(stat_cache_hit, 1);
            return coroutine::finished_task(page);
        }
        return load_page(versions, storage, idx);
    }
}
