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

    // ========================================================================
    // eviction
    // ========================================================================
    static U64& remembered_slot(EvictionQueues& eviction, U64 idx) {
        constexpr U64 MULTIPLIER = 0x9E3779B97F4A7C15_u64;
        return eviction.remembered[((idx * MULTIPLIER) >> 32) % eviction.remembered.length];
    }

    CachedPage* add_page(PageVersions& versions, U64 idx, VersionNode* node) {
        EvictionQueues& eviction = versions.eviction;
        if (eviction.remembered.length == 0) {
            resize(eviction.remembered, max(versions.limit, 1_u64));
        }
        Deque<U64>::Node* entry = eviction.free_nodes.head;
        if (entry != nullptr) {
            pop_front(eviction.free_nodes);
        } else {
            entry = arena::push_array_no_zero<Deque<U64>::Node>(versions.arena, 1);
        }
        *entry          = {.value = idx};
        U64& remembered = remembered_slot(eviction, idx);
        push_back(remembered == idx ? eviction.kept : eviction.probation, entry);
        remembered = remembered == idx ? 0 : remembered;

        CachedPage* page = insert(versions.pages, idx, CachedPage{});
        push_front(page->versions, node);
        return page;
    }

    // @note inspects in proportion to the pages added since the last call, not to the excess: pages
    // pinned by a checkpoint keep the cache over its limit for as long as it runs
    void evict_if_needed(PageVersions& versions, const Readers& readers, const Watermarks& marks, const WriteState& writer, const CheckpointState& checkpoint) {
        const U64 added      = max(length(versions.pages), versions.swept_count) - versions.swept_count;
        versions.swept_count = length(versions.pages);
        if (length(versions.pages) <= versions.limit) {
            return;
        }
        ZoneScopedN("pager::evict");
        EvictionQueues& eviction = versions.eviction;
        U64             oldest   = horizon(readers, marks);
        U64             excess   = length(versions.pages) - versions.limit;
        U64             evicted  = 0;
        for (U64 left = EVICT_BASE_INSPECTIONS + added * EVICT_INSPECTIONS_PER_PAGE; left > 0 && evicted < excess; left--) {
            bool              on_probation = eviction.kept.length == 0 || eviction.probation.length > versions.limit / 10;
            Deque<U64>&       queue        = on_probation ? eviction.probation : eviction.kept;
            Deque<U64>::Node* entry        = queue.head;
            U64               idx          = entry->value;
            CachedPage&       page         = *find(versions.pages, idx);
            pop_front(queue);
            if (page.uses > 0) {
                page.uses = on_probation ? 0 : page.uses - 1;
                push_back(eviction.kept, entry);
                continue;
            }
            trim(versions, page, idx, readers, marks, checkpoint);
            bool pinned = page.versions.length > 1 || page.versions.top->value.seq > oldest || find(writer.pages, idx) != nullptr
                       || checkpoint_holds(checkpoint, idx);
            if (pinned) {
                push_back(queue, entry);
                continue;
            }
            if (on_probation) {
                remembered_slot(eviction, idx) = idx;
            }
            push_back(eviction.free_nodes, entry);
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
            if (pair.second.dirty) {
                os::deallocate(pair.second.node->value.data, versions.page_size);
            }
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
        versions.eviction    = {};
        versions.free        = {};
        versions.swept_count = 0;
        versions.spare_pages = 0;
        versions.count       = 0;
    }

    // ========================================================================
    // loading
    // ========================================================================
    // A page being read, which others that need it wait for. Its version is freed unless taken.
    struct PageLoad {
        PageVersions&        versions;
        U64                  idx;
        VersionNode*         node;
        coroutine::WaitQueue done;

        PageLoad(PageVersions& v, U64 i)
            : versions(v)
            , idx(i)
            , node(alloc_version(v, 0, false)) {
            insert(versions.loads, idx, this);
        }
        PageLoad(const PageLoad&)            = delete;
        PageLoad& operator=(const PageLoad&) = delete;
        ~PageLoad() {
            if (node) {
                free_version(versions, node);
            }
            remove(versions.loads, idx);
            coroutine::wake_all(done);
        }
    };

    static VersionNode* take(PageLoad& load) {
        VersionNode* node = load.node;
        load.node         = nullptr;
        return node;
    }

    // @note the durable copy is correct for every active snapshot: a page is only evicted once
    // nothing newer than the oldest snapshot exists, and a WAL's index only holds durable frames. It
    // does not change meanwhile, as a writer loads a page before it frees or changes it
    static coroutine::Task<CachedPage*> load_page(PageVersions& versions, Storage& storage, U64 idx) {
        while (PageLoad** other = find(versions.loads, idx)) {
            co_await coroutine::wait((*other)->done);
            if (CachedPage* page = find(versions.pages, idx)) {
                co_return page;
            }
        }
        plugin::stat(stat_cache_miss, 1);
        ZoneScopedNC("pager::page_miss", 0xC0A040);
        ZoneValue(idx);

        PageLoad load{versions, idx};
        U8*      data   = load.node->value.data;
        bool     loaded = false;
        // the active WAL holds newer frames than one being checkpointed, the only other with any
        for (U32 i = 0; i < storage.wals.cap && !loaded; i++) {
            U32  w   = U32((storage.active + i) % storage.wals.cap);
            Wal& wal = storage.wals[w];
            if (wal::LoggedPage* logged = find(wal.wal_index, idx)) {
                // keeps a checkpoint from resetting the WAL under the read
                storage.reads_in_flight[w]++;
                co_await wal::read_page(wal, *storage.io, idx, *logged, data);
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

        // @note a page that was cut off the end of the file and allocated again is written unread
        if (CachedPage* page = find(versions.pages, idx)) {
            VersionNode* oldest = page->versions.top;
            while (oldest->next != nullptr) {
                oldest = oldest->next;
            }
            oldest->next = take(load);
            page->versions.length++;
            co_return page;
        }
        co_return add_page(versions, idx, take(load));
    }

    coroutine::Task<CachedPage*> cached_page(PageVersions& versions, Storage& storage, U64 idx) {
        if (CachedPage* page = find(versions.pages, idx)) {
            plugin::stat(stat_cache_hit, 1);
            return coroutine::finished_task(page);
        }
        return load_page(versions, storage, idx);
    }
}
