module;

export module cql.engine.row_sink;

import plexdb.base;

import cql.column_types;
import cql.engine.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    // ========================================================================
    // row sink
    //   A SELECT delivers its result while the statement executes: `begin` once with the result's
    //   columns, then `row` once per row with one value per column. Everything passed to the sink
    //   is valid until `execute` returns.
    // ========================================================================
    struct ResultColumn {
        AutoString8 name;
        type::Type  type;
    };

    struct ResultSpec {
        String8                        keyspace;
        String8                        table;
        TArrayView<const ResultColumn> columns;
    };

    struct RowSink {
        void* context                                                    = nullptr;
        void (*begin)(void* context, const ResultSpec& spec)             = nullptr;
        void (*row)(void* context, TArrayView<const ColumnValue> values) = nullptr;
    };
}
