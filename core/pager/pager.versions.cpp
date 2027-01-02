module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module plexdb.pager;

import :internal;

import plexdb.base;
import plexdb.os;
import plexdb.plugin;
import plexdb.aio;
import plexdb.arena;
import plexdb.coroutine;
import plexdb.pager.wal;

namespace plexdb::pager {
    static plugin::Stat stat_cache_hit{&pager_producer, "cache.hit", plugin::StatType::Counter};
    static plugin::Stat stat_cache_miss{&pager_producer, "cache.miss", plugin::StatType::Counter};
    static plugin::Stat stat_cache_evicted{&pager_producer, "cache.evicted", plugin::StatType::Counter};
    static plugin::Stat stat_cache_pages{&pager_producer, "cache.pages"};
    static plugin::Stat stat_cache_versions{&pager_producer, "cache.versions"};

    static constexpr U64 MAX_SPARE_PAGES            = 1024;
    static constexpr U64 EVICT_BASE_INSPECTIONS     = 16;
    static constexpr U64 EVICT_INSPECTIONS_PER_PAGE = 4;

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

    void trim(PageVersions& versions, CachedPage& page, U64 idx, const Readers& readers, const Watermarks& marks, const CheckpointState& checkpoint) {
        const bool   held  = page.versions.length > 1 && checkpoint_holds(checkpoint, idx);
        VersionNode* newer = page.versions.top;
        while (newer != nullptr && newer->next != nullptr) {
            VersionNode* node     = newer->next;
            U64          from     = node->value.seq;
            U64          to       = newer->value.seq;
            bool         selected = to > marks.durable || (held && from <= checkpoint.snap && checkpoint.snap < to) || has_snapshot_within(readers, from, to);
            if (selected) {
                newer = node;
                continue;
            }
            newer->next = node->next;
            page.versions.length--;
            free_version(versions, node);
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
        while (RetiredVersions* retired = front(versions.retired)) {
            if (retired->ticket >= oldest) {
                break;
            }
            free_chain(versions, retired->versions);
            pop_front(versions.retired);
        }
    }

    // clock sweep: pages referenced since the last pass are kept once
    // @note inspects in proportion to the pages added since the last call, not to the excess: pages
    // pinned by a checkpoint keep the cache over its limit for as long as it runs
    void evict_if_needed(PageVersions& versions, const Readers& readers, const Watermarks& marks, const WriteState& writer, const CheckpointState& checkpoint) {
        const U64 added      = max(length(versions.pages), versions.swept_count) - versions.swept_count;
        versions.swept_count = length(versions.pages);
        if (length(versions.pages) <= versions.limit) {
            return;
        }
        ZoneScopedN("pager::evict");
        U64 oldest  = horizon(readers, marks);
        U64 excess  = length(versions.pages) - versions.limit;
        U64 evicted = 0;
        for (U64 left = EVICT_BASE_INSPECTIONS + added * EVICT_INSPECTIONS_PER_PAGE; left > 0 && evicted < excess; left--) {
            if (versions.clock_hand >= length(versions.pages)) {
                versions.clock_hand = 0;
            }
            auto&       pair = versions.pages.entries[versions.clock_hand];
            U64         idx  = pair.first;
            CachedPage& page = pair.second;
            if (page.referenced) {
                page.referenced = false;
                versions.clock_hand++;
                continue;
            }
            trim(versions, page, idx, readers, marks, checkpoint);
            bool pinned = page.versions.length > 1 || page.versions.top->value.seq > oldest || find(writer.pages, idx) != nullptr
                       || checkpoint_holds(checkpoint, idx);
            if (pinned) {
                versions.clock_hand++;
                continue;
            }
            retire(versions, readers, page.versions);
            remove(versions.pages, idx);
            evicted++;
        }
        versions.swept_count = length(versions.pages);
        plugin::stat(stat_cache_evicted, evicted);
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
        versions.swept_count = 0;
        versions.spare_pages = 0;
        versions.count       = 0;
    }

    // a version in no chain yet, freed unless taken
    struct LoadingVersion {
        PageVersions& versions;
        VersionNode*  node;

        explicit LoadingVersion(PageVersions& v)
            : versions(v)
            , node(alloc_version(v, 0, false)) {
        }
        LoadingVersion(const LoadingVersion&)            = delete;
        LoadingVersion& operator=(const LoadingVersion&) = delete;
        ~LoadingVersion() {
            if (node) {
                free_version(versions, node);
            }
        }
    };

    static VersionNode* take(LoadingVersion& loading) {
        VersionNode* node = loading.node;
        loading.node      = nullptr;
        return node;
    }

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
                // keeps a checkpoint from resetting the WAL under the read
                storage.reads_in_flight[w]++;
                co_await wal::read_frame(wal, *storage.io, idx, *ref, data);
                storage.reads_in_flight[w]--;
                if (storage.reads_in_flight[w] == 0) {
                    coroutine::wake_all(storage.read_waiters);
                }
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
        CachedPage* page = insert(versions.pages, idx, CachedPage{});
        push_front(page->versions, take(loading));
        co_return page;
    }

    coroutine::Task<CachedPage*> cached_page(PageVersions& versions, Storage& storage, U64 idx) {
        if (CachedPage* page = find(versions.pages, idx)) {
            plugin::stat(stat_cache_hit, 1);
            return coroutine::finished_task(page);
        }
        return load_page(versions, storage, idx);
    }
}
