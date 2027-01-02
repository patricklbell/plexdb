module;
#include <coroutine>

export module cql.engine.storage.records;

import plexdb.base;
import plexdb.btree.types;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.schema;

using namespace plexdb;

// The records a table's trees map keys to. A record is stored beside its key in the tree's leaf, or
// in a blob when it is too long for one.
export namespace cql::engine {
    using KeyView = TArrayView<const U8, U16>;
    // what a tree holds of a record: a tag, then its bytes or its blob's page; empty for no record
    using StoredRecord = TArrayView<const U8, U16>;

    constexpr U16 BLOB_RECORD_BYTES = sizeof(U8) + sizeof(U64);

    // the page of the blob that holds the record, 0 when it is stored in the leaf
    U64 blob_page(StoredRecord stored);

    // the record's bytes: in place when one page holds them all, otherwise copied to `buffer`
    coroutine::Task<TArrayView<const U8>> load_record(pager::ReadHandle tx, StoredRecord stored, DynamicArray<U8>& buffer);
    // the record's first bytes, as many as one page holds
    coroutine::Task<TArrayView<const U8>> load_record_head(pager::ReadHandle tx, StoredRecord stored);

    // Returns what the tree has to hold for `record`, at most `room` bytes unless it is in a blob.
    // `replaced` is what it holds now, whose blob is reused or freed.
    coroutine::Task<DynamicArray<U8>> store_record(pager::WriteHandle tx, StoredRecord replaced, const DynamicArray<U8>& record, U64 room);
    coroutine::Task<void>             free_record(pager::WriteHandle tx, StoredRecord stored);

    // ========================================================================
    // trees of rows and of index entries
    // ========================================================================
    // @note valid until the tree is next written or the transaction ends
    template<pager::Handle H>
    coroutine::Task<StoredRecord> find_record(schema::RecordBTree<H>& tree, KeyView key);

    // the same, and where it is or would be added
    coroutine::Task<StoredRecord> find_record(schema::RecordBTree<pager::WriteHandle>& tree, KeyView key, btree::Place& place);
    // adds the record or replaces it, at the place find_record() gave for `key`
    coroutine::Task<void> put_record(schema::RecordBTree<pager::WriteHandle>& tree, btree::Place& place, KeyView key, const DynamicArray<U8>& record);

    // adds the record or replaces it
    coroutine::Task<void> put_record(schema::RecordBTree<pager::WriteHandle>& tree, KeyView key, const DynamicArray<U8>& record);
    // false when there is none
    coroutine::Task<bool> remove_record(schema::RecordBTree<pager::WriteHandle>& tree, KeyView key);
}
