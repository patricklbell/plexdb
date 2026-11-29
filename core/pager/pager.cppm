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
        U64 checkpoint_interval = 1000;  // committed write transactions between checkpoints
        U64 page_cache_pages    = 65536; // cached page versions, excluding pinned ones
    };

    // Consistency model:
    //   - every committed write transaction gets a sequence number; S(n) is the state after 1..n
    //   - writers run one at a time on S(visible_seq) plus private copies of the pages they touch
    //   - readers see exactly S(snap), snap = durable_seq at begin, for their whole life
    //   - committed page versions are immutable; a flush only advances durable_seq
    // @note one transaction is active at a time, so the active transaction's snapshot lives here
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

    enum class TxMode : U8 {
        Write,
        Read,
    };

    struct Pager {
        aio::FileIOContext* file_io_ctx = nullptr;

        static constexpr U64 alignment   = sizeof(U64);
        os::Handle           file        = os::zero_handle();
        U64                  base_offset = 0;

        Config config = {};

        Header                         header              = {}; // writer view: S(visible_seq) + active writer
        Header                         saved_header        = {};
        Header                         durable_header      = {}; // reader view: S(durable_seq)
        bool                           header_in_write_set = false;
        bool                           transaction_active  = false;
        Deque<std::coroutine_handle<>> tx_waiters;

        TxMode tx_mode     = TxMode::Write;
        U64    tx_snap     = 0;
        U64    visible_seq = 0;
        U64    durable_seq = 0;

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

    // @note require an active write transaction
    coroutine::Task<> set_root(Pager& pager, U64 page);

    // @note a returned pointer is valid until the transaction ends; within a write transaction
    // every access to a page returns the same buffer
    coroutine::Task<const U8*> rpage(Pager& pager, U64 idx);
    coroutine::Task<U8*>       rwpage(Pager& pager, U64 idx);

    coroutine::Task<U64> new_page(Pager& pager);
    coroutine::Task<>    delete_page(Pager& pager, U64 idx);

    // ========================================================================
    // Transaction RAII
    // ========================================================================
    struct Transaction {
        bool   started_transaction = false;
        Pager* p                   = nullptr;
        TxMode mode                = TxMode::Write;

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
