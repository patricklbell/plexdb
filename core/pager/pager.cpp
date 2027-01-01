module;
#include <coroutine>

module plexdb.pager;

import :internal;

import plexdb.base;
import plexdb.plugin;
import plexdb.coroutine;

namespace plexdb::pager {
    plugin::Producer pager_producer{"otlp.db.pager"};

    U64 page_size(const Pager& pager) {
        return pager.storage.page_size;
    }

    // ========================================================================
    // handles
    // ========================================================================
    WriteHandle::operator ReadHandle() const {
        return ReadHandle{.pager = pager, .slot = WRITER_SLOT, .generation = generation};
    }

    static void check_writer(WriteHandle tx) {
        assert_true(tx.pager != nullptr, "write transaction handle is empty");
        assert_true(tx.pager->writer.lock.held, "no active write transaction");
        assert_true(tx.generation == tx.pager->writer.generation, "write transaction handle used after its transaction ended");
    }

    // ========================================================================
    // transactions
    // ========================================================================
    ReadTx::ReadTx(ReadHandle handle)
        : handle(handle) {
    }

    ReadTx::ReadTx(ReadTx&& other)
        : handle(other.handle) {
        other.handle = {};
    }

    ReadTx& ReadTx::operator=(ReadTx&& other) {
        if (this != &other) {
            end(*this);
            handle       = other.handle;
            other.handle = {};
        }
        return *this;
    }

    ReadTx::~ReadTx() {
        end(*this);
    }

    WriteTx::WriteTx(WriteHandle handle)
        : handle(handle) {
    }

    WriteTx::WriteTx(WriteTx&& other)
        : handle(other.handle) {
        other.handle = {};
    }

    WriteTx& WriteTx::operator=(WriteTx&& other) {
        if (this != &other) {
            rollback(*this);
            handle       = other.handle;
            other.handle = {};
        }
        return *this;
    }

    WriteTx::~WriteTx() {
        rollback(*this);
    }

    bool active(const ReadTx& tx) {
        return tx.handle.pager != nullptr;
    }

    bool active(const WriteTx& tx) {
        return tx.handle.pager != nullptr;
    }

    coroutine::Task<ReadTx> begin_read(Pager& pager) {
        U32 slot = open_reader(pager.readers, pager.marks.durable);
        co_return ReadTx{
            ReadHandle{.pager = &pager, .slot = slot, .generation = pager.readers.slots[slot]->generation}
        };
    }

    void end(ReadTx& tx) {
        if (!active(tx)) {
            return;
        }
        Pager& pager = *tx.handle.pager;
        reader_at(pager.readers, tx.handle.slot, tx.handle.generation);
        end_reader(pager.readers, tx.handle.slot);
        tx.handle = {};
        release_retired(pager.versions, pager.readers);
        evict_if_needed(pager.versions, pager.readers, pager.marks, pager.writer, pager.checkpoint);
    }

    coroutine::Task<WriteTx> begin_write(Pager& pager) {
        co_await lock_writer(pager.writer, pager.marks);
        co_return WriteTx{
            WriteHandle{.pager = &pager, .generation = pager.writer.generation}
        };
    }

    coroutine::Task<U64> commit(WriteTx&& tx) {
        assert_true(active(tx), "transaction committed after it ended");
        check_writer(tx.handle);
        Pager& pager = *tx.handle.pager;
        tx.handle    = {};
        co_await wait_for_room(pager.commits, pager.config, pager.storage.page_size);
        co_return co_await commit_transaction(pager);
    }

    void rollback(WriteTx& tx) {
        if (active(tx)) {
            Pager& pager = *tx.handle.pager;
            tx.handle    = {};
            rollback_transaction(pager);
        }
    }

    coroutine::Task<> abort(WriteTx&& tx) {
        assert_true(active(tx), "transaction aborted after it ended");
        // a writer may have read commits that are not yet durable
        Pager& pager    = *tx.handle.pager;
        U64    base_seq = pager.writer.base_seq;
        rollback(tx);
        co_await wait_durable(pager.commits, pager.marks, base_seq);
    }

    U64 read_snapshot(const ReadTx& tx) {
        return reader_at(tx.handle.pager->readers, tx.handle.slot, tx.handle.generation).snap;
    }

    U64 next_commit_seq(const WriteTx& tx) {
        check_writer(tx.handle);
        return tx.handle.pager->marks.visible + 1;
    }

    S64 next_timestamp(const WriteTx& tx) {
        return next_timestamp(tx, os::unix_us_now());
    }

    S64 next_timestamp(const WriteTx& tx, S64 wanted) {
        check_writer(tx.handle);
        WriteState& writer = tx.handle.pager->writer;
        writer.timestamp   = max(wanted, writer.timestamp + 1);
        return writer.timestamp;
    }

    U64 oldest_snapshot(const Pager& pager) {
        return horizon(pager.readers, pager.marks);
    }

    U64 durable_snapshot(const Pager& pager) {
        return pager.marks.durable;
    }

    // ========================================================================
    // page accesses
    // ========================================================================
    bool is_snapshot(ReadHandle tx) {
        return tx.slot != WRITER_SLOT;
    }

    bool is_snapshot(WriteHandle) {
        return false;
    }

    coroutine::Task<const U8*> rpage(WriteHandle tx, U64 idx) {
        check_writer(tx);
        Pager& pager = *tx.pager;
        assert_true(idx > 0 && idx < pager.writer.extent, "page out of range");
        return coroutine::map_result(writer_page(pager.writer, pager.versions, pager.storage, idx, false), [](const U8* data) { return data; });
    }

    // @note once per transaction, which often reads a page several times in a row
    static void count_use(CachedPage& page, U64 ticket) {
        bool again       = page.last_reader != 0 && page.last_reader != ticket;
        page.uses        = min(page.uses + U32(again), MAX_PAGE_USES);
        page.last_reader = ticket;
    }

    coroutine::Task<const U8*> rpage(ReadHandle tx, U64 idx) {
        if (tx.slot == WRITER_SLOT) {
            return rpage(WriteHandle{.pager = tx.pager, .generation = tx.generation}, idx);
        }
        Pager& pager = *tx.pager;
        assert_true(idx > 0, "page index must be > 0");
        const ReaderSlot& reader = reader_at(pager.readers, tx.slot, tx.generation);
        return coroutine::map_result(cached_page(pager.versions, pager.storage, idx), [snap = reader.snap, ticket = reader.ticket](CachedPage* page) -> const U8* {
            count_use(*page, ticket);
            VersionNode* v = version_at(*page, snap);
            assert_true(v != nullptr, "no page version visible to reader snapshot");
            return v->value.data;
        });
    }

    coroutine::Task<U8*> rwpage(WriteHandle tx, U64 idx) {
        check_writer(tx);
        Pager& pager = *tx.pager;
        assert_true(idx > 0 && idx < pager.writer.extent, "page out of range");
        return writer_page(pager.writer, pager.versions, pager.storage, idx, true);
    }

    coroutine::Task<U64> new_page(WriteHandle tx) {
        check_writer(tx);
        Pager& pager = *tx.pager;
        return allocate_page(pager.writer, pager.versions, pager.storage);
    }

    coroutine::Task<> delete_page(WriteHandle tx, U64 idx) {
        check_writer(tx);
        Pager& pager = *tx.pager;
        return free_page(pager.writer, pager.versions, pager.storage, idx);
    }

    // ========================================================================
    // validate
    // ========================================================================
    static U64 chain_length(const VersionChain& chain, U64 newest_seq) {
        U64 count = 0;
        U64 above = MAX_U64;
        for (const VersionNode* node = chain.top; node; node = node->next) {
            assert_true_always(node->value.seq < above && node->value.seq <= newest_seq, "page versions are not newest first, or newer than the newest commit");
            above = node->value.seq;
            count++;
        }
        return count;
    }

    void validate(const Pager& pager) {
        const Watermarks& marks = pager.marks;
        assert_true_always(marks.durable <= marks.visible, "a commit is durable before it is visible");
        assert_true_always(marks.checkpointed <= marks.durable, "a commit is checkpointed before it is durable");

        const Readers& readers = pager.readers;
        U64            active  = 0;
        U64            snap    = 0;
        U64            ticket  = 0;
        for (const Deque<ReaderSlot*>::Node* node = readers.active.head; node; node = node->next) {
            const ReaderSlot& state = *node->value;
            assert_true_always(state.active && readers.slots[state.slot] == &state, "an active reader is not in its slot");
            assert_true_always(state.snap >= snap && state.ticket > ticket, "readers are not oldest first");
            assert_true_always(state.snap <= marks.durable, "a reader sees a commit that is not durable");
            snap   = state.snap;
            ticket = state.ticket;
            active++;
        }
        assert_true_always(active + readers.free_slots.length == readers.slots.length, "a reader slot is neither active nor free");
        assert_true_always(!pager.checkpoint.in_progress || pager.checkpoint.snap <= marks.durable, "a checkpoint copies a state that is not durable");

        const PageVersions& versions = pager.versions;
        U64                 count    = 0;
        for (const auto& pair : versions.pages) {
            count += chain_length(pair.second.versions, marks.visible);
        }
        for (const RetiredVersions& retired : versions.retired) {
            count += chain_length(retired.versions, marks.visible);
        }
        assert_true_always(versions.eviction.probation.length + versions.eviction.kept.length == length(versions.pages), "a cached page is not in one eviction queue");
        count += length(versions.loads);
        for (const auto& pair : pager.writer.pages) {
            count += U64(pair.second.dirty);
        }
        assert_true_always(count == versions.count, "the cache's version count does not match its versions");

        assert_true_always(pager.writer.lock.held || length(pager.writer.pages) == 0, "private pages without a write transaction");
    }
}
