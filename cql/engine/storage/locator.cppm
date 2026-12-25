export module cql.engine.storage.locator;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine.schema;
import cql.engine.storage.clustering_compare;

using namespace plexdb;

export namespace cql::engine {
    // the partition or clustering keys to read, as encoded key bytes: every key when nothing is set.
    // A bound with fewer columns than the key compares equal to every key it starts
    struct KeyBounds {
        DynamicArray<U8> begin;
        DynamicArray<U8> end;
        bool             has_begin       = false;
        bool             has_end         = false;
        bool             begin_inclusive = true;
        bool             end_inclusive   = true;
        // `begin` and `end` are the same whole key
        bool is_equality = false;
    };

    KeyBounds exactly(DynamicArray<U8> key);
    bool      is_bounded(const KeyBounds& bounds);
    bool      within(const KeyBounds& bounds, TArrayView<const U8, U16> key, const clustering_compare::ClusteringKeyComparator& compare);

    struct RowLocator {
        // distinct encoded partition keys in the order they are read; every partition when absent
        Optional<DynamicArray<DynamicArray<U8>>> partitions;
        // what to read of each partition: disjoint, in stored order. None reads nothing
        DynamicArray<KeyBounds> clustering{KeyBounds{}};

        bool reverse_clustering = false;

        // the index that finds the rows, by its column in the table and its kind, and the encoded
        // value to look up
        Optional<U64>     index_col_idx;
        schema::IndexKind index_kind = schema::IndexKind::Values;
        DynamicArray<U8>  index_key_prefix;
    };
}
