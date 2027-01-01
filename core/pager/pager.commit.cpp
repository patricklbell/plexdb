module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module plexdb.pager;

import :internal;

import plexdb.base;
import plexdb.os;
import plexdb.plugin;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.pager.wal;

namespace plexdb::pager {
    static plugin::Stat stat_tx_committed{&pager_producer, "transaction.committed", plugin::StatType::Counter};
    static plugin::Stat stat_checkpoint_deferred{&pager_producer, "checkpoint.deferred", plugin::StatType::Counter};
    static plugin::Stat stat_checkpoint_lag{&pager_producer, "checkpoint.lag_seq"}; // durable commits not yet in the db file
    static plugin::Stat stat_wal_bytes{&pager_producer, "wal.bytes"};               // the active WAL file's size
    static plugin::Stat stat_commit_batch_tx{&pager_producer, "commit.batch_tx"};
    static plugin::Stat stat_commit_batch_pages{&pager_producer, "commit.batch_pages"};
    static plugin::Stat stat_commit_wait_us{&pager_producer, "commit.wait_us"}; // from joining a batch to it being durable

    // @note woken for every batch: waiters for a later one wait again
    coroutine::Task<> wait_durable(CommitQueue& commits, const Watermarks& marks, U64 seq) {
        while (marks.durable < seq) {
            co_await coroutine::wait(commits.durable_waiters);
        }
    }

    static bool open_batch_full(const CommitQueue& commits, const Config& config, U64 page_size) {
        U64 bytes = length(commits.open.pages) * page_size;
        return commits.open.tx_count >= config.group_commit_max_batch_tx || bytes >= config.group_commit_max_batch_bytes;
    }

    static coroutine::Task<> expire(CommitQueue& commits, aio::FileIOContext& io, U64 microseconds, bool* expired) {
        co_await io.delay(microseconds);
        *expired = true;
        coroutine::wake_all(commits.arrivals);
    }

    static constexpr U64 MAX_WAIT_BACKOFF = 3; // doublings

    // Lets writers answered by the last flush join the open batch. Flushing at once would split
    // clients that wait for each response into two groups, each waiting out the other's flush.
    static coroutine::Task<> wait_for_returning_writers(CommitQueue& commits, const Config& config, Storage& storage) {
        S64 left = commits.expect_until_us - storage.io->now_us();
        if (!storage.io->delay || left <= 0 || commits.open.tx_count >= commits.expected_tx) {
            co_return;
        }
        if (commits.waits_to_skip > 0) {
            commits.waits_to_skip--;
            co_return;
        }
        ZoneScopedNC("pager::batch_wait", 0xC0A040);
        bool              expired = false;
        coroutine::JobSet timer;
        coroutine::spawn(timer, expire(commits, *storage.io, U64(left), &expired));
        while (!expired && commits.open.tx_count < commits.expected_tx && !open_batch_full(commits, config, storage.page_size)) {
            co_await coroutine::wait(commits.arrivals);
        }
        coroutine::cancel_all(timer);

        // the writers are too many, or too slow, to all return in time
        commits.waits_expired = expired ? min(commits.waits_expired + 1, MAX_WAIT_BACKOFF) : 0;
        commits.waits_to_skip = (U64(1) << commits.waits_expired) - 1;
    }

    static bool checkpoint_due(const CheckpointState& checkpoint, const Config& config, const Wal& wal) {
        return checkpoint.requested || checkpoint.commits_since >= config.checkpoint_interval
            || wal.end_block * wal.header.page_size >= config.checkpoint_wal_bytes;
    }

    // writes sealed batches until none is open: one WAL write and one fsync per batch
    static coroutine::Task<> flush_loop(Pager& pager) {
        ZoneScopedN("pager::flush");
        CommitQueue&     commits    = pager.commits;
        CheckpointState& checkpoint = pager.checkpoint;
        Storage&         storage    = pager.storage;
        while (commits.open.tx_count > 0) {
            // a lone WAL is reset by its checkpoint, so nothing may be appended meanwhile
            while (storage.wals.cap == 1 && checkpoint.in_progress) {
                co_await coroutine::wait(checkpoint.done_waiters);
            }

            co_await wait_for_returning_writers(commits, pager.config, storage);

            S64         started    = storage.io->now_us();
            CommitBatch batch      = move(commits.open);
            commits.open           = CommitBatch{};
            commits.open_first_seq = pager.marks.visible + 1;
            coroutine::wake_all(commits.space_waiters);

            // @note heap, not scratch: other transactions run while this suspends
            DynamicArray<wal::PageWrite> writes;
            for (auto& pair : batch.pages) {
                push_back(writes, wal::PageWrite{.page_idx = pair.first, .data = pair.second->value.data});
            }

            Wal& wal = storage.wals[storage.active];
            TracyPlot("pager.batch_tx", S64(batch.tx_count));
            {
                ZoneScopedNC("wal::commit (write,fsync)", 0x4040C0);
                ZoneValue(writes.length);
                co_await wal::commit(wal, *storage.io, TArrayView<const wal::PageWrite>{writes.ptr, writes.length});
            }
            plugin::stat(stat_wal_bytes, wal.capacity_blocks * wal.header.page_size);

            pager.marks.durable = batch.max_seq;
            // versions this batch superseded are garbage once no reader snapshot predates it
            U64 oldest = horizon(pager.readers, pager.marks);
            for (auto& pair : batch.pages) {
                if (CachedPage* page = find(pager.versions.pages, pair.first)) {
                    trim(pager.versions, *page, page_horizon(checkpoint, oldest, pair.first));
                }
            }
            plugin::stat(stat_commit_batch_tx, batch.tx_count);
            plugin::stat(stat_commit_batch_pages, length(batch.pages));
            coroutine::wake_all(commits.durable_waiters);

            S64 now                 = storage.io->now_us();
            commits.expected_tx     = commits.open.tx_count + batch.tx_count;
            commits.expect_until_us = now + (now - started) * S64(pager.config.group_commit_wait_percent) / 100;

            checkpoint.commits_since += batch.tx_count;
            plugin::stat(stat_checkpoint_lag, pager.marks.durable - pager.marks.checkpointed);
            // @note with two WALs a checkpoint still running defers the next one; the active WAL
            // keeps doubling until it ends
            if (checkpoint_due(checkpoint, pager.config, wal)) {
                if (storage.wals.cap == 1) {
                    co_await checkpoint_segment(pager, begin_checkpoint(pager));
                } else if (!checkpoint.in_progress) {
                    start_background_checkpoint(pager);
                } else {
                    plugin::stat(stat_checkpoint_deferred, 1);
                }
            }
        }
    }

    coroutine::Task<U64> commit_transaction(Pager& pager) {
        assert_true(pager.writer.lock.held, "no active write transaction");
        WriteState&  writer  = pager.writer;
        CommitQueue& commits = pager.commits;

        // @note counting does not suspend so page state cannot change
        if (written_page_count(writer) == 0) {
            // a writer that wrote nothing may still have read commits that are not yet durable
            U64 base_seq = writer.base_seq;
            release_private_pages(writer, pager.versions);
            unlock_writer(writer, pager.versions, pager.readers, pager.marks, pager.checkpoint);
            co_await wait_durable(commits, pager.marks, base_seq);
            co_return base_seq;
        }

        while (open_batch_full(commits, pager.config, pager.storage.page_size)) {
            co_await coroutine::wait(commits.space_waiters);
        }

        U64 seq = ++pager.marks.visible;
        publish(writer, pager.versions, pager.checkpoint, horizon(pager.readers, pager.marks), seq, &commits);
        commits.open.tx_count++;
        commits.open.max_seq = seq;
        coroutine::wake_all(commits.arrivals);

        unlock_writer(writer, pager.versions, pager.readers, pager.marks, pager.checkpoint);
        // @note owned by the pager, so a writer's commit waits only for its own batch
        if (!coroutine::running(commits.flusher)) {
            coroutine::start(commits.flusher, flush_loop(pager));
        }
        S64 wait_start = os::monotonic_us();
        {
            ZoneScopedNC("pager::commit_wait", 0xC04040);
            co_await wait_durable(commits, pager.marks, seq);
        }
        plugin::stat(stat_commit_wait_us, os::monotonic_us() - wait_start);

        plugin::stat(stat_tx_committed, 1);
        co_return seq;
    }
}
