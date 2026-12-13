module;
#include <coroutine>

export module cql.engine.storage.row_store;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.column_types;
import cql.engine.schema;

using namespace plexdb;
using namespace cql::column_types;

// Whole-row access to a table without secondary indexes, for rows the engine writes itself.
export namespace cql::engine::row_store {
    // One value per column slot; Null where the row has no cell.
    using Row = DynamicArray<ColumnValue>;

    Row empty_row(const schema::Table& tbl);

    // Writes the row, replacing any row with the same primary key. Static cells are not written.
    coroutine::Task<void> put_row(pager::WriteHandle tx, const schema::Table& tbl, const Row& row);

    // Deletes the rows whose partition key, and first `clustering_prefix` clustering columns, are
    // those of `key`.
    coroutine::Task<void> delete_rows(pager::WriteHandle tx, const schema::Table& tbl, const Row& key, U16 clustering_prefix = 0);

    // The rows whose partition key, and first `clustering_prefix` clustering columns, are those
    // of `key`, in clustering order.
    coroutine::Task<DynamicArray<Row>> read_rows(pager::ReadHandle tx, const schema::Table& tbl, const Row& key, U16 clustering_prefix = 0);

    // Every row, partitions in token order.
    coroutine::Task<DynamicArray<Row>> read_all(pager::ReadHandle tx, const schema::Table& tbl);
}
