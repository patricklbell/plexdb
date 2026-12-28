module cql.engine.storage.key;

import plexdb.base;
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

    static void append_component(DynamicArray<U8>& out, const ColumnValue& cv, type::Basic dtype) {
        append_component(out, cv, type::Type{dtype});
    }

    // @note bind markers are substituted before execution, so a literal needs no bindings to resolve
    static ColumnValue eval_to_cv(const Evaluated& eval, const type::Type& type) {
        Optional<ColumnValue> resolved = io::resolve_evaluated(eval, type, EvalContext{});
        assert_true(resolved.has_value(), "key value does not resolve to its column type");
        return move(*resolved);
    }

    static ColumnValue eval_to_cv(const Evaluated& eval, type::Basic dtype) {
        return eval_to_cv(eval, type::Type{dtype});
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

    DynamicArray<U8> encode_clustering_prefix(const schema::Table& tbl, TArrayView<const Evaluated, U64> vals) {
        assert_true(vals.length <= tbl.clustering_key_col_indices.length, "prefix length exceeds clustering key column count");
        DynamicArray<U8> out;
        for (U64 i = 0; i < vals.length; i++) {
            U64                   col_idx = tbl.clustering_key_col_indices[i];
            const schema::Column& col     = tbl.cols[col_idx];
            append_component(out, eval_to_cv(vals[i], col.type), col.type);
        }
        return out;
    }

    DynamicArray<U8> encode_clustering(const schema::Table& tbl, TArrayView<const Evaluated, U64> clustering_vals) {
        assert_true(clustering_vals.length == tbl.clustering_key_col_indices.length, "clustering val count must match clustering key column count");
        return encode_clustering_prefix(tbl, clustering_vals);
    }

    DynamicArray<U8> encode_index_prefix_from_cv(const ColumnValue& cv, type::Basic dtype) {
        DynamicArray<U8> out;
        append_component(out, cv, dtype);
        return out;
    }

    DynamicArray<U8> encode_index_prefix(const Evaluated& val, type::Basic dtype) {
        return encode_index_prefix_from_cv(eval_to_cv(val, dtype), dtype);
    }

    DynamicArray<U8> encode_index_prefix_from_cv(const ColumnValue& cv, const type::Type& type) {
        DynamicArray<U8> out;
        append_component(out, cv, type);
        return out;
    }

    DynamicArray<U8> encode_index_prefix(const Evaluated& val, const type::Type& type) {
        return encode_index_prefix_from_cv(eval_to_cv(val, type), type);
    }

    DynamicArray<U8> encode_index_prefix_entries(const Evaluated& key_val, type::Basic key_dtype, const Evaluated& val_val, type::Basic val_dtype) {
        DynamicArray<U8> out;
        append_component(out, eval_to_cv(key_val, key_dtype), key_dtype);
        append_component(out, eval_to_cv(val_val, val_dtype), val_dtype);
        return out;
    }

    DynamicArray<U8> encode_partition_key(const schema::Table& tbl, TArrayView<const ColumnValue, U64> row_values) {
        DynamicArray<U8> out = encode_token_prefix(compute_partition_token(tbl, row_values));
        for (U64 pk_ci : tbl.partition_key_col_indices) {
            assert_true(pk_ci < row_values.length, "partition column index out of range");
            append_component(out, row_values[pk_ci], tbl.cols[pk_ci].type);
        }
        return out;
    }

    DynamicArray<U8> encode_partition_key_from_evals(const schema::Table& tbl, TArrayView<const Evaluated, U64> evals) {
        DynamicArray<U8> out = encode_token_prefix(compute_partition_token_from_evals(tbl, evals));
        for (U64 i = 0; i < evals.length; i++) {
            const type::Type& type = tbl.cols[tbl.partition_key_col_indices[i]].type;
            append_component(out, eval_to_cv(evals[i], type), type);
        }
        return out;
    }

    DynamicArray<U8> encode_token_prefix(S64 token) {
        DynamicArray<U8> out;
        append_component(out, ColumnValue{token}, type::Basic::bigint);
        return out;
    }

    DynamicArray<U8> make_full_index_key(const DynamicArray<U8>& prefix, TArrayView<const U8, U16> pk_bytes, TArrayView<const U8, U16> ck_bytes) {
        DynamicArray<U8> out;
        auto             sink = io::sync_buffer_writer(out);
        sink(prefix.ptr, prefix.length);
        sink(pk_bytes.ptr, pk_bytes.length);
        if (ck_bytes.length > 0) {
            sink(ck_bytes.ptr, ck_bytes.length);
        }
        return out;
    }

    U16 index_key_ck_start(const schema::Table& tbl, const schema::Index& idx, TArrayView<const U8, U16> key_view) {
        U64 ck_count   = tbl.clustering_key_col_indices.length;
        U64 skip_count = idx.key_specs.length - ck_count;
        U16 pos        = 0;
        for (U64 i = 0; i < skip_count; i++) {
            pos = U16(pos + codec::stored_size(key_view.ptr + pos, idx.key_specs[i].type));
        }
        return pos;
    }

    S64 compute_partition_token(const schema::Table& tbl, TArrayView<const ColumnValue, U64> row_values) {
        bool composite = tbl.partition_key_col_indices.length > 1;
        return hash_partition_components([&](io::Writer w) {
            for (U64 pk_ci : tbl.partition_key_col_indices) {
                assert_true(pk_ci < row_values.length, "partition column index out of range");
                token::write_component(w, row_values[pk_ci], tbl.cols[pk_ci].type, composite);
            }
        });
    }

    S64 compute_partition_token_from_evals(const schema::Table& tbl, TArrayView<const Evaluated, U64> evals) {
        assert_true(evals.length == tbl.partition_key_col_indices.length, "token(...) arity must match partition key column count");
        bool composite = tbl.partition_key_col_indices.length > 1;
        return hash_partition_components([&](io::Writer w) {
            for (U64 i = 0; i < evals.length; i++) {
                const type::Type& type = tbl.cols[tbl.partition_key_col_indices[i]].type;
                token::write_component(w, eval_to_cv(evals[i], type), type, composite);
            }
        });
    }

    static DynamicArray<ColumnValue> decode_components(const schema::Table& tbl, const DynamicArray<U64>& col_indices, TArrayView<const U8, U16> key_bytes, U16 pos) {
        DynamicArray<ColumnValue> out;
        for (U64 i = 0; i < col_indices.length && pos < key_bytes.length; i++) {
            const type::Type& type = tbl.cols[col_indices[i]].type;
            U64               size = codec::stored_size(key_bytes.ptr + pos, type);
            assert_true(pos + size <= key_bytes.length, "key component exceeds the key");
            push_back(out, codec::decode_stored(key_bytes.ptr + pos, size, type));
            pos = U16(pos + size);
        }
        return out;
    }

    DynamicArray<ColumnValue> decode_clustering(const schema::Table& tbl, TArrayView<const U8, U16> key_bytes) {
        return decode_components(tbl, tbl.clustering_key_col_indices, key_bytes, 0);
    }

    DynamicArray<ColumnValue> decode_partition_key(const schema::Table& tbl, TArrayView<const U8, U16> key_bytes) {
        U16 token_size = U16(codec::stored_size(key_bytes.ptr, type::Basic::bigint));
        return decode_components(tbl, tbl.partition_key_col_indices, key_bytes, token_size);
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
