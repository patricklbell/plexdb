module;
#include <coroutine>

module keyvalue.engine;

import plexdb.base;
import plexdb.blob;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

namespace keyvalue::engine {
    ExecutionResult create_not_found() {
        ExecutionResult r;
        r.status = ExecutionStatus::NotFound;
        return r;
    }
    ExecutionResult create_close() {
        ExecutionResult r;
        r.status = ExecutionStatus::Close;
        return r;
    }
    ExecutionResult create_error(AutoString8 msg) {
        ExecutionResult r;
        r.status        = ExecutionStatus::Error;
        r.error_message = move(msg);
        return r;
    }
    ExecutionResult create_simple(String8 s) {
        ExecutionResult r;
        r.kind = ResultKind::SimpleStr;
        r.str  = s;
        return r;
    }
    ExecutionResult create_bulk(AutoString8 s) {
        ExecutionResult r;
        r.kind = ResultKind::BulkStr;
        r.str  = move(s);
        return r;
    }
    ExecutionResult create_int(S64 n) {
        ExecutionResult r;
        r.kind    = ResultKind::Int;
        r.integer = n;
        return r;
    }
    ExecutionResult create_arr(DynamicArray<AutoString8> a) {
        ExecutionResult r;
        r.kind = ResultKind::Arr;
        r.arr  = move(a);
        return r;
    }
    ExecutionResult create_null_arr(DynamicArray<Optional<AutoString8>> a) {
        ExecutionResult r;
        r.kind     = ResultKind::NullArr;
        r.null_arr = move(a);
        return r;
    }
    ExecutionResult create_scan(AutoString8 cursor, DynamicArray<AutoString8> keys) {
        ExecutionResult r;
        r.kind   = ResultKind::Scan;
        r.cursor = move(cursor);
        r.arr    = move(keys);
        return r;
    }

    // ========================================================================
    // entries
    // ========================================================================
    coroutine::Task<AutoString8> read_key(InMemoryEngine& engine, U64 id) {
        return blob_read_key(*find(engine.blobs, id));
    }
    coroutine::Task<AutoString8> read_value(InMemoryEngine& engine, U64 id) {
        return blob_read_value(*find(engine.blobs, id));
    }
    coroutine::Task<void> write_entry(InMemoryEngine& engine, U64 id, String8 key, String8 value) {
        return write_blob(*find(engine.blobs, id), key, value);
    }
    coroutine::Task<U64> alloc_blob(InMemoryEngine& engine) {
        U64 id = engine.next_blob_id++;
        insert(engine.blobs, id, blob::BlobInMemory{});
        return coroutine::finished_task(id);
    }
    coroutine::Task<void> free_blob(InMemoryEngine& engine, U64 id) {
        remove(engine.blobs, id);
        return coroutine::finished_task();
    }

    coroutine::Task<AutoString8> read_key(PagedEngine& engine, U64 id) {
        blob::BlobDynamicPaged<pager::WriteHandle> b;
        co_await blob::load(b, engine.index.tx, id);
        co_return co_await blob_read_key(b);
    }
    coroutine::Task<AutoString8> read_value(PagedEngine& engine, U64 id) {
        blob::BlobDynamicPaged<pager::WriteHandle> b;
        co_await blob::load(b, engine.index.tx, id);
        co_return co_await blob_read_value(b);
    }
    coroutine::Task<void> write_entry(PagedEngine& engine, U64 id, String8 key, String8 value) {
        blob::BlobDynamicPaged<pager::WriteHandle> b;
        co_await blob::load(b, engine.index.tx, id);
        co_await write_blob(b, key, value);
    }
    coroutine::Task<U64> alloc_blob(PagedEngine& engine) {
        return blob::create_paged_dynamic(engine.index.tx);
    }
    coroutine::Task<void> free_blob(PagedEngine& engine, U64 id) {
        blob::BlobDynamicPaged<pager::WriteHandle> b;
        co_await blob::load(b, engine.index.tx, id);
        co_await blob::remove(b);
    }
}
