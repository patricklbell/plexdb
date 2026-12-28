module;
#include <coroutine>

export module cql.engine.storage.indexes;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.column_types;
import cql.engine.schema;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    // Replaces the index entries for a row's old values with entries for its new values, each one
    // per table slot. Empty old values mean the row did not exist, empty new ones that it was
    // deleted.
    // @note `pk_view` is the row's partition key, which is also the partition component of its
    // index keys
    coroutine::Task<void> update_indexes(
        pager::WriteHandle tx, schema::Table* tbl, TArrayView<const U8, U16> pk_view, TArrayView<const U8, U16> ck_bytes,
        const DynamicArray<ColumnValue>& old_values, const DynamicArray<ColumnValue>& new_values
    );

    // adds an entry for every stored row; fails, adding nothing it can keep, when an entry would be
    // longer than `max_key_bytes`
    coroutine::Task<Optional<AutoString8>> backfill_index(pager::WriteHandle tx, schema::Table* tbl, schema::Index& idx, U64 max_key_bytes);

    struct IndexKeyLength {
        U64                  length = 0;
        const schema::Index* index  = nullptr;
    };

    // the longest index key a row holding `values` (one per table slot, keys included) adds
    IndexKeyLength longest_index_key(const schema::Table* tbl, const DynamicArray<ColumnValue>& values, U64 pk_length, U64 ck_length);
}
