module;

export module cql.engine.row_sink;

import plexdb.base;

import cql.column_types;
import cql.language.types;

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

    // Identifies the metadata of a ROWS result: equal for results with the same table and columns.
    U64 result_metadata_id(const ResultSpec& spec);

    // What a request outputs besides its result: `begin` once, then `row` once per row with one
    // value per column, and `warn` for each warning for the client.
    // @note what the sink is given is valid only until `execute` returns
    struct RowSink {
        void* context                                                    = nullptr;
        void (*begin)(void* context, const ResultSpec& spec)             = nullptr;
        void (*row)(void* context, TArrayView<const ColumnValue> values) = nullptr;
        void (*warn)(void* context, String8 message)                     = nullptr;
    };

    // Gives the client a warning, when the sink takes warnings.
    void warn(RowSink sink, String8 message);
}
