export module cql.engine.storage.key;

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
import cql.language.types;
import cql.language.statements;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::key {
    // @note clustering-key bytes are not memcmp-orderable; always compare via this.
    Ordering compare_clustering(const schema::Table& tbl, TArrayView<const U8, U16> a, TArrayView<const U8, U16> b);

    DynamicArray<U8> encode_clustering(const schema::Table& tbl, TArrayView<const Evaluated, U64> clustering_vals);
    DynamicArray<U8> encode_clustering_prefix(const schema::Table& tbl, TArrayView<const Evaluated, U64> vals);

    // @note index keys use the same self-delimiting encoding as clustering keys.
    DynamicArray<U8> encode_index_prefix(const Evaluated& val, type::Basic dtype);
    DynamicArray<U8> encode_index_prefix_from_cv(const ColumnValue& cv, type::Basic dtype);
    DynamicArray<U8> encode_index_prefix(const Evaluated& val, const type::Type& type);
    DynamicArray<U8> encode_index_prefix_from_cv(const ColumnValue& cv, const type::Type& type);

    // Prefix for `WHERE m[k] = v`: key component then value component.
    DynamicArray<U8> encode_index_prefix_entries(const Evaluated& key_val, type::Basic key_dtype, const Evaluated& val_val, type::Basic val_dtype);

    // Partition key: the token component, then the partition-key columns, so distinct keys
    // sharing a token stay distinct. Also the partition component of every index key.
    DynamicArray<U8> encode_partition_key(const schema::Table& tbl, TArrayView<const ColumnValue, U64> row_values);
    // `evals` holds the partition-key columns in key order
    DynamicArray<U8> encode_partition_key_from_evals(const schema::Table& tbl, TArrayView<const Evaluated, U64> evals);
    // compares equal to every partition key with this token, so a first-greater-equal seek on
    // it finds the first of them
    DynamicArray<U8> encode_token_prefix(S64 token);

    // @note layout: indexed-value component(s) ++ pk component ++ ck_bytes.
    DynamicArray<U8> make_full_index_key(const DynamicArray<U8>& prefix, TArrayView<const U8, U16> pk_bytes, TArrayView<const U8, U16> ck_bytes);

    U16 index_key_ck_start(const schema::Table& tbl, const schema::Index& idx, TArrayView<const U8, U16> key_view);

    S64 compute_partition_token(const schema::Table& tbl, TArrayView<const ColumnValue, U64> row_values);
    S64 compute_partition_token_from_evals(const schema::Table& tbl, TArrayView<const Evaluated, U64> evals);

    // @note partial CK prefixes are legal; a component is only absent past the last one present.
    DynamicArray<ColumnValue> decode_clustering(const schema::Table& tbl, TArrayView<const U8, U16> key_bytes);
    // The partition-key columns of an encode_partition_key result, in key order.
    DynamicArray<ColumnValue> decode_partition_key(const schema::Table& tbl, TArrayView<const U8, U16> key_bytes);
    // sets the slots of the key columns in `values`, one per table slot; an empty key sets none
    void fill_key_slots(const schema::Table& tbl, TArrayView<const U8, U16> pk_bytes, TArrayView<const U8, U16> ck_bytes, DynamicArray<ColumnValue>& values);
}
