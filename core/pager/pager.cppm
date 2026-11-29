module;
#include <coroutine>
export module plexdb.pager;

import plexdb.pager.wal;
import plexdb.pager.types;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;

export namespace plexdb::pager {
    struct Config {
        U64 checkpoint_interval          = 1000;  // committed write transactions between checkpoints
        U64 page_cache_pages             = 65536; // cached pages, excluding pinned ones
        U64 group_commit_max_batch_tx    = 256;   // writers wait for the next batch beyond this
        U64 group_commit_max_batch_bytes = 8_mb;
    };

    // Consistency model:
    //   - every committed write transaction gets a sequence number; S(n) is the state after 1..n
    //   - writers run one at a time on S(visible_seq) plus private copies of the pages they touch
    //   - readers see exactly S(snap), snap = durable_seq at begin, for their whole life
    //   - committed page versions are immutable; a flush only advances durable_seq
    //   - a writer releases the writer lock once its versions are published to the open batch,
    //     then its commit returns when the batch is durable (group commit)
    //   - readers take no lock; any number run alongside each other and the writer
    struct PageVersion {
        U8*          data  = nullptr;
        U64          seq   = 0; // commit that produced it; 0 = loaded from disk
        PageVersion* older = nullptr;
    };

    struct PageCacheEntry {
        PageVersion* newest     = nullptr; // newest → oldest
        bool         referenced = false;
    };

    struct PrivatePage {
        U8*  data  = nullptr;
        bool dirty = false;
    };

    // pages committed since the last flush started, written together with one fsync
    struct CommitBatch {
        DynamicMap<U64, PageVersion*> pages; // newest version of each page in the batch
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

    // a read transaction's state, owned by the pager
    struct ReaderState {
        U32                      slot       = 0;
        U32                      generation = 1;
        bool                     active     = false;
        U64                      snap       = 0; // durable_seq at begin
        U64                      ticket     = 0; // begin order, for reclaiming evicted versions
        Header                   header     = {}; // durable header at begin
        Deque<ReaderState*>::Node node{};        // registry, oldest first
    };

    struct RetiredVersions {
        PageVersion* chain;
        U64          ticket; // last reader ticket issued when evicted
    };

    struct Pager {
        aio::FileIOContext* file_io_ctx = nullptr;

        static constexpr U64 alignment   = sizeof(U64);
        os::Handle           file        = os::zero_handle();
        U64                  base_offset = 0;

        Config config = {};

        Header                         header              = {}; // writer view: S(visible_seq) + active writer
        Header                         saved_header        = {};
        Header                         durable_header      = {}; // S(durable_seq), copied by readers at begin
        bool                           header_in_write_set = false;
        bool                           writer_active       = false;
        U32                            writer_generation   = 0;
        Deque<std::coroutine_handle<>> tx_waiters; // writers waiting for the writer lock

        bool tx_hold_lock_until_durable = false;
        U64  tx_base_seq                = 0; // writer: visible_seq at begin
        U64  visible_seq                = 0;
        U64  durable_seq                = 0;

        // readers
        DynamicArray<ReaderState*>     reader_states; // by slot
        DynamicArray<U32>              free_reader_slots;
        Deque<ReaderState*>            readers; // active, oldest first
        U64                            reader_ticket = 0;
        DynamicArray<RetiredVersions>  retired;
        bool                           exclusive_writer = false; // a writer that excludes readers holds or awaits the lock
        Deque<std::coroutine_handle<>> reader_gate_waiters;
        Deque<std::coroutine_handle<>> readers_drained_waiters;

        CommitBatch                     open_batch;
        U64                             open_batch_first_seq = 1;
        bool                            flush_in_progress    = false;
        DynamicArray<coroutine::Task<>> flusher; // the running or last flush loop, at most one
        bool                            checkpoint_in_progress = false;
        U64                             wal_reads_in_flight    = 0;
        Deque<DurableWaiter>            durable_waiters;
        Deque<std::coroutine_handle<>>  batch_space_waiters;
        Deque<std::coroutine_handle<>>  wal_read_waiters;

        U64 wal_transaction_count = 0;

        DynamicMap<U64, PageCacheEntry> page_cache;
        DynamicMap<U64, PrivatePage>    tx_pages;
        DynamicArray<U8*>               free_pages;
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

    // the same operations on the only active transaction of `pager`
    // @note asserts when several transactions are active
    Tx                         sole_transaction(Pager& pager);
    coroutine::Task<const U8*> rpage(Pager& pager, U64 idx);
    coroutine::Task<U8*>       rwpage(Pager& pager, U64 idx);
    coroutine::Task<U64>       new_page(Pager& pager);
    coroutine::Task<>          delete_page(Pager& pager, U64 idx);
    coroutine::Task<>          set_root(Pager& pager, U64 page);

    bool any_transaction_active(const Pager& pager);

    // ========================================================================
    // Transaction RAII
    // ========================================================================
    struct Transaction {
        bool   started_transaction = false;
        Pager* p                   = nullptr;
        TxMode mode                = TxMode::Write;
        // keep readers out from begin until this commit is durable, for writers whose effects are
        // also held outside the pager (e.g. an engine's in-memory schema)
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
