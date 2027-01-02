module;
#include <coroutine>
export module plexdb.pager;

export import :core;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;

export namespace plexdb::pager {
    // @note the files are owned by the caller
    struct PagerOptions {
        os::Handle db;
        // @note at least one; more than one hides a checkpoint's latency from commits
        CappedArray<os::Handle, MAX_WAL_FILE_COUNT> wal;
        Config                                      config = {};
    };

    // opens the database, recovering the WAL, or formats `options.db` as a new database when it is
    // empty. Returns true when it formatted one.
    // @note `io` must outlive the pager
    coroutine::Task<bool> open(Pager& pager, aio::FileIOContext& io, PagerOptions options);
    // ends the write transaction, if any, and waits for background work; no reader may be active
    coroutine::Task<> close(Pager& pager);
    // waits until no commit is being written and no checkpoint runs in the background
    coroutine::Task<> wait_idle(Pager& pager);

    // copies every durable commit into the db file and empties the WAL
    coroutine::Task<> checkpoint(Pager& pager);

    U64 page_size(const Pager& pager);

    // ========================================================================
    // Handles
    //   Name a transaction for page accesses. Values: safe to copy into cursors, iterators and
    //   results. Using one after its transaction ends asserts, as the generation changes every
    //   time the transaction's slot is reused. A write handle reads too.
    // ========================================================================
    struct ReadHandle {
        Pager* pager      = nullptr;
        U32    slot       = 0;
        U32    generation = 0;
    };

    struct WriteHandle {
        Pager* pager      = nullptr;
        U32    generation = 0;

        operator ReadHandle() const;
    };

    template<typename H>
    concept Handle = Either<H, ReadHandle, WriteHandle>;

    // whether the pages `tx` reads cannot change before it ends, as the writer's can
    bool is_snapshot(ReadHandle tx);
    bool is_snapshot(WriteHandle tx);

    // @note a returned pointer is valid until the transaction ends. In a write transaction the first
    // rwpage() of a page moves it: pointers from an earlier rpage() keep showing the old contents
    coroutine::Task<const U8*> rpage(ReadHandle tx, U64 idx);
    coroutine::Task<const U8*> rpage(WriteHandle tx, U64 idx);
    coroutine::Task<U8*>       rwpage(WriteHandle tx, U64 idx);
    // a zeroed page
    coroutine::Task<U64> new_page(WriteHandle tx);
    coroutine::Task<>    delete_page(WriteHandle tx, U64 idx);

    // ========================================================================
    // Transactions
    //   Move-only owners that end their transaction when destroyed: a read ends, a write rolls
    //   back. Ending never does IO. Pass `handle` to page accesses.
    // ========================================================================

    // sees the database as of the last durable commit when it began, and never waits for writers
    struct ReadTx {
        ReadHandle handle = {};

        ReadTx() = default;
        explicit ReadTx(ReadHandle handle);
        ReadTx(ReadTx&& other);
        ReadTx& operator=(ReadTx&& other);
        ~ReadTx();

        ReadTx(const ReadTx&)            = delete;
        ReadTx& operator=(const ReadTx&) = delete;
    };

    // write transactions run one at a time
    struct WriteTx {
        WriteHandle handle = {};

        WriteTx() = default;
        explicit WriteTx(WriteHandle handle);
        WriteTx(WriteTx&& other);
        WriteTx& operator=(WriteTx&& other);
        ~WriteTx();

        WriteTx(const WriteTx&)            = delete;
        WriteTx& operator=(const WriteTx&) = delete;
    };

    coroutine::Task<ReadTx> begin_read(Pager& pager);
    void                    end(ReadTx& tx); // no-op when already ended

    coroutine::Task<WriteTx> begin_write(Pager& pager);
    // microseconds of the clock, but always above every timestamp of an earlier committed transaction,
    // also across restarts
    S64 next_timestamp(const WriteTx& tx);
    // `wanted` if it is later than every one before it, otherwise the first that is
    S64 next_timestamp(const WriteTx& tx, S64 wanted);
    // returns once the transaction is durable, with the seq of the state it is part of
    coroutine::Task<U64> commit(WriteTx&& tx);
    void                 rollback(WriteTx& tx); // no-op when already ended
    // rollback, returning once every commit the transaction may have read is durable
    coroutine::Task<> abort(WriteTx&& tx);

    bool active(const ReadTx& tx);
    bool active(const WriteTx& tx);

    // A commit seq names the database state after that many commits. A read transaction sees
    // every commit up to its snapshot; a commit becomes visible to new readers once durable.
    U64 read_snapshot(const ReadTx& tx);
    // the seq the transaction's commit takes if it writes anything
    U64 next_commit_seq(const WriteTx& tx);
    // no read transaction, current or future, has an older snapshot
    U64 oldest_snapshot(const Pager& pager);
    // the snapshot of a read transaction begun now
    U64 durable_snapshot(const Pager& pager);

    // asserts the invariants that hold between operations
    void validate(const Pager& pager);
}

export namespace plexdb {
    using Pager = pager::Pager;
}
