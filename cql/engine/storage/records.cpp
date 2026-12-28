module;
#include <coroutine>

module cql.engine.storage.records;

import plexdb.blob;
import plexdb.os;

namespace cql::engine {
    enum class RecordTag : U8 {
        Inline,
        Blob, // a U64 page follows
    };

    constexpr U16 BLOB_VALUE_BYTES = sizeof(RecordTag) + sizeof(U64);

    static bool is_blob(StoredRecord stored) {
        return stored.length > 0 && RecordTag(stored.ptr[0]) == RecordTag::Blob;
    }

    static U64 blob_page(StoredRecord stored) {
        return os::memory_cast<U64>(stored.ptr + sizeof(RecordTag));
    }

    static DynamicArray<U8> make_value(RecordTag tag, const void* data, U64 length) {
        DynamicArray<U8> value;
        resize(value, sizeof(tag) + length);
        value.ptr[0] = U8(tag);
        os::memory_copy(value.ptr + sizeof(tag), data, length);
        return value;
    }

    static bool fits_inline(U32 page_size, U64 key_length, U64 record_length) {
        U64 value_length = sizeof(RecordTag) + record_length;
        return value_length < page_size && key_length <= btree::max_varlen_key_bytes(page_size, U16(value_length));
    }

    template<pager::Handle H>
    coroutine::Task<StoredRecord> find_record(schema::RecordBTree<H>& tree, KeyView key) {
        auto entry = co_await btree::find_entry(tree, key);
        co_return entry ? entry->value : StoredRecord(nullptr, 0);
    }

    template coroutine::Task<StoredRecord> find_record(schema::RecordBTree<pager::ReadHandle>&, KeyView);
    template coroutine::Task<StoredRecord> find_record(schema::RecordBTree<pager::WriteHandle>&, KeyView);

    coroutine::Task<TArrayView<const U8>> load_record(pager::ReadHandle tx, StoredRecord stored, DynamicArray<U8>& buffer) {
        if (is_blob(stored)) {
            co_return co_await blob::read_all(tx, blob_page(stored), buffer);
        }
        co_return TArrayView<const U8>(stored.ptr + sizeof(RecordTag), stored.length - sizeof(RecordTag));
    }

    coroutine::Task<TArrayView<const U8>> load_record_head(pager::ReadHandle tx, StoredRecord stored) {
        if (is_blob(stored)) {
            co_return (co_await blob::head(tx, blob_page(stored))).bytes;
        }
        co_return TArrayView<const U8>(stored.ptr + sizeof(RecordTag), stored.length - sizeof(RecordTag));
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

    coroutine::Task<void> put_record(schema::RecordBTree<pager::WriteHandle>& tree, KeyView key, const DynamicArray<U8>& record) {
        auto             existing = co_await btree::find_entry(tree, key);
        StoredRecord     stored   = existing ? existing->value : StoredRecord(nullptr, 0);
        U16              length   = stored.length;
        U64              old_blob = is_blob(stored) ? blob_page(stored) : 0;
        DynamicArray<U8> stored_key;
        if (existing) {
            // @note keys of different lengths can compare equal, and the stored one decides what fits
            resize(stored_key, U64(existing->key.length));
            os::memory_copy(stored_key.ptr, existing->key.ptr, existing->key.length);
            key = {stored_key.ptr, existing->key.length};
        }

        bool inlined = fits_inline(U32(pager::page_size(*tree.tx.pager)), key.length, record.length);
        if (!inlined && old_blob != 0) {
            co_await write_blob(tree.tx, old_blob, record);
            co_return;
        }
        DynamicArray<U8> value;
        if (inlined) {
            value = make_value(RecordTag::Inline, record.ptr, record.length);
        } else {
            U64 page = co_await blob::create_paged_dynamic(tree.tx);
            co_await write_blob(tree.tx, page, record);
            value = make_value(RecordTag::Blob, &page, sizeof(page));
        }
        if (old_blob != 0) {
            co_await remove_blob(tree.tx, old_blob);
        }
        KeyView view{value.ptr, U16(value.length)};
        if (existing && view.length == length) {
            co_await btree::update(tree, key, view);
        } else {
            co_await btree::insert(tree, key, view);
        }
    }

    coroutine::Task<bool> remove_record(schema::RecordBTree<pager::WriteHandle>& tree, KeyView key) {
        StoredRecord stored = co_await find_record(tree, key);
        if (is_blob(stored)) {
            co_await remove_blob(tree.tx, blob_page(stored));
        }
        co_return stored.length > 0 && co_await btree::remove(tree, key);
    }

    U64 max_record_key_bytes(pager::ReadHandle tx) {
        return btree::max_varlen_key_bytes(U32(pager::page_size(*tx.pager)), BLOB_VALUE_BYTES);
    }
}
