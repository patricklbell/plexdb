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

    // identifies the metadata of a ROWS result: equal for results with the same table and columns
    U64 result_metadata_id(const ResultSpec& spec);

    // one value of a result row: decoded, or its native protocol body where that is what is stored
    struct ResultValue {
        const ColumnValue*   value = nullptr; // null when `body` holds the value
        TArrayView<const U8> body{nullptr, 0};
    };

    ColumnValue value_of(const ResultValue& result, const type::Type& type);

    // what a request outputs besides its result: `begin` once, then `row` once per row with one
    // value per column, and `warn` for each warning for the client
    // @note what the sink is given is valid only until `execute` returns
    struct RowSink {
        void* context;
        void (*begin)(void* context, const ResultSpec& spec);
        void (*row)(void* context, TArrayView<const ResultValue> values);
        void (*warn)(void* context, String8 message);
    };

    void send_row(const RowSink& sink, TArrayView<const ColumnValue> values);
}
