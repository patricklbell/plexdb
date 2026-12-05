module;
#include <coroutine>
export module plexdb.pager:core;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.arena;
import plexdb.plugin;
import plexdb.pager.wal;

// Pager state, one plain struct per concern. Only `Config` and `Pager` are exported: callers
// build a `Pager` in place but never touch its parts. Internal functions take only the parts they
// use; those that order several concerns (commit, flush, checkpoint, open) take the `Pager`.
//
// Every committed write gets a sequence number; S(n) is the state after commits 1..n. Committed
// page versions are never modified: a writer works on private copies that become new versions at
// commit, readers select the newest version at or below their snapshot, and a flush only advances
// `durable`. A writer leaves the write lock once its versions are in the open batch; the flusher
// writes each batch with one WAL commit.
namespace plexdb::pager {
    export struct Config {
        U64 page_size                    = 4_kb;  // of a new database; an existing one keeps its own
        U64 checkpoint_interval          = 1000;  // committed write transactions between checkpoints
        U64 page_cache_pages             = 65536; // cached pages, excluding pinned ones
        U64 group_commit_max_batch_tx    = 256;   // writers wait for the next batch beyond this
        U64 group_commit_max_batch_bytes = 8_mb;
        U64 wal_initial_bytes            = 4_mb; // preallocated on create; doubles whenever a batch does not fit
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
        U64                           page_size = 0;
        U64                           limit     = 0; // cached pages before eviction
        DynamicMap<U64, CachedPage>   pages;
        DynamicArray<RetiredVersions> retired; // evicted, still visible to older readers
        VersionChain                  free;
        U64                           spare_pages = 0; // free nodes still holding a page buffer
        U64                           count       = 0; // versions allocated, including private pages
        arena::Arena                  arena{1_mb};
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
        coroutine::Mutex             lock; // held by the active write transaction
        U32                          generation   = 0;
        U64                          base_seq     = 0; // the newest commit when it began
        U64                          extent       = 0; // pages in the database as it sees it
        U64                          saved_extent = 0; // restored on rollback
        DynamicMap<U64, PrivatePage> pages;            // its private page copies
    };

    // ========================================================================
    // group commit
    // ========================================================================
    struct CommitBatch {
        DynamicMap<U64, VersionNode*> pages; // newest version of each page in the batch
        U64                           tx_count = 0;
        U64                           max_seq  = 0;
    };

    struct CommitQueue {
        CommitBatch          open;
        U64                  open_first_seq = 1;
        coroutine::Job       flusher; // running while a batch is being written
        coroutine::WaitQueue durable_waiters;
        coroutine::WaitQueue space_waiters; // for room in the open batch
    };

    // ========================================================================
    // checkpoint
    // ========================================================================
    // @note copies cached versions across suspensions: each page of its WAL keeps the version
    // visible at `snap`, and is not evicted, until it ends
    struct CheckpointState {
        bool                                  in_progress   = false;
        bool                                  requested     = false; // by checkpoint(), for the flusher to start after its current commit
        U32                                   segment       = 0;     // being copied into the db file
        U64                                   snap          = 0;
        const DynamicMap<U64, wal::FrameRef>* pages         = nullptr; // its WAL's index while running
        U64                                   commits_since = 0;       // write transactions committed since the last one

        coroutine::Job       job; // when running in the background
        coroutine::WaitQueue done_waiters;
    };

    // ========================================================================
    // files
    // ========================================================================
    // The WAL is one or two segments; commits append to the active one. With two, a checkpoint
    // seals the active segment and copies it into the db file in the background while commits
    // continue in the other. With one, commits wait for the checkpoint.
    struct Storage {
        aio::FileIOContext*  io        = nullptr;
        os::Handle           db        = os::zero_handle();
        U64                  page_size = 0;
        Array<Wal, 2>        wals; // wal 1 only with two WAL files
        U32                  active = 0;
        Array<U64, 2>        reads_in_flight; // by WAL
        coroutine::WaitQueue read_waiters;
    };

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

    extern plugin::Producer pager_producer;

    // ========================================================================
    // pager.versions.cpp
    // ========================================================================
    VersionNode* alloc_version(PageVersions& versions, U64 seq, bool zero);
    void         free_version(PageVersions& versions, VersionNode* node);
    VersionNode* version_at(const CachedPage& page, U64 snap);
    // drops versions older than the newest one visible at `horizon`
    void trim(PageVersions& versions, CachedPage& page, U64 horizon);
    // frees evicted versions no reader can still hold
    void release_retired(PageVersions& versions, const Readers& readers);
    void evict_if_needed(PageVersions& versions, const Readers& readers, const Watermarks& marks, const WriteState& writer, const CheckpointState& checkpoint);
    // @note node memory is the arena's, released with the pager
    void free_all(PageVersions& versions, WriteState& writer);
    // ensures `idx` has a committed version, loading the durable copy on a miss
    coroutine::Task<> ensure_cached(PageVersions& versions, Storage& storage, U64 idx);

    // ========================================================================
    // pager.readers.cpp
    // ========================================================================
    U32         open_reader(Readers& readers, U64 snap);
    ReaderSlot& reader_at(Readers& readers, U32 slot, U32 generation);
    void        end_reader(Readers& readers, U32 slot);
    // the oldest snapshot any reader, current or future, can select a version for
    U64 horizon(const Readers& readers, const Watermarks& marks);
    // the oldest snapshot that can select a version of page `idx`
    U64  page_horizon(const CheckpointState& checkpoint, U64 horizon, U64 idx);
    bool checkpoint_holds(const CheckpointState& checkpoint, U64 idx);

    // ========================================================================
    // pager.write.cpp
    // ========================================================================
    coroutine::Task<> lock_writer(WriteState& writer, const Watermarks& marks);
    // the writer's private copy of `idx`; every access in the transaction returns it
    coroutine::Task<U8*> writer_page(WriteState& writer, PageVersions& versions, Storage& storage, U64 idx, bool write);
    // gives `idx` a zeroed, dirty private copy without reading it
    void private_page_zeroed(WriteState& writer, PageVersions& versions, U64 idx);
    U64  written_page_count(const WriteState& writer);
    // publishes the writer's pages as versions `seq`, adding them to the open batch if given
    void publish(WriteState& writer, PageVersions& versions, const CheckpointState& checkpoint, U64 horizon, U64 seq, CommitQueue* commits);
    void release_private_pages(WriteState& writer, PageVersions& versions);
    // ends the write transaction once its pages are published or released
    void unlock_writer(WriteState& writer, PageVersions& versions, const Readers& readers, const Watermarks& marks, const CheckpointState& checkpoint);
    void rollback_transaction(Pager& pager);

    // ========================================================================
    // pager.freemap.cpp
    // ========================================================================
    coroutine::Task<U64> allocate_page(WriteState& writer, PageVersions& versions, Storage& storage);
    coroutine::Task<>    free_page(WriteState& writer, PageVersions& versions, Storage& storage, U64 idx);

    // ========================================================================
    // pager.commit.cpp
    // ========================================================================
    coroutine::Task<>    wait_durable(CommitQueue& commits, const Watermarks& marks, U64 seq);
    coroutine::Task<U64> commit_transaction(Pager& pager);

    // ========================================================================
    // pager.checkpoint.cpp
    // ========================================================================
    U32               begin_checkpoint(Pager& pager);
    coroutine::Task<> checkpoint_segment(Pager& pager, U32 segment);
    void              start_background_checkpoint(Pager& pager);

    // ========================================================================
    // pager.open.cpp
    // ========================================================================
    coroutine::Task<> load_extent(Storage& storage, WriteState& writer);
}
