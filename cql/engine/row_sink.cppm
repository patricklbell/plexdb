module;

export module cql.engine.row_sink;

import plexdb.base;

import cql.column_types;
import cql.engine.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    struct ResultColumn {
        AutoString8 name;
        type::Type  type;
    };

    struct ResultSpec {
        String8                        keyspace;
        String8                        table;
        TArrayView<const ResultColumn> columns;
    };

    // `begin` once, then `row` once per row with one value per column.
    // @note what the sink is given is valid only until `execute` returns
    struct RowSink {
        void* context                                                    = nullptr;
        void (*begin)(void* context, const ResultSpec& spec)             = nullptr;
        void (*row)(void* context, TArrayView<const ColumnValue> values) = nullptr;
    };
}
