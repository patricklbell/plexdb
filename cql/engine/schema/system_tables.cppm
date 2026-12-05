export module cql.engine.schema.system_tables;

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;

import cql.engine.language.column_value;
import cql.engine.database;
import cql.engine.schema;
import cql.engine.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    struct SystemColumn {
        String8    name;
        type::Type type;
    };

    struct SystemRow {
        DynamicArray<ColumnValue> values;
    };

    struct SystemRows {
        AutoString8                keyspace;
        AutoString8                table;
        DynamicArray<SystemColumn> columns;
        DynamicArray<SystemRow>    rows;
        // Owns the bytes of column names that are not static literals or schema-owned.
        // @note reserve to `columns.length` before pushing: SystemColumn::name views into it.
        DynamicArray<AutoString8> column_name_storage;
    };

    // The keyspaces drivers read cluster and schema metadata from. Their tables are built from the
    // schema on each read; none is stored.
    bool is_system_keyspace(String8 keyspace);

    // The rows of a system table, or empty when `keyspace`.`table` is not one.
    Optional<SystemRows> read_system_table(const LocalNode& node, schema::Schema& schema, String8 keyspace, String8 table);
}
