module cql.engine.storage.partition_tree;

import cql.engine.storage.clustering_compare;
import cql.language.codec;

namespace cql::engine::partition_tree {
    S64 token_of(KeyView pk) {
        assert_true_always(pk.length >= sizeof(S64), "a partition key starts with its token");
        return codec::load_be<S64>(pk.ptr);
    }

    KeyView columns_of(KeyView pk) {
        assert_true_always(pk.length >= sizeof(S64), "a partition key starts with its token");
        return {pk.ptr + sizeof(S64), U16(pk.length - sizeof(S64))};
    }

    Ordering compare_columns(const schema::Table& tbl, KeyView a, KeyView b) {
        if (a.length == b.length && os::memory_compare(a.ptr, b.ptr, a.length) == 0) {
            return Ordering::Equal;
        }
        const auto&                                 specs = tbl.partition_key_specs;
        clustering_compare::ClusteringKeyComparator compare{
            {specs.ptr + 1, specs.length - 1}
        };
        Ordering order = compare(a, b);
        if (order != Ordering::Equal || a.length == 0 || b.length == 0) {
            return order;
        }
        return btree::LexicographicComparator{}(a, b);
    }

    DynamicArray<U8> join_key(S64 token, KeyView columns) {
        DynamicArray<U8> key;
        resize(key, U64(sizeof(S64) + columns.length));
        codec::store_be(key.ptr, token);
        os::memory_copy(key.ptr + sizeof(S64), columns.ptr, columns.length);
        return key;
    }
}
