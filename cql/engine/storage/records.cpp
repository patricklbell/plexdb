module;
#include <coroutine>

module cql.engine.storage.records;

import plexdb.blob;
import plexdb.btree;
import plexdb.os;

namespace cql::engine {
    enum class RecordTag : U8 {
        Inline,
        Blob, // a U64 page follows
    };

    static bool is_blob(StoredRecord stored) {
        return stored.length > 0 && RecordTag(stored.ptr[0]) == RecordTag::Blob;
    }

    U64 blob_page(StoredRecord stored) {
        return is_blob(stored) ? os::memory_cast<U64>(stored.ptr + sizeof(RecordTag)) : 0;
    }

    static TArrayView<const U8> inline_bytes(StoredRecord stored) {
        return {stored.ptr + sizeof(RecordTag), stored.length - sizeof(RecordTag)};
    }

    static DynamicArray<U8> tagged(RecordTag tag, const void* data, U64 length) {
        DynamicArray<U8> out;
        resize(out, sizeof(tag) + length);
        out.ptr[0] = U8(tag);
        os::memory_copy(out.ptr + sizeof(tag), data, length);
        return out;
    }

    coroutine::Task<TArrayView<const U8>> load_record(pager::ReadHandle tx, StoredRecord stored, DynamicArray<U8>& buffer) {
        return is_blob(stored) ? blob::read_all(tx, blob_page(stored), buffer) : coroutine::finished_task(inline_bytes(stored));
    }

    static coroutine::Task<TArrayView<const U8>> load_blob_head(pager::ReadHandle tx, U64 page) {
        co_return (co_await blob::head(tx, page)).bytes;
    }

    coroutine::Task<TArrayView<const U8>> load_record_head(pager::ReadHandle tx, StoredRecord stored) {
        return is_blob(stored) ? load_blob_head(tx, blob_page(stored)) : coroutine::finished_task(inline_bytes(stored));
    }

    static coroutine::Task<void> write_blob(pager::WriteHandle tx, U64 page, const DynamicArray<U8>& record) {
        blob::BlobDynamicPaged<pager::WriteHandle> b;
        co_await blob::load(b, tx, page);
        co_await blob::resize(b, record.length);
        co_await blob::update(b, record.ptr, record.length);
    }

    static coroutine::Task<void> remove_blob(pager::WriteHandle tx, U64 page) {
        blob::BlobDynamicPaged<pager::WriteHandle> b;
        co_await blob::load(b, tx, page);
        co_await blob::remove(b);
    }

    coroutine::Task<DynamicArray<U8>> store_record(pager::WriteHandle tx, StoredRecord replaced, const DynamicArray<U8>& record, U64 room) {
        U64 page = blob_page(replaced);
        if (sizeof(RecordTag) + record.length <= room) {
            if (page != 0) {
                co_await remove_blob(tx, page);
            }
            co_return tagged(RecordTag::Inline, record.ptr, record.length);
        }
        if (page == 0) {
            page = co_await blob::create_paged_dynamic(tx);
        }
        co_await write_blob(tx, page, record);
        co_return tagged(RecordTag::Blob, &page, sizeof(page));
    }

    coroutine::Task<void> free_record(pager::WriteHandle tx, StoredRecord stored) {
        return is_blob(stored) ? remove_blob(tx, blob_page(stored)) : coroutine::finished_task();
    }

    template<pager::Handle H>
    coroutine::Task<StoredRecord> find_record(schema::RecordBTree<H>& tree, KeyView key) {
        UniquePtr<U8>          overflow;
        Optional<StoredRecord> stored = co_await btree::find_view(tree, key, overflow);
        assert_true_always(overflow.ptr == nullptr, "a record is longer than its leaf holds");
        co_return stored ? *stored : StoredRecord(nullptr, 0);
    }

    static coroutine::Task<StoredRecord> record_at(schema::RecordBTree<pager::WriteHandle>& tree, const btree::Place& place) {
        UniquePtr<U8>          overflow;
        Optional<StoredRecord> stored = co_await btree::view_at(tree, place, overflow);
        assert_true_always(overflow.ptr == nullptr, "a record is longer than its leaf holds");
        co_return stored ? *stored : StoredRecord(nullptr, 0);
    }

    coroutine::Task<StoredRecord> find_record(schema::RecordBTree<pager::WriteHandle>& tree, KeyView key, btree::Place& place) {
        co_await btree::locate(tree, key, place);
        co_return co_await record_at(tree, place);
    }

    template coroutine::Task<StoredRecord> find_record(schema::RecordBTree<pager::ReadHandle>&, KeyView);
    template coroutine::Task<StoredRecord> find_record(schema::RecordBTree<pager::WriteHandle>&, KeyView);

    coroutine::Task<void> put_record(schema::RecordBTree<pager::WriteHandle>& tree, btree::Place& place, KeyView key, const DynamicArray<U8>& record) {
        StoredRecord     replaced = co_await record_at(tree, place);
        DynamicArray<U8> stored   = co_await store_record(tree.tx, replaced, record, btree::max_leaf_value_bytes(tree));
        co_await btree::insert_at(tree, place, key, {stored.ptr, U16(stored.length)});
    }

    coroutine::Task<void> put_record(schema::RecordBTree<pager::WriteHandle>& tree, KeyView key, const DynamicArray<U8>& record) {
        btree::Place place;
        co_await btree::locate(tree, key, place);
        co_await put_record(tree, place, key, record);
    }

    coroutine::Task<bool> remove_record(schema::RecordBTree<pager::WriteHandle>& tree, KeyView key) {
        StoredRecord stored = co_await find_record(tree, key);
        if (stored.length == 0) {
            co_return false;
        }
        co_await free_record(tree.tx, stored);
        co_return co_await btree::remove(tree, key);
    }
}
