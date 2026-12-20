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
import plexdb.pager.types;

// Copies a WAL's frames into the db file as of the last commit before it was sealed, then resets
// it. Pages are written in page order, adjacent ones together, by a bounded number of workers so
// the file I/O queue stays mostly free for WAL writes.
namespace plexdb::pager {
    static plugin::Stat stat_checkpoint{&pager_producer, "checkpoint.executed", plugin::StatType::Counter};

    struct CheckpointPage {
        U64           page_idx;
        wal::FrameRef frame;
        const U8*     data; // cached version at the snapshot, or nullptr to read the frame back
    };

    struct CheckpointRun {
        U64 first; // into the sorted pages
        U64 count;
    };

    static void sift_down(TArrayView<CheckpointPage> pages, U64 root, U64 end) {
        while (2 * root + 1 < end) {
            U64 child = 2 * root + 1;
            child += U64(child + 1 < end && pages[child].page_idx < pages[child + 1].page_idx);
            if (pages[root].page_idx >= pages[child].page_idx) {
                return;
            }
            swap(pages[root], pages[child]);
            root = child;
        }
    }

    static void sort_by_page(TArrayView<CheckpointPage> pages) {
        for (U64 i = pages.length / 2; i > 0; i--) {
            sift_down(pages, i - 1, pages.length);
        }
        for (U64 end = pages.length; end > 1; end--) {
            swap(pages[0], pages[end - 1]);
            sift_down(pages, 0, end - 1);
        }
    }

    static coroutine::Task<> checkpoint_worker(Storage* storage, Wal* wal, TArrayView<const CheckpointPage> pages, TArrayView<const CheckpointRun> runs, U64* next_run, U8* buffer) {
        U64 page_size = storage->page_size;
        while (*next_run < runs.length) {
            CheckpointRun run = runs[(*next_run)++];
            for (U64 i = 0; i < run.count; i++) {
                const CheckpointPage& page = pages[run.first + i];
                U8*                   dst  = buffer + i * page_size;
                if (page.data) {
                    os::memory_copy(dst, page.data, page_size);
                } else {
                    co_await wal::read_frame(*wal, *storage->io, page.page_idx, page.frame, dst);
                }
            }
            U64 start = page_size * pages[run.first].page_idx;
            co_await aio::file_write(*storage->io, storage->db, Rng1U64{.start = start, .end = start + run.count * page_size}, buffer);
        }
    }

    U64 next_generation(const Storage& storage) {
        U64 newest = 0;
        for (const Wal& wal : storage.wals) {
            newest = max(newest, wal.header.generation);
        }
        return newest + 1;
    }

    U32 begin_checkpoint(Pager& pager) {
        CheckpointState& state   = pager.checkpoint;
        Storage&         storage = pager.storage;
        assert_true(!state.in_progress, "checkpoint already running");

        // the next WAL is the oldest of the others
        U32 segment = storage.active;
        for (U32 w = 0; w < storage.wals.cap; w++) {
            U64 oldest = storage.active == segment ? ~U64(0) : storage.wals[storage.active].header.generation;
            if (w != segment && storage.wals[w].header.generation < oldest) {
                storage.active = w;
            }
        }
        assert_true(storage.wals.cap == 1 || storage.wals[storage.active].frame_count == 0, "checkpoint: next WAL is not empty");

        state.in_progress   = true;
        state.requested     = false;
        state.segment       = segment;
        state.snap          = pager.marks.durable;
        state.pages         = &storage.wals[segment].wal_index;
        state.commits_since = 0;
        return segment;
    }

    void start_background_checkpoint(Pager& pager) {
        coroutine::start(pager.checkpoint.job, checkpoint_segment(pager, begin_checkpoint(pager)));
    }

    coroutine::Task<> checkpoint_segment(Pager& pager, U32 segment) {
        ZoneScopedN("pager::checkpoint");
        CheckpointState& state     = pager.checkpoint;
        Storage&         storage   = pager.storage;
        Wal&             wal       = storage.wals[segment];
        U64              page_size = storage.page_size;
        U64              snap      = state.snap;

        // @note heap, not scratch: other transactions run while this suspends
        DynamicArray<CheckpointPage> pages;
        for (auto& pair : wal.wal_index) {
            const U8* data = nullptr;
            if (CachedPage* page = find(pager.versions.pages, pair.first)) {
                if (VersionNode* v = version_at(*page, snap)) {
                    data = v->value.data;
                }
            }
            push_back(pages, CheckpointPage{.page_idx = pair.first, .frame = pair.second, .data = data});
        }
        sort_by_page(TArrayView<CheckpointPage>{pages.ptr, pages.length});

        U64                         max_run_pages = max(pager.config.checkpoint_max_write_bytes / page_size, 1_u64);
        DynamicArray<CheckpointRun> runs;
        for (U64 i = 0; i < pages.length; i++) {
            bool extends = runs.length > 0 && runs[runs.length - 1].count < max_run_pages
                        && pages[i - 1].page_idx + 1 == pages[i].page_idx;
            if (extends) {
                runs[runs.length - 1].count++;
            } else {
                push_back(runs, CheckpointRun{.first = i, .count = 1});
            }
        }

        U64 worker_count = min(max(pager.config.checkpoint_max_writes_in_flight, 1_u64), runs.length);
        if (worker_count > 0) {
            UniquePtr<U8>     buffers{os::allocate(worker_count * max_run_pages * page_size)};
            coroutine::JobSet workers;
            U64               next_run = 0;
            for (U64 i = 0; i < worker_count; i++) {
                coroutine::spawn(workers, checkpoint_worker(&storage, &wal, TArrayView<const CheckpointPage>{pages.ptr, pages.length}, TArrayView<const CheckpointRun>{runs.ptr, runs.length}, &next_run, buffers.ptr + i * max_run_pages * page_size));
            }
            co_await coroutine::join_all(workers);
        }

        // the db file now holds the extent as of the checkpoint's snapshot
        U64 extent        = 0;
        U64 extent_offset = EXTENT_PAGE * page_size;
        co_await aio::file_read(*storage.io, storage.db, Rng1U64{.start = extent_offset, .end = extent_offset + sizeof(extent)}, &extent);
        aio::file_resize(*storage.io, storage.db, extent * page_size);
        co_await aio::file_sync(*storage.io, storage.db);
        // later misses read the db file, which now holds every page of the WAL; wait out reads
        // already in flight against it before its frames can be discarded
        state.pages = nullptr;
        clear(wal.wal_index);
        while (storage.reads_in_flight[segment] > 0) {
            co_await coroutine::wait(storage.read_waiters);
        }
        co_await wal::reset(wal, *storage.io, next_generation(storage));

        state.in_progress        = false;
        pager.marks.checkpointed = snap;
        plugin::stat(stat_checkpoint, 1);
        coroutine::wake_all(state.done_waiters);
    }

    coroutine::Task<> checkpoint(Pager& pager) {
        CheckpointState& state  = pager.checkpoint;
        U64              target = pager.marks.durable;
        // @note always starts one, so the WAL is empty afterwards when nothing commits meanwhile
        bool started = false;
        while (!started || state.in_progress || pager.marks.checkpointed < target) {
            if (state.in_progress) {
                co_await coroutine::wait(state.done_waiters);
            } else if (!coroutine::running(pager.commits.flusher)) {
                started = true;
                co_await checkpoint_segment(pager, begin_checkpoint(pager));
            } else {
                // the flusher starts it after its current commit, so this need not wait for it to go idle
                started         = true;
                state.requested = true;
                co_await coroutine::wait(state.done_waiters);
            }
        }
    }
}
