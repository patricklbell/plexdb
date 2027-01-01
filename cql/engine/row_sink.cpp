module cql.engine.row_sink;

import plexdb.dynamic.containers;
import xxhash;

import cql.language.codec;

namespace cql::engine {
    U64 result_metadata_id(const ResultSpec& spec) {
        XXHash64 h(0xCA550DA7_u64);
        U8       sep = 0;
        h.add(spec.keyspace.data, spec.keyspace.length);
        h.add(&sep, 1);
        h.add(spec.table.data, spec.table.length);
        for (const ResultColumn& column : spec.columns) {
            AutoString8 type = plexdb::to_str(column.type);
            h.add(&sep, 1);
            h.add(column.name.c_str, column.name.length);
            h.add(&sep, 1);
            h.add(type.c_str, type.length);
        }
        return h.hash();
    }

    ColumnValue value_of(const ResultValue& result, const type::Type& type) {
        return result.value != nullptr ? *result.value : codec::decode_body(result.body.ptr, result.body.length, type);
    }

    void send_row(const RowSink& sink, TArrayView<const ColumnValue> values) {
        DynamicArray<ResultValue> results;
        reserve(results, values.length);
        for (const ColumnValue& value : values) {
            push_back(results, ResultValue{.value = &value});
        }
        sink.row(sink.context, {results.ptr, results.length});
    }
}
