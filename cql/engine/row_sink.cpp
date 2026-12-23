module cql.engine.row_sink;

import xxhash;

namespace cql::engine {
    void warn(RowSink sink, String8 message) {
        if (sink.warn != nullptr) {
            sink.warn(sink.context, message);
        }
    }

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
}
