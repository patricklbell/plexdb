module;
#include <coroutine>

export module cql.engine.storage.records;

import plexdb.base;
import plexdb.btree;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.schema;

using namespace plexdb;

// The records a table's trees map keys to. A tree's value is a tag, then the record itself or, when
// that would take more than a quarter of a page together with its key, the page of a blob that
// holds the record.
export namespace cql::engine {
    using KeyView = TArrayView<const U8, U16>;
    // a tree's value, empty when there is no record
    using StoredRecord = TArrayView<const U8, U16>;

    // @note valid until the tree is next written or the transaction ends, like an iterator's value
    template<pager::Handle H>
    coroutine::Task<StoredRecord> find_record(schema::RecordBTree<H>& tree, KeyView key);

    // the record's bytes: in place when one page holds them all, otherwise copied to `buffer`
    coroutine::Task<TArrayView<const U8>> load_record(pager::ReadHandle tx, StoredRecord stored, DynamicArray<U8>& buffer);
    // the record's first bytes, as many as one page holds
    coroutine::Task<TArrayView<const U8>> load_record_head(pager::ReadHandle tx, StoredRecord stored);

    // Adds the record or replaces it. A key that compares equal to `key` is kept as it was stored.
    coroutine::Task<void> put_record(schema::RecordBTree<pager::WriteHandle>& tree, KeyView key, const DynamicArray<U8>& record);
    // false when there is none
    coroutine::Task<bool> remove_record(schema::RecordBTree<pager::WriteHandle>& tree, KeyView key);

    // the longest key a tree holds, whatever its record
    U64 max_record_key_bytes(pager::ReadHandle tx);
}
