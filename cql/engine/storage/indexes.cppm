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
    // Replaces the index entries for a row's old values with entries for its new values.
    // Empty old_cv/old_present means the row did not exist; empty new_cv/new_present means it was
    // deleted. `entry_value` is the row's {static_page, row_page}, stored in every added entry.
    // @note `pk_view` is the row's partition key, which is also the partition component of its
    // index keys
    coroutine::Task<void> update_indexes(pager::WriteHandle tx, schema::Table* tbl, TArrayView<const U8, U16> pk_view, TArrayView<const U8, U16> ck_bytes, schema::IndexEntry entry_value, const DynamicArray<ColumnValue>& old_cv, const DynamicArray<bool>& old_present, const DynamicArray<ColumnValue>& new_cv, const DynamicArray<bool>& new_present);

    // Adds an entry for every stored row; fails, adding nothing it can keep, when an entry would be
    // longer than `max_key_bytes`.
    coroutine::Task<Optional<AutoString8>> backfill_index(pager::WriteHandle tx, schema::Table* tbl, schema::Index& idx, U64 max_key_bytes);

    struct IndexKeyLength {
        U64                  length = 0;
        const schema::Index* index  = nullptr;
    };

    // The longest index key a row holding `values` (one per table slot, keys included) adds.
    IndexKeyLength longest_index_key(const schema::Table* tbl, const DynamicArray<ColumnValue>& values, U64 pk_length, U64 ck_length);

    // Reads a row's current values when the table has indexes, so a mutation can replace or clear
    // its index entries. `ck_bytes` supplies the clustering column values, which live in the key
    // rather than the row blob.
    coroutine::Task<void> read_old_row_for_reindex(
        pager::ReadHandle tx, schema::Table* tbl, U64 row_page, U64 static_page, TArrayView<const U8, U16> ck_bytes, bool have_indexes,
        DynamicArray<ColumnValue>& old_cv, DynamicArray<bool>& old_present
    );

    coroutine::Task<void> clear_indexes_for_deleted_row(
        pager::WriteHandle tx, schema::Table* tbl, TArrayView<const U8, U16> pk_bytes, TArrayView<const U8, U16> ck_bytes, bool have_indexes,
        const DynamicArray<ColumnValue>& old_cv, const DynamicArray<bool>& old_present
    );
}
