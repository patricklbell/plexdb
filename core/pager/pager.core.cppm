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
        U64 page_size = 4_kb; // of a new database; an existing one keeps its own
        // a checkpoint starts once the WAL holds this much, or after this many write transactions
        // @note the WAL doubles when full, so just under a power of two leaves room for the batch that crosses it
        U64 checkpoint_wal_bytes         = 48_mb;
        U64 checkpoint_interval          = MAX_U64;
        U64 page_cache_pages             = 65536; // cached pages, excluding pinned ones
        U64 group_commit_max_batch_bytes = 8_mb;  // writers wait for the next batch beyond this
        U64 wal_initial_bytes            = 4_mb;  // preallocated on create; doubles whenever a batch does not fit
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
        bool         referenced = false;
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
        U64                               clock_hand = 0; // entry of `pages` where the next eviction sweep starts
        DynamicDeque<RetiredVersions>     retired;        // evicted, still visible to older readers; oldest ticket first
        VersionChain                      free;
        U64                               spare_pages = 0; // free nodes still holding a page buffer
        U64                               count       = 0; // versions allocated, including private pages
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
    struct PrivatePage {
        VersionNode* node  = nullptr;
        bool         dirty = false;
    };

    struct WriteState {
        coroutine::Mutex                   lock; // held by the active write transaction
        U32                                generation   = 0;
        U64                                base_seq     = 0; // the newest commit when it began
        U64                                extent       = 0; // pages in the database as it sees it
        U64                                saved_extent = 0; // restored on rollback
        DynamicTaggedMap<U64, PrivatePage> pages;            // its private page copies
    };

    // ========================================================================
    // group commit
    // ========================================================================
    struct CommitBatch {
        DynamicTaggedMap<U64, VersionNode*> pages; // newest version of each page in the batch
        U64                                 tx_count = 0;
        U64                                 max_seq  = 0;
    };

    // the transactions a flush answered, and how long after it each next commit arrived
    struct AnsweredWriters {
        U64               count = 0;
        DynamicArray<S64> return_us; // ascending, at most `count`
    };

    struct CommitQueue {
        CommitBatch          open;
        U64                  open_first_seq = 1;
        coroutine::Job       flusher; // running while a batch is being written
        coroutine::WaitQueue durable_waiters;
        coroutine::WaitQueue space_waiters; // for room in the open batch
        coroutine::WaitQueue arrivals;      // the flusher, for transactions to join the open batch

        // measured to tell whether the next flush should wait for writers to return
        AnsweredWriters answered;          // by the last flush
        AnsweredWriters answered_before;   // by the one before it
        S64             answered_us   = 0; // when the last flush ended
        S64             last_flush_us = 0; // how long it took
        S64             flush_us      = 0; // the shorter of the last two, so that one stall is not waited out again
    };

    // ========================================================================
    // checkpoint
    // ========================================================================
    // @note copies cached versions across suspensions: each page of its WAL keeps the version
    // visible at `snap`, and is not evicted, until it ends
    struct CheckpointState {
        bool                                        in_progress   = false;
        bool                                        requested     = false; // by checkpoint(), for the flusher to start after its current commit
        U32                                         segment       = 0;     // being copied into the db file
        U64                                         snap          = 0;
        const DynamicTaggedMap<U64, wal::FrameRef>* pages         = nullptr; // its WAL's index while running
        U64                                         commits_since = 0;       // write transactions committed since the last one

        coroutine::Job       job; // when running in the background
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
