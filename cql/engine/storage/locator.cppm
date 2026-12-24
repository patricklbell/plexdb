export module cql.engine.storage.locator;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine.schema;

using namespace plexdb;

export namespace cql::engine {
    // The partition or clustering keys to read, as encoded key bytes: every key when nothing is set.
    struct KeyBounds {
        DynamicArray<U8> begin;
        DynamicArray<U8> end;
        bool             has_begin       = false;
        bool             has_end         = false;
        bool             begin_inclusive = true;
        bool             end_inclusive   = true;
        // Only the key `begin`.
        bool is_equality = false;
        // The bound holds fewer columns than the clustering key, and covers every key it starts.
        bool begin_is_partial = false;
        bool end_is_partial   = false;
        // Only the keys `in_values`, which may be none.
        bool                           has_in = false;
        DynamicArray<DynamicArray<U8>> in_values;
    };

    struct RowLocator {
        KeyBounds pk; // of keys as key::encode_partition_key encodes them
        KeyBounds ck;

        bool reverse_clustering = false;

        // The index that finds the rows, by its column in the table and its kind, and the encoded
        // value to look up.
        Optional<U64>     index_col_idx;
        schema::IndexKind index_kind = schema::IndexKind::Values;
        DynamicArray<U8>  index_key_prefix;
    };
}
