module;
#include <coroutine>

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

    // ========================================================================
    // values
    // ========================================================================
    KeyView stored_columns(KeyView value) {
        assert_true_always(value.length >= sizeof(U16), "a partition's value is cut short");
        U16 length = os::memory_cast<U16>(value.ptr);
        assert_true_always(length <= value.length - sizeof(U16), "a partition's value is cut short");
        return {value.ptr + sizeof(U16), length};
    }

    StoredRecord stored_record(KeyView value) {
        KeyView columns = stored_columns(value);
        U64     start   = sizeof(U16) + columns.length;
        return {value.ptr + start, U16(value.length - start)};
    }

    static DynamicArray<U8> make_value(KeyView columns, const DynamicArray<U8>& stored) {
        DynamicArray<U8> value;
        resize(value, sizeof(U16) + columns.length + stored.length);
        os::memory_copy(value.ptr, &columns.length, sizeof(U16));
        os::memory_copy(value.ptr + sizeof(U16), columns.ptr, columns.length);
        os::memory_copy(value.ptr + sizeof(U16) + columns.length, stored.ptr, stored.length);
        return value;
    }

    // what a leaf has left for a record beside the partition key's columns
    static U64 record_room(const Tree<pager::WriteHandle>& tree, KeyView columns) {
        U64 used = sizeof(U16) + columns.length;
        return max(U64(btree::max_leaf_value_bytes(tree)), used) - used;
    }

    // ========================================================================
    // one record
    // ========================================================================
    struct Place {
        schema::PartitionKey key;
        Optional<KeyView>    value; // what the tree holds there
        bool                 found; // whether that is the partition's
    };

    // where the partition is, or where it would be added
    template<pager::Handle H>
    static coroutine::Task<Place> locate(Tree<H>& tree, const schema::Table& tbl, KeyView pk, UniquePtr<U8>& overflow) {
        KeyView columns = columns_of(pk);
        for (schema::PartitionKey key{.token = token_of(pk), .tie = 0};; key.tie++) {
            Optional<KeyView> value = co_await btree::find_view(tree, key, overflow);
            Ordering          order = value ? compare_columns(tbl, stored_columns(*value), columns) : Ordering::Greater;
            if (order != Ordering::Less) {
                co_return Place{.key = key, .value = value, .found = order == Ordering::Equal};
            }
        }
    }

    template<pager::Handle H>
    coroutine::Task<StoredRecord> find(Tree<H>& tree, const schema::Table& tbl, KeyView pk, UniquePtr<U8>& overflow) {
        Place at = co_await locate(tree, tbl, pk, overflow);
        co_return at.found ? stored_record(*at.value) : StoredRecord(nullptr, 0);
    }

    template coroutine::Task<StoredRecord> find(Tree<pager::ReadHandle>&, const schema::Table&, KeyView, UniquePtr<U8>&);
    template coroutine::Task<StoredRecord> find(Tree<pager::WriteHandle>&, const schema::Table&, KeyView, UniquePtr<U8>&);

    static DynamicArray<U8> copy_value(KeyView value) {
        DynamicArray<U8> out;
        resize(out, U64(value.length));
        os::memory_copy(out.ptr, value.ptr, value.length);
        return out;
    }

    coroutine::Task<void> put(Tree<pager::WriteHandle>& tree, const schema::Table& tbl, KeyView pk, const DynamicArray<U8>& record) {
        assert_true_always(pk.length <= MAX_STORED_KEY_BYTES, "the partition key is too long");
        KeyView       columns = columns_of(pk);
        UniquePtr<U8> overflow;
        Place         at       = co_await locate(tree, tbl, pk, overflow);
        StoredRecord  replaced = at.found ? stored_record(*at.value) : StoredRecord(nullptr, 0);
        // the values that were here and after move up by one tie
        bool             displaces = at.value && !at.found;
        DynamicArray<U8> displaced = displaces ? copy_value(*at.value) : DynamicArray<U8>{};
        DynamicArray<U8> placed    = make_value(columns, co_await store_record(tree.tx, replaced, record, record_room(tree, columns)));
        co_await btree::insert(tree, at.key, placed);
        while (displaces) {
            at.key.tie++;
            Optional<KeyView> next = co_await btree::find_view(tree, at.key, overflow);
            placed                 = move(displaced);
            displaces              = next.has_value();
            displaced              = displaces ? copy_value(*next) : DynamicArray<U8>{};
            co_await btree::insert(tree, at.key, placed);
        }
    }

    coroutine::Task<bool> remove(Tree<pager::WriteHandle>& tree, const schema::Table& tbl, KeyView pk) {
        UniquePtr<U8> overflow;
        Place         at = co_await locate(tree, tbl, pk, overflow);
        if (!at.found) {
            co_return false;
        }
        co_await free_record(tree.tx, stored_record(*at.value));
        // the values after it move down by one tie
        while (true) {
            schema::PartitionKey next{.token = at.key.token, .tie = at.key.tie + 1};
            Optional<KeyView>    value = co_await btree::find_view(tree, next, overflow);
            if (!value) {
                co_return co_await btree::remove(tree, at.key);
            }
            co_await btree::insert(tree, at.key, copy_value(*value));
            at.key = next;
        }
    }
}
