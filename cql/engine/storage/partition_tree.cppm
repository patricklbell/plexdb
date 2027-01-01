module;
#include <coroutine>

export module cql.engine.storage.partition_tree;

import plexdb.base;
import plexdb.btree;
import plexdb.btree.types;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.pager;

import cql.engine.schema;

using namespace plexdb;

export namespace cql::engine {
    // the longest encoded partition, clustering or index key that can be stored
    // @note set by the partition tree, whose values hold an entry and the key without its token
    constexpr U64 MAX_STORED_KEY_BYTES = NumericLimits<U16>::max() - sizeof(schema::PartitionEntry) + sizeof(S64);
}

// The trees of a table that hold one entry per partition, addressed by encoded partition keys.
//
// The tree key is the partition's token and a tie, which counts up from 0 without gaps through the
// partitions that share the token, in key order. The value is the entry followed by the partition
// key's columns.
export namespace cql::engine::partition_tree {
    using KeyView = TArrayView<const U8, U16>;
    using btree::SearchStrategy;

    S64     token_of(KeyView pk);
    KeyView columns_of(KeyView pk);

    // orders the columns of partition keys that share a token
    // @note no columns are equal to any, and keys that compare equal but differ, such as the decimals
    // 1.0 and 1.00, are ordered by their bytes
    Ordering compare_columns(const schema::Table& tbl, KeyView a, KeyView b);

    template<pager::Handle H>
    using Tree = schema::PartitionBTree<H>;

    template<typename Entry, pager::Handle H>
    using Iterator = btree::Iterator<Tree<H>, Entry>;

    // ========================================================================
    // one entry
    // ========================================================================
    template<typename Entry>
    KeyView stored_columns(KeyView value) {
        assert_true_always(value.length >= sizeof(Entry), "a partition's value is shorter than its entry");
        return {value.ptr + sizeof(Entry), U16(value.length - sizeof(Entry))};
    }

    template<typename Entry>
    DynamicArray<U8> make_value(const Entry& entry, KeyView columns) {
        DynamicArray<U8> value;
        resize(value, U64(sizeof(Entry) + columns.length));
        os::memory_copy(value.ptr, &entry, sizeof(Entry));
        os::memory_copy(value.ptr + sizeof(Entry), columns.ptr, columns.length);
        return value;
    }

    template<pager::Handle H>
    coroutine::Task<Optional<DynamicArray<U8>>> read_value(Tree<H>& tree, schema::PartitionKey key) {
        DynamicArray<U8> value;
        resize(value, 128_u64);
        U16 length = 0;
        if (!co_await btree::find(tree, key, value.ptr, U16(value.length), &length)) {
            co_return Optional<DynamicArray<U8>>{};
        }
        bool was_cut = length > value.length;
        resize(value, U64(length));
        if (was_cut) {
            co_await btree::find(tree, key, value.ptr, length);
        }
        co_return Optional<DynamicArray<U8>>{move(value)};
    }

    template<typename Entry, pager::Handle H>
    coroutine::Task<Optional<Entry>> find(Tree<H>& tree, const schema::Table& tbl, KeyView pk) {
        KeyView columns = columns_of(pk);
        for (schema::PartitionKey key{.token = token_of(pk), .tie = 0};; key.tie++) {
            Optional<DynamicArray<U8>> value = co_await read_value(tree, key);
            if (!value) {
                co_return Optional<Entry>{};
            }
            Ordering order = compare_columns(tbl, stored_columns<Entry>(*value), columns);
            if (order == Ordering::Equal) {
                co_return Optional<Entry>{os::memory_cast<Entry>(value->ptr)};
            }
            if (order == Ordering::Greater) {
                co_return Optional<Entry>{};
            }
        }
    }

    // adds an entry, or replaces the one with the same key
    template<typename Entry>
    coroutine::Task<void> put(Tree<pager::WriteHandle>& tree, const schema::Table& tbl, KeyView pk, Entry entry) {
        assert_true_always(pk.length <= MAX_STORED_KEY_BYTES, "the partition key is too long");
        DynamicArray<U8> placed = make_value(entry, columns_of(pk));
        for (schema::PartitionKey key{.token = token_of(pk), .tie = 0};; key.tie++) {
            Optional<DynamicArray<U8>> stored = co_await read_value(tree, key);
            Ordering                   order  = Ordering::Greater;
            if (stored) {
                order = compare_columns(tbl, stored_columns<Entry>(*stored), stored_columns<Entry>(placed));
            }
            if (order == Ordering::Less) {
                continue;
            }
            co_await btree::insert(tree, key, placed);
            if (!stored || order == Ordering::Equal) {
                co_return;
            }
            // the entry that was here moves up by one tie
            placed = move(*stored);
        }
    }

    template<typename Entry>
    coroutine::Task<bool> remove(Tree<pager::WriteHandle>& tree, const schema::Table& tbl, KeyView pk) {
        KeyView              columns = columns_of(pk);
        schema::PartitionKey key{.token = token_of(pk), .tie = 0};
        while (true) {
            Optional<DynamicArray<U8>> value = co_await read_value(tree, key);
            if (!value) {
                co_return false;
            }
            if (compare_columns(tbl, stored_columns<Entry>(*value), columns) == Ordering::Equal) {
                break;
            }
            key.tie++;
        }
        // the entries after it move down by one tie
        while (true) {
            schema::PartitionKey       next{.token = key.token, .tie = key.tie + 1};
            Optional<DynamicArray<U8>> value = co_await read_value(tree, next);
            if (!value) {
                co_return co_await btree::remove(tree, key);
            }
            co_await btree::insert(tree, key, *value);
            key = next;
        }
    }

    // ========================================================================
    // iteration
    // ========================================================================
    template<typename Entry, pager::Handle H>
    Entry entry_of(const Iterator<Entry, H>& it) {
        KeyView value = it.value();
        assert_true_always(value.length >= sizeof(Entry), "a partition's value is shorter than its entry");
        return os::memory_cast<Entry>(value.ptr);
    }

    DynamicArray<U8> join_key(S64 token, KeyView columns);

    // the encoded partition key
    template<typename Entry, pager::Handle H>
    DynamicArray<U8> key_of(const Iterator<Entry, H>& it) {
        return join_key(it.key().token, stored_columns<Entry>(it.value()));
    }

    // the entry with the key `pk`, or the first one not before it, or the first one after it
    template<typename Entry, SearchStrategy Strategy, pager::Handle H>
    coroutine::Task<Iterator<Entry, H>> seek(Tree<H>& tree, const schema::Table& tbl, KeyView pk) {
        static_assert(Strategy == SearchStrategy::RequireEquality || Strategy == SearchStrategy::FirstGreaterEqual || Strategy == SearchStrategy::FirstGreater);

        KeyView columns = columns_of(pk);
        S64     token   = token_of(pk);
        auto    end     = btree::end<Entry>(tree);
        auto    it      = co_await btree::find_it<Entry, SearchStrategy::FirstGreaterEqual>(tree, schema::PartitionKey{.token = token, .tie = 0});
        while (it != end && it.key().token == token) {
            Ordering order = compare_columns(tbl, stored_columns<Entry>(it.value()), columns);
            if (order == Ordering::Greater || (order == Ordering::Equal && Strategy != SearchStrategy::FirstGreater)) {
                if (Strategy == SearchStrategy::RequireEquality && order != Ordering::Equal) {
                    break;
                }
                co_return move(it);
            }
            co_await it.advance();
        }
        if constexpr (Strategy == SearchStrategy::RequireEquality) {
            co_return btree::end<Entry>(tree);
        } else {
            co_return move(it);
        }
    }
}
