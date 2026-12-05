module;
#include <coroutine>
export module plexdb.pager;

import plexdb.pager.wal;
import plexdb.pager.types;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.arena;

export namespace plexdb::pager {
    struct Config {
        U64 checkpoint_interval          = 1000;  // committed write transactions between checkpoints
        U64 page_cache_pages             = 65536; // cached pages, excluding pinned ones
        U64 group_commit_max_batch_tx    = 256;   // writers wait for the next batch beyond this
        U64 group_commit_max_batch_bytes = 8_mb;
        U64 wal_initial_bytes            = 4_mb; // preallocated on create; doubles whenever a batch does not fit
        // @note bounds the file I/O a checkpoint holds, so WAL writes are not queued behind it
        U64 checkpoint_max_writes_in_flight = 8;
        U64 checkpoint_max_write_bytes      = 32_kb; // adjacent pages are written together up to this
    };

    // The WAL is one or two segments; commits append to the active one. With two, a checkpoint
    // seals the active segment and copies it into the db file in the background while commits
    // continue in the other. With one, commits wait for the checkpoint.
    struct WalFiles {
        os::Handle primary   = os::zero_handle();
        os::Handle secondary = os::zero_handle(); // optional

        WalFiles(os::Handle primary, os::Handle secondary = os::zero_handle())
            : primary(primary)
            , secondary(secondary) {
        }
    };

    // Transactions:
    //   - write transactions run one at a time; commit returns once the transaction is durable
    //   - a read transaction sees the database as of the last durable commit when it began, for
    //     its whole life, and never waits for writers
    struct PageVersion {
        U8* data = nullptr;
        U64 seq  = 0; // commit that produced it; 0 = read from disk
    };
    using PageVersions = Stack<PageVersion>; // newest first
    using VersionNode  = PageVersions::Node;

    struct PageCacheEntry {
        PageVersions versions;
        bool         referenced = false;
    };

    struct PrivatePage {
        VersionNode* node  = nullptr;
        bool         dirty = false;
    };

    struct CommitBatch {
        DynamicMap<U64, VersionNode*> pages; // newest version of each page in the batch
        Header                        header     = {};
        bool                          has_header = false;
        U64                           tx_count   = 0;
        U64                           max_seq    = 0;
    };

    enum class WriteKind : U8 {
        Normal,
        // also keeps read transactions out from begin until the commit is released, for writers
        // whose effects also live outside the pager
        Exclusive,
    };

    struct CheckpointState {
        bool   in_progress      = false;
        bool   requested        = false; // by checkpoint(), for the flush loop to start after its current commit
        U32    segment          = 0;     // being copied into the db file
        U64    snap             = 0;     // versions visible at it are kept until the checkpoint ends
        U64    checkpointed_seq = 0;     // every commit up to it is in the db file
        Header header           = {};    // as of snap

        coroutine::Job       job; // when running in the background
        coroutine::WaitQueue done_waiters;
    };

    struct Pager;

    inline constexpr U32 NO_TX_SLOT     = MAX_U32;
    inline constexpr U32 WRITER_TX_SLOT = MAX_U32 - 1;

    // Handle to a transaction, passed to every page access. A value type: safe to copy into
    // cursors, iterators and results. Using it after its transaction ends asserts: `generation`
    // changes every time `slot` is reused.
    struct Tx {
        Pager* pager      = nullptr;
        U32    slot       = NO_TX_SLOT;
        U32    generation = 0;
    };

    struct ReaderState {
        U32                       slot       = 0;
        U32                       generation = 1;
        bool                      active     = false;
        U64                       snap       = 0;
        U64                       ticket     = 0; // begin order
        Header                    header     = {};
        Deque<ReaderState*>::Node node{};
    };

    struct RetiredVersions {
        PageVersions versions;
        U64          ticket; // last reader ticket issued when retired
    };

    struct Pager {
        aio::FileIOContext* file_io_ctx = nullptr;

        static constexpr U64 alignment   = sizeof(U64);
        os::Handle           file        = os::zero_handle();
        U64                  base_offset = 0;

        Config config = {};

        Header           header              = {}; // as the active writer sees it
        Header           saved_header        = {};
        Header           durable_header      = {};
        bool             header_in_write_set = false;
        U32              writer_generation   = 0;
        coroutine::Mutex tx_lock; // held by the active write transaction

        bool tx_hold_lock_until_durable = false;
        U64  tx_base_seq                = 0;
        U64  visible_seq                = 0;
        U64  durable_seq                = 0;

        DynamicArray<ReaderState*>    reader_states; // by slot
        DynamicArray<U32>             free_reader_slots;
        Deque<ReaderState*>           readers; // active, oldest first
        U64                           reader_ticket = 0;
        DynamicArray<RetiredVersions> retired;
        bool                          exclusive_writer = false;
        coroutine::WaitQueue          reader_gate_waiters;
        coroutine::WaitQueue          readers_drained_waiters;

        CommitBatch          open_batch;
        U64                  open_batch_first_seq = 1;
        coroutine::Job       flusher; // running while a batch is being written
        CheckpointState      checkpoint_state;
        Array<U64, 2>        wal_reads_in_flight; // by segment
        coroutine::WaitQueue durable_waiters;
        coroutine::WaitQueue batch_space_waiters;
        coroutine::WaitQueue wal_read_waiters;

        U64 wal_transaction_count = 0;

        DynamicMap<U64, PageCacheEntry> page_cache;
        DynamicMap<U64, PrivatePage>    tx_pages;
        Arena                           arena{1_mb}; // version nodes and reader states
        PageVersions                    free_versions;
        U64                             spare_pages   = 0; // free nodes still holding a page buffer
        U64                             version_count = 0;

        // @note optional; segment 1 only with two WAL files
        Array<Wal, 2> wal;
        U32           active_wal = 0;

        // @note built in place and never moved: waiters and background jobs point back at it
        Pager() = default;
        ~Pager();

        Pager(const Pager&)            = delete;
        Pager& operator=(const Pager&) = delete;
        Pager(Pager&&)                 = delete;
        Pager& operator=(Pager&&)      = delete;

        operator bool() const {
            return !os::is_zero_handle(this->file);
        }
    };

    coroutine::Task<Header> create(aio::FileIOContext& file_io_ctx, os::Handle file, U64 page_size, U64 base_offset = 0);

    // open: reads header from disk and optionally recovers WAL
    coroutine::Task<> init(Pager& pager, aio::FileIOContext* file_io_ctx, os::Handle file, Config config = {}, U64 base_offset = 0);
    coroutine::Task<> init(Pager& pager, aio::FileIOContext* file_io_ctx, os::Handle file, WalFiles wal_files, Config config = {}, U64 base_offset = 0);
    // open a file just made by create()
    coroutine::Task<> init(Pager& pager, aio::FileIOContext* file_io_ctx, os::Handle file, const Header& header, Config config = {}, U64 base_offset = 0);
    coroutine::Task<> init(Pager& pager, aio::FileIOContext* file_io_ctx, os::Handle file, WalFiles wal_files, const Header& header, Config config = {}, U64 base_offset = 0);

    // flush pending writes and mark pager as closed
    coroutine::Task<> destroy(Pager& pager);

    // copies every durable commit into the db file and empties the WAL
    coroutine::Task<> checkpoint(Pager& pager);

    // @note a returned pointer is valid until the transaction ends; within a write transaction
    // every access to a page returns the same buffer
    coroutine::Task<const U8*> rpage(Tx tx, U64 idx);
    coroutine::Task<U8*>       rwpage(Tx tx, U64 idx);
    coroutine::Task<U64>       new_page(Tx tx);
    coroutine::Task<>          delete_page(Tx tx, U64 idx);
    coroutine::Task<>          set_root(Tx tx, U64 page);

    // ========================================================================
    // Transactions
    //   Owners are move-only and end their transaction when destroyed: a read ends, a write rolls
    //   back, a held commit is released. Ending never does IO. Pass `handle` to page accesses.
    // ========================================================================

    // sees the database as of the last durable commit when it began, and never waits for writers
    struct ReadTx {
        Tx handle = {};

        ReadTx() = default;
        explicit ReadTx(Tx handle);
        ReadTx(ReadTx&& other);
        ReadTx& operator=(ReadTx&& other);
        ~ReadTx();

        ReadTx(const ReadTx&)            = delete;
        ReadTx& operator=(const ReadTx&) = delete;
    };

    // write transactions run one at a time
    struct WriteTx {
        Tx handle = {};

        WriteTx() = default;
        explicit WriteTx(Tx handle);
        WriteTx(WriteTx&& other);
        WriteTx& operator=(WriteTx&& other);
        ~WriteTx();

        WriteTx(const WriteTx&)            = delete;
        WriteTx& operator=(const WriteTx&) = delete;
    };

    // a durable commit that still holds the writer lock (and an exclusive writer's reader gate)
    struct Held {
        Pager* pager = nullptr;

        Held() = default;
        explicit Held(Pager* pager);
        Held(Held&& other);
        Held& operator=(Held&& other);
        ~Held();

        Held(const Held&)            = delete;
        Held& operator=(const Held&) = delete;
    };

    coroutine::Task<ReadTx> begin_read(Pager& pager);
    void                    end(ReadTx& tx); // no-op when already ended

    coroutine::Task<WriteTx> begin_write(Pager& pager, WriteKind kind = WriteKind::Normal);
    // returns once the transaction is durable
    coroutine::Task<> commit(WriteTx& tx);
    // commit, keeping the writer lock until the result is released, for writers that publish state
    // outside the pager before others may observe the commit
    coroutine::Task<Held> commit_and_hold(WriteTx& tx);
    void                  release(Held& held);   // no-op when already released
    void                  rollback(WriteTx& tx); // no-op when already ended
    // rollback, returning once every commit the transaction may have read is durable
    coroutine::Task<> abort(WriteTx& tx);

    bool active(const ReadTx& tx);
    bool active(const WriteTx& tx);
}

export namespace plexdb {
    using Pager = pager::Pager;
}
