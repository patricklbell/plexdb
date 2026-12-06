module;
#include <coroutine>

export module cql.engine.schema.store;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.dynamic.shared;
import plexdb.pager;

import cql.column_types;
import cql.language.statements;
import cql.language.types;
import cql.engine.schema;
import cql.engine.storage.row_store;

using namespace plexdb;
using namespace cql::column_types;

// The schema is stored as rows of the system_schema tables, which are B-trees like any other.
// system_schema.plexdb_storage holds what Cassandra does not: each table's B-tree pages and each
// column's storage slot. The root directory names the plexdb_storage B-tree.
export namespace cql::schema::store {
    using engine::row_store::Row;

    // The parts of a schema a change wrote; the rest of the next version is shared with the last.
    struct Changes {
        DynamicArray<AutoString8>                    keyspaces; // reloaded whole
        DynamicArray<Pair<AutoString8, AutoString8>> tables;    // keyspace, table
    };
    void mark_keyspace(Changes& changes, String8 keyspace);
    void mark_table(Changes& changes, String8 keyspace, String8 table);
    bool any(const Changes& changes);

    // Creates the built-in tables in a new database, or brings an existing database's built-in
    // tables up to date with this build's.
    coroutine::Task<void>   open(pager::WriteHandle tx);
    coroutine::Task<Schema> load(pager::ReadHandle tx);
    // `base` with the changed parts read again.
    coroutine::Task<Schema> refresh(pager::ReadHandle tx, const Schema& base, const Changes& changes);
    // The table as stored, or null when there is none.
    coroutine::Task<Shared<Table>> load_table(pager::ReadHandle tx, const Schema& schema, String8 keyspace, String8 table);

    // The built-in table defined at `index` of builtin::TABLES.
    const Table& builtin_table(const Schema& schema, U16 index);
    // A random (version 4) id for a new table.
    UUID new_table_id();
    // The row describing `col` in `columns`, system_schema.columns or a table of its layout.
    Row describe_column(const Table& columns, String8 keyspace, String8 table, const Column& col);

    // ========================================================================
    // writers: each writes the rows of one schema change
    // ========================================================================
    coroutine::Task<void> put_keyspace(pager::WriteHandle tx, const Schema& schema, String8 name, const KeyspaceOptionsParsed& options);
    // Removes the keyspace's rows from every schema table.
    coroutine::Task<void> drop_keyspace(pager::WriteHandle tx, const Schema& schema, String8 name);

    struct NewColumn {
        String8           name;
        const type::Type* type;
        KeyKind           key_kind     = KeyKind::None;
        U16               key_position = 0;
        Sort              order        = Sort::ASC;
        bool              is_static    = false;
    };
    // A system_schema.tables row for a new table: its key and id are set, and every option holds
    // its default.
    Row new_table_row(const Schema& schema, String8 keyspace, String8 name, const UUID& id);
    // Creates the table's B-tree and writes its rows; `columns` are given in slot order.
    coroutine::Task<void> create_table(pager::WriteHandle tx, const Schema& schema, const Row& table_row, const DynamicArray<NewColumn>& columns);
    coroutine::Task<Row>  read_table_row(pager::ReadHandle tx, const Schema& schema, String8 keyspace, String8 table);
    coroutine::Task<void> put_table_row(pager::WriteHandle tx, const Schema& schema, const Row& table_row);
    coroutine::Task<void> drop_table(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 table);

    coroutine::Task<void> add_column(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 table, const NewColumn& column, U64 slot);
    coroutine::Task<void> drop_column(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 table, const Column& column, S64 dropped_time_us);
    // The previously dropped column of that name, as its system_schema.dropped_columns row.
    coroutine::Task<Optional<Row>> find_dropped_column(pager::ReadHandle tx, const Schema& schema, String8 keyspace, String8 table, String8 column);
    coroutine::Task<void>          rename_column(pager::WriteHandle tx, const Schema& schema, String8 keyspace, const Table& table, U64 slot, String8 new_name);

    // Creates the index's B-tree and writes its rows.
    coroutine::Task<void> create_index(pager::WriteHandle tx, const Schema& schema, String8 keyspace, const Table& table, String8 name, U64 col_idx, IndexKind kind);
    coroutine::Task<void> drop_index(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 table, String8 name);

    coroutine::Task<void> put_type(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 name, const DynamicArray<AutoString8>& field_names, const DynamicArray<type::Type>& field_types);
    coroutine::Task<void> drop_type(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 name);
}
