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
        U64 wal_initial_bytes            = 4_mb;  // preallocated on create; doubles when a batch does not fit
        U64 wal_max_bytes                = 64_mb; // a batch that would grow the WAL past this checkpoints first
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

    struct DurableWaiter {
        std::coroutine_handle<> handle;
        U64                     seq;
    };

    enum class TxMode : U8 {
        Write,
        Read,
    };

    struct Pager;

    inline constexpr U32 NO_TX_SLOT     = MAX_U32;
    inline constexpr U32 WRITER_TX_SLOT = MAX_U32 - 1;

    // Handle to a transaction, passed to every page access. A value type: safe to copy into
    // cursors, iterators and results. Using it after its transaction ends asserts.
    // @note the writer slot with generation 0 names whichever write transaction is active, for
    // structures that outlive transactions (an engine's table trees); writers are exclusive
    struct Tx {
        Pager* pager      = nullptr;
        U32    slot       = NO_TX_SLOT;
        U32    generation = 0;
    };

    inline Tx writer(Pager& pager) {
        return Tx{.pager = &pager, .slot = WRITER_TX_SLOT, .generation = 0};
    }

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

        Header                         header              = {}; // as the active writer sees it
        Header                         saved_header        = {};
        Header                         durable_header      = {};
        bool                           header_in_write_set = false;
        bool                           writer_active       = false;
        U32                            writer_generation   = 0;
        Deque<std::coroutine_handle<>> tx_waiters; // writers

        bool tx_hold_lock_until_durable = false;
        U64  tx_base_seq                = 0;
        U64  visible_seq                = 0;
        U64  durable_seq                = 0;

        DynamicArray<ReaderState*>     reader_states; // by slot
        DynamicArray<U32>              free_reader_slots;
        Deque<ReaderState*>            readers; // active, oldest first
        U64                            reader_ticket = 0;
        DynamicArray<RetiredVersions>  retired;
        bool                           exclusive_writer = false;
        Deque<std::coroutine_handle<>> reader_gate_waiters;
        Deque<std::coroutine_handle<>> readers_drained_waiters;

        CommitBatch                     open_batch;
        U64                             open_batch_first_seq = 1;
        bool                            flush_in_progress    = false;
        DynamicArray<coroutine::Task<>> flusher; // at most one
        bool                            checkpoint_in_progress = false;
        U64                             wal_reads_in_flight    = 0;
        Deque<DurableWaiter>            durable_waiters;
        Deque<std::coroutine_handle<>>  batch_space_waiters;
        Deque<std::coroutine_handle<>>  wal_read_waiters;

        U64 wal_transaction_count = 0;

        DynamicMap<U64, PageCacheEntry> page_cache;
        DynamicMap<U64, PrivatePage>    tx_pages;
        Arena                           arena{1_mb}; // version nodes and reader states
        PageVersions                    free_versions;
        U64                             spare_pages   = 0; // free nodes still holding a page buffer
        U64                             version_count = 0;

        // @note optional
        Wal wal;

        Pager() = default;
        Pager(aio::FileIOContext* file_io_ctx, os::Handle file, const Header& header, Config config = {}, U64 base_offset = 0);
        Pager(Pager&& other);
        ~Pager();

        Pager& operator=(Pager&& other);

        Pager(const Pager&)            = delete;
        Pager& operator=(const Pager&) = delete;

        operator bool() const {
            return !os::is_zero_handle(this->file);
        }
    };

    coroutine::Task<Header> create(aio::FileIOContext& file_io_ctx, os::Handle file, U64 page_size, U64 base_offset = 0);

    // open: reads header from disk and optionally recovers WAL
    coroutine::Task<> init(Pager& pager, aio::FileIOContext* file_io_ctx, os::Handle file, Config config = {}, U64 base_offset = 0);
    coroutine::Task<> init(Pager& pager, aio::FileIOContext* file_io_ctx, os::Handle file, os::Handle wal_file, Config config = {}, U64 base_offset = 0);
    // open with known header
    coroutine::Task<> init(Pager& pager, aio::FileIOContext* file_io_ctx, os::Handle file, os::Handle wal_file, const Header& header, Config config = {}, U64 base_offset = 0);

    // flush pending writes and mark pager as closed
    coroutine::Task<> destroy(Pager& pager);

    coroutine::Task<> checkpoint(Pager& pager);

    // @note a returned pointer is valid until the transaction ends; within a write transaction
    // every access to a page returns the same buffer
    coroutine::Task<const U8*> rpage(Tx tx, U64 idx);
    coroutine::Task<U8*>       rwpage(Tx tx, U64 idx);
    coroutine::Task<U64>       new_page(Tx tx);
    coroutine::Task<>          delete_page(Tx tx, U64 idx);
    coroutine::Task<>          set_root(Tx tx, U64 page);

    // ========================================================================
    // Transaction RAII
    // ========================================================================
    struct Transaction {
        bool   started_transaction = false;
        Pager* p                   = nullptr;
        TxMode mode                = TxMode::Write;
        // excludes read transactions from begin until the commit is durable, for writers whose
        // effects also live outside the pager (e.g. an engine's in-memory schema)
        bool hold_lock_until_durable = false;
        Tx   handle                  = {};

        Tx tx() const {
            return handle;
        }

        Transaction();
        explicit Transaction(Pager* in_pager, TxMode mode = TxMode::Write);
        Transaction(Transaction&&);
        Transaction& operator=(Transaction&&);
        ~Transaction();

        Transaction(const Transaction&)            = delete;
        Transaction& operator=(const Transaction&) = delete;

        coroutine::Task<> begin();
        coroutine::Task<> commit();
        void              rollback(); // synchronous; used by destructor and explicit rollback callers
    };
}

export namespace plexdb {
    using Pager = pager::Pager;
}
