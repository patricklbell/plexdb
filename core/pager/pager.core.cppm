module;
#include <coroutine>
export module plexdb.pager:core;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.arena;
import plexdb.pager.wal;

// Pager state, one plain struct per concern. Only `Config` and `Pager` are exported: callers
// build a `Pager` in place but never touch its parts.
//
// Every committed write gets a sequence number; S(n) is the state after commits 1..n. Committed
// page versions are never modified: a writer works on private copies that become new versions at
// commit, readers select the newest version at or below their snapshot, and a flush only advances
// `durable`. A writer leaves the write lock once its versions are in the open batch; the flusher
// writes each batch with one WAL commit.
namespace plexdb::pager {
    export struct Config {
        U64 page_size = 4_kb; // new databases only
        // checkpoint triggers: WAL size, write transactions
        // @note the WAL doubles when full: stay below a power of two
        U64 checkpoint_wal_bytes         = 48_mb;
        U64 checkpoint_interval          = MAX_U64;
        U64 page_cache_pages             = 65536; // cached pages, excluding pinned ones
        U64 group_commit_max_batch_bytes = 8_mb;  // further writers wait for the next batch
        U64 wal_initial_bytes            = 4_mb;  // preallocated, doubles when full
        // @note bounds the file I/O a checkpoint holds, so WAL writes are not queued behind it
        U64 checkpoint_max_writes_in_flight = 8;
        U64 checkpoint_max_write_bytes      = 32_kb; // adjacent pages are written together up to this
    };

    // checkpointed <= durable <= visible
    struct Watermarks {
        U64 visible      = 0; // the newest commit; the next writer reads from here
        U64 durable      = 0; // the newest commit in the WAL; readers start here
        U64 checkpointed = 0; // every commit up to it is in the db file
    };

    // ========================================================================
    // page versions: the cache
    // ========================================================================
    struct PageVersion {
        U8* data = nullptr;
        U64 seq  = 0; // commit that produced it; 0 = read from disk
    };
    using VersionChain = Stack<PageVersion>; // newest first
    using VersionNode  = VersionChain::Node;

    struct CachedPage {
        VersionChain versions;
        U32          uses        = 0; // by read transactions after the one that loaded it, up to MAX_PAGE_USES
        U64          last_reader = 0; // ticket, 0 before the first
    };
    inline constexpr U32 MAX_PAGE_USES = 3;

    struct PageLoad;

    // Which page to evict, after S3-FIFO. New pages wait in `probation`, a tenth of the cache: one used
    // again by the time it reaches the front moves to `kept`, any other is evicted and remembered for a
    // while. One loaded again while remembered goes to `kept` directly. At the front of `kept` a page
    // goes around once more per use.
    // @invariant every cached page is in exactly one of the two queues
    struct EvictionQueues {
        Deque<U64>        probation;
        Deque<U64>        kept;
        Deque<U64>        free_nodes;
        DynamicArray<U64> remembered; // by hash, a later page takes the place of an earlier one
    };

    struct RetiredVersions {
        VersionChain versions;
        U64          ticket; // last reader ticket issued when retired
    };

    // Committed page versions. Nodes come from `arena` and are reused; page buffers are allocated
    // individually, so a transient peak is returned once its spares exceed a bound.
    struct PageVersions {
        U64                               page_size = 0;
        U64                               limit     = 0; // cached pages before eviction
        DynamicTaggedMap<U64, CachedPage> pages;
        EvictionQueues                    eviction;
        DynamicTaggedMap<U64, PageLoad*>  loads;           // pages being read from disk
        U64                               swept_count = 0; // pages left by the last sweep
        DynamicDeque<RetiredVersions>     retired;         // evicted but visible to older readers, oldest ticket first
        VersionChain                      free;
        U64                               spare_pages = 0; // free nodes with a page buffer
        U64                               count       = 0; // allocated, including private pages
        arena::Arena                      arena{1_mb};
    };

    // ========================================================================
    // readers
    // ========================================================================
    inline constexpr U32 WRITER_SLOT = MAX_U32;

    struct ReaderSlot {
        U32                      slot       = 0;
        U32                      generation = 1; // changes every time the slot is reused
        bool                     active     = false;
        U64                      snap       = 0;
        U64                      ticket     = 0; // begin order
        Deque<ReaderSlot*>::Node node{};
    };

    // Read transactions, the checkpoint's among them. The oldest snapshot is the horizon: no
    // version superseded at or below it can be selected.
    struct Readers {
        DynamicArray<ReaderSlot*> slots; // by slot
        DynamicArray<U32>         free_slots;
        Deque<ReaderSlot*>        active; // oldest first
        U64                       ticket = 0;
        arena::Arena              arena{64_kb};
    };

    // ========================================================================
    // the write transaction
    // ========================================================================
    // A page the transaction accessed.
    // @invariant `node` is the newest committed version until the first write, then a private copy
    struct PrivatePage {
        VersionNode* node  = nullptr;
        bool         dirty = false;
    };

    // What is known of the free-map pages without reading them.
    // @invariant a set bit's block has no free page, as the write transaction sees it
    struct FreeMap {
        DynamicArray<U64> full; // one bit per block; clear, or past the end: may have a free page
    };

    struct WriteState {
        coroutine::Mutex                   lock; // held by the active write transaction
        U32                                generation   = 0;
        U64                                base_seq     = 0; // newest commit at begin
        U64                                extent       = 0; // pages, as the transaction sees it
        U64                                saved_extent = 0; // restored on rollback
        S64                                timestamp    = 0; // newest handed out, also before a restart; written with every commit
        DynamicTaggedMap<U64, PrivatePage> pages;
        FreeMap                            free_map;
    };

    // ========================================================================
    // group commit
    // ========================================================================
    struct CommitBatch {
        DynamicTaggedMap<U64, VersionNode*> pages; // newest version in the batch
        U64                                 tx_count = 0;
        U64                                 max_seq  = 0;
    };

    // transactions of one flush, and the delay until each next commit
    struct AnsweredWriters {
        U64               count = 0;
        DynamicArray<S64> return_us; // ascending, at most `count`
    };

    struct CommitQueue {
        CommitBatch          open;
        U64                  open_first_seq = 1;
        coroutine::JobSet    flusher; // at most one job, which writes batches until none is left
        coroutine::WaitQueue durable_waiters;
        coroutine::WaitQueue space_waiters; // for room in the open batch
        coroutine::WaitQueue arrivals;      // wakes the flusher when a transaction joins the open batch

        AnsweredWriters answered;          // by the last flush
        AnsweredWriters answered_before;   // by the flush before it
        S64             answered_us   = 0; // end of the last flush
        S64             last_flush_us = 0; // duration of the last flush
        S64             flush_us      = 0; // shorter of the last two, ignores a single stall
    };

    // ========================================================================
    // checkpoint
    // ========================================================================
    // @note copies cached versions across suspensions: each page of its WAL keeps the version
    // visible at `snap`, and is not evicted, until it ends
    struct CheckpointState {
        bool                                          in_progress   = false;
        bool                                          requested     = false; // by checkpoint()
        U32                                           segment       = 0;     // segment being copied
        U64                                           snap          = 0;
        const DynamicTaggedMap<U64, wal::LoggedPage>* pages         = nullptr; // WAL index of that segment
        U64                                           commits_since = 0;       // write transactions since the last checkpoint

        coroutine::JobSet    job; // a checkpoint started in the background; the flusher's own run in its job
        coroutine::WaitQueue done_waiters;
    };

    // ========================================================================
    // files
    // ========================================================================
    // commits append to the active WAL, a checkpoint seals it and copies it into the db file while
    // commits continue in the next WAL, or wait if there is only one
    // @invariant only the active WAL and one being checkpointed hold frames, the active one has the
    // greater generation
    export constexpr U32 MAX_WAL_FILE_COUNT = 2;

    struct Storage {
        aio::FileIOContext*  io        = nullptr;
        os::Handle           db        = os::zero_handle();
        U64                  page_size = 0;
        coroutine::WaitQueue read_waiters;

        U32                                  active = 0;
        CappedArray<Wal, MAX_WAL_FILE_COUNT> wals;
        Array<U64, MAX_WAL_FILE_COUNT>       reads_in_flight; // @note by WAL
    };

    // one past the newest generation of any WAL
    U64 next_generation(const Storage& storage);

    // The composition root, one per shard thread.
    // @note built in place and never moved: waiters and background jobs point back at it
    export struct Pager {
        Config          config = {};
        Watermarks      marks;
        Readers         readers;
        PageVersions    versions;
        WriteState      writer;
        CommitQueue     commits;
        CheckpointState checkpoint;
        Storage         storage;

        Pager() = default;
        ~Pager();

        Pager(const Pager&)            = delete;
        Pager& operator=(const Pager&) = delete;
        Pager(Pager&&)                 = delete;
        Pager& operator=(Pager&&)      = delete;
    };
}
