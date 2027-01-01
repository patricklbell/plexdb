module cql.engine.storage.key;

import plexdb.base;
import plexdb.bytes;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.dynamic.containers;

import cql.language.column_value;
import cql.engine.execute.evaluator;
import cql.engine.storage.io.codec;
import cql.engine.storage.io.evaluator;
import cql.engine.schema;
import cql.engine.storage.token;
import cql.language.codec;
import cql.language.types;
import cql.language.statements;

using namespace plexdb;
using namespace cql::column_types;

namespace cql::key {
    static void append_component(DynamicArray<U8>& out, const ColumnValue& cv, const type::Type& type) {
        assert_true(!(type == type::Type{type::Basic::duration}), "duration cannot be used as a clustering/index key component");
        io::write_column_value(out, cv, type);
    }

    template<typename ComponentFn>
    static S64 hash_partition_components(ComponentFn&& emit_components) {
        token::Murmur3State state{};
        auto                sink = [&state](const U8* p, U64 n) {
            state.update(p, n);
        };
        io::Writer w = io::to_writer(sink);
        emit_components(w);
        return state.finalize();
    }

    Ordering compare_clustering(const schema::Table& tbl, TArrayView<const U8, U16> a, TArrayView<const U8, U16> b) {
        return schema::make_clustering_key_policy(tbl).comparator(a, b);
    }

    DynamicArray<U8> encode_clustering_prefix(const schema::Table& tbl, TArrayView<const ColumnValue, U64> values) {
        assert_true(values.length <= tbl.clustering_key_col_indices.length, "prefix length exceeds clustering key column count");
        DynamicArray<U8> out;
        for (U64 i = 0; i < values.length; i++) {
            append_component(out, values[i], tbl.cols[tbl.clustering_key_col_indices[i]].type);
        }
        return out;
    }

    DynamicArray<U8> encode_clustering(const schema::Table& tbl, TArrayView<const ColumnValue, U64> values) {
        assert_true(values.length == tbl.clustering_key_col_indices.length, "clustering value count must match clustering key column count");
        return encode_clustering_prefix(tbl, values);
    }

    DynamicArray<U8> encode_index_prefix(const ColumnValue& value, const type::Type& type) {
        DynamicArray<U8> out;
        append_component(out, value, type);
        return out;
    }

    DynamicArray<U8> encode_index_prefix_entries(const ColumnValue& key, const type::Type& key_type, const ColumnValue& value, const type::Type& value_type) {
        DynamicArray<U8> out = encode_index_prefix(key, key_type);
        append_component(out, value, value_type);
        return out;
    }

    // `value_at`: value by position in the key
    static S64 partition_token(const schema::Table& tbl, auto&& value_at) {
        bool composite = tbl.partition_key_col_indices.length > 1;
        return hash_partition_components([&](io::Writer w) {
            for (U64 i = 0; i < tbl.partition_key_col_indices.length; i++) {
                token::write_component(w, value_at(i), tbl.cols[tbl.partition_key_col_indices[i]].type, composite);
            }
        });
    }

    static DynamicArray<U8> encode_partition_key_with(const schema::Table& tbl, auto&& value_at) {
        DynamicArray<U8> out = encode_token_prefix(partition_token(tbl, value_at));
        for (U64 i = 0; i < tbl.partition_key_col_indices.length; i++) {
            append_component(out, value_at(i), tbl.cols[tbl.partition_key_col_indices[i]].type);
        }
        return out;
    }

    S64 compute_partition_token(const schema::Table& tbl, TArrayView<const ColumnValue, U64> row_values) {
        return partition_token(tbl, [&](U64 i) -> const ColumnValue& { return row_values[tbl.partition_key_col_indices[i]]; });
    }

    DynamicArray<U8> encode_partition_key(const schema::Table& tbl, TArrayView<const ColumnValue, U64> row_values) {
        return encode_partition_key_with(tbl, [&](U64 i) -> const ColumnValue& { return row_values[tbl.partition_key_col_indices[i]]; });
    }

    DynamicArray<U8> encode_partition_key_columns(const schema::Table& tbl, TArrayView<const ColumnValue, U64> key_values) {
        assert_true(key_values.length == tbl.partition_key_col_indices.length, "a partition key has a value for each of its columns");
        return encode_partition_key_with(tbl, [&](U64 i) -> const ColumnValue& { return key_values[i]; });
    }

    DynamicArray<U8> encode_token_prefix(S64 token) {
        DynamicArray<U8> out;
        append_component(out, ColumnValue{token}, type::create_basic(type::Basic::bigint));
        return out;
    }

    DynamicArray<U8> make_full_index_key(const DynamicArray<U8>& prefix, TArrayView<const U8, U16> pk_bytes, TArrayView<const U8, U16> ck_bytes) {
        DynamicArray<U8> out;
        put_bytes(out, prefix.ptr, prefix.length);
        put_bytes(out, pk_bytes.ptr, pk_bytes.length);
        put_bytes(out, ck_bytes.ptr, ck_bytes.length);
        return out;
    }

    U16 index_key_ck_start(const schema::Table& tbl, const schema::Index& idx, TArrayView<const U8, U16> key_view) {
        U64        ck_count   = tbl.clustering_key_col_indices.length;
        U64        skip_count = idx.key_specs.length - ck_count;
        ByteReader key        = reader_of({key_view.ptr, key_view.length});
        for (U64 i = 0; i < skip_count; i++) {
            codec::take_stored(key, idx.key_specs[i].type);
        }
        return U16(key_view.length - remaining(key));
    }

    static DynamicArray<ColumnValue> decode_components(const schema::Table& tbl, const DynamicArray<U64>& col_indices, ByteReader key) {
        DynamicArray<ColumnValue> out;
        for (U64 i = 0; i < col_indices.length && remaining(key) > 0; i++) {
            const type::Type&    type  = tbl.cols[col_indices[i]].type;
            TArrayView<const U8> value = codec::take_stored(key, type);
            push_back(out, codec::decode_stored(value.ptr, value.length, type));
        }
        return out;
    }

    DynamicArray<ColumnValue> decode_clustering(const schema::Table& tbl, TArrayView<const U8, U16> key_bytes) {
        return decode_components(tbl, tbl.clustering_key_col_indices, reader_of({key_bytes.ptr, key_bytes.length}));
    }

    DynamicArray<ColumnValue> decode_partition_key(const schema::Table& tbl, TArrayView<const U8, U16> key_bytes) {
        ByteReader key = reader_of({key_bytes.ptr, key_bytes.length});
        take_bytes(key, sizeof(S64)); // the token
        return decode_components(tbl, tbl.partition_key_col_indices, key);
    }

    static void fill_slots(DynamicArray<ColumnValue>& values, const DynamicArray<U64>& slots, DynamicArray<ColumnValue> decoded) {
        for (U64 i = 0; i < decoded.length; i++) {
            values[slots[i]] = move(decoded[i]);
        }
    }

    void fill_key_slots(const schema::Table& tbl, TArrayView<const U8, U16> pk_bytes, TArrayView<const U8, U16> ck_bytes, DynamicArray<ColumnValue>& values) {
        if (pk_bytes.length > 0) {
            fill_slots(values, tbl.partition_key_col_indices, decode_partition_key(tbl, pk_bytes));
        }
        fill_slots(values, tbl.clustering_key_col_indices, decode_clustering(tbl, ck_bytes));
    }
}
