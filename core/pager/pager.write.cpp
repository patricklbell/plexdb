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

    static U8* find_private(WriteState& writer, U64 idx, bool write) {
        PrivatePage* page = find(writer.pages, idx);
        if (!page) {
            return nullptr;
        }
        page->dirty |= write;
        return page->node->value.data;
    }

    coroutine::Task<U8*> writer_page(WriteState& writer, PageVersions& versions, Storage& storage, U64 idx, bool write) {
        if (U8* data = find_private(writer, idx, write)) {
            return coroutine::finished_task(data);
        }
        return coroutine::map_result(cached_page(versions, storage, idx), [&writer, &versions, idx, write](CachedPage* cached) {
            // @note another access may have copied the page while this one waited for it
            if (U8* data = find_private(writer, idx, write)) {
                return data;
            }
            VersionNode* node = alloc_version(versions, 0, false);
            os::memory_copy(node->value.data, cached->versions.top->value.data, versions.page_size);
            insert(writer.pages, idx, PrivatePage{.node = node, .dirty = write});
            return node->value.data;
        });
    }

    void private_page_zeroed(WriteState& writer, PageVersions& versions, U64 idx) {
        if (PrivatePage* page = find(writer.pages, idx)) {
            os::memory_zero(page->node->value.data, versions.page_size);
            page->dirty = true;
            return;
        }
        insert(writer.pages, idx, PrivatePage{.node = alloc_version(versions, 0, true), .dirty = true});
    }

    // a page the transaction wrote that still exists at commit (deleted trailing pages do not)
    static bool is_written(const WriteState& writer, U64 idx, const PrivatePage& page) {
        return page.dirty && idx < writer.extent;
    }

    U64 written_page_count(const WriteState& writer) {
        U64 count = 0;
        for (const auto& pair : writer.pages) {
            count += U64(is_written(writer, pair.first, pair.second));
        }
        return count;
    }

    // @note a version from the still-open batch is replaced in place: no snapshot can see it
    // (seq > durable) and no writer holds it, so the batch writes one frame per page
    void publish(WriteState& writer, PageVersions& versions, const Readers& readers, const Watermarks& marks, const CheckpointState& checkpoint, U64 seq, CommitQueue* commits) {
        for (auto& pair : writer.pages) {
            if (!is_written(writer, pair.first, pair.second)) {
                free_version(versions, pair.second.node);
                continue;
            }
            VersionNode* node = pair.second.node;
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
            free_version(versions, pair.second.node);
        }
        clear(writer.pages);
    }

    void unlock_writer(WriteState& writer, PageVersions& versions, const Readers& readers, const Watermarks& marks, const CheckpointState& checkpoint) {
        evict_if_needed(versions, readers, marks, writer, checkpoint);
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
