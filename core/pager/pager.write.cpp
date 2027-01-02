module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module plexdb.pager;

import :internal;

import plexdb.base;
import plexdb.os;
import plexdb.plugin;
import plexdb.coroutine;

namespace plexdb::pager {
    static plugin::Stat stat_tx_rolled_back{&pager_producer, "transaction.rolled_back", plugin::StatType::Counter};
    static plugin::Stat stat_lock_wait_us{&pager_producer, "transaction.lock_wait_us"}; // contended only
    static plugin::Stat stat_commit_coalesced{&pager_producer, "commit.coalesced_pages", plugin::StatType::Counter};

    coroutine::Task<> lock_writer(WriteState& writer, const Watermarks& marks) {
        if (!coroutine::try_lock(writer.lock)) {
            ZoneScopedNC("pager::tx_lock_wait", 0xC04040);
            TracyPlot("pager.tx_waiters", S64(coroutine::waiter_count(writer.lock.waiters) + 1));
            S64 wait_start = os::monotonic_us();
            coroutine::leave_locked(co_await coroutine::lock(writer.lock));
            plugin::stat(stat_lock_wait_us, os::monotonic_us() - wait_start);
        }
        writer.generation++;
        writer.saved_extent = writer.extent;
        writer.base_seq     = marks.visible;
    }

    // @note a committed version is read in place: nothing is evicted while a writer is active
    coroutine::Task<const U8*> read_page(const WriteState& writer, PageVersions& versions, Storage& storage, U64 idx) {
        if (VersionNode* const* node = find(writer.pages, idx)) {
            return coroutine::finished_task<const U8*>((*node)->value.data);
        }
        return coroutine::map_result(cached_page(versions, storage, idx), [](CachedPage* cached) -> const U8* { return cached->versions.top->value.data; });
    }

    coroutine::Task<U8*> write_page(WriteState& writer, PageVersions& versions, Storage& storage, U64 idx) {
        if (VersionNode** node = find(writer.pages, idx)) {
            return coroutine::finished_task((*node)->value.data);
        }
        return coroutine::map_result(cached_page(versions, storage, idx), [&writer, &versions, idx](CachedPage* cached) {
            // @note another access may have copied the page while this one waited for it
            if (VersionNode** node = find(writer.pages, idx)) {
                return (*node)->value.data;
            }
            VersionNode* node = alloc_version(versions, 0, false);
            os::memory_copy(node->value.data, cached->versions.top->value.data, versions.page_size);
            insert(writer.pages, idx, node);
            return node->value.data;
        });
    }

    void write_zeroed_page(WriteState& writer, PageVersions& versions, U64 idx) {
        if (VersionNode** node = find(writer.pages, idx)) {
            os::memory_zero((*node)->value.data, versions.page_size);
            return;
        }
        insert(writer.pages, idx, alloc_version(versions, 0, true));
    }

    // deleted trailing pages do not exist at commit
    static bool still_exists(const WriteState& writer, U64 idx) {
        return idx < writer.extent;
    }

    U64 written_page_count(const WriteState& writer) {
        U64 count = 0;
        for (const auto& pair : writer.pages) {
            count += U64(still_exists(writer, pair.first));
        }
        return count;
    }

    // @note a version from the still-open batch is replaced in place: no snapshot can see it
    // (seq > durable) and no writer holds it, so the batch writes one frame per page
    void publish(WriteState& writer, PageVersions& versions, const Readers& readers, const Watermarks& marks, const CheckpointState& checkpoint, U64 seq, CommitQueue* commits) {
        for (auto& pair : writer.pages) {
            if (!still_exists(writer, pair.first)) {
                free_version(versions, pair.second);
                continue;
            }
            VersionNode* node = pair.second;
            node->value.seq   = seq;
            CachedPage* page  = find(versions.pages, pair.first);
            if (!page) {
                add_page(versions, pair.first, node);
                if (commits) {
                    insert(commits->open.pages, pair.first, node);
                }
                continue;
            }
            VersionNode* replaced = page->versions.top;
            if (commits && replaced && replaced->value.seq >= commits->open_first_seq) {
                pop_front(page->versions);
                free_version(versions, replaced);
                plugin::stat(stat_commit_coalesced, 1);
            }
            push_front(page->versions, node);
            trim(versions, *page, pair.first, readers, marks, checkpoint);
            if (commits) {
                insert(commits->open.pages, pair.first, node);
            }
        }
        clear(writer.pages);
    }

    void release_private_pages(WriteState& writer, PageVersions& versions) {
        for (auto& pair : writer.pages) {
            free_version(versions, pair.second);
        }
        clear(writer.pages);
    }

    void unlock_writer(WriteState& writer, PageVersions& versions, const Readers& readers, const Watermarks& marks, const CheckpointState& checkpoint) {
        evict_if_needed(versions, readers, marks, checkpoint);
        coroutine::unlock(writer.lock);
    }

    // committed versions are never modified by a writer, so dropping its private copies is the
    // whole rollback
    void rollback_transaction(Pager& pager) {
        plugin::message(pager_producer, plugin::Level::Debug, "pager: transaction rolled back");
        plugin::stat(stat_tx_rolled_back, 1);
        pager.writer.extent = pager.writer.saved_extent;
        reopen_written_blocks(pager.writer, pager.versions);
        release_private_pages(pager.writer, pager.versions);
        unlock_writer(pager.writer, pager.versions, pager.readers, pager.marks, pager.checkpoint);
    }
}
