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
import cql.engine.storage.records;

using namespace plexdb;

export namespace cql::engine {
    // the longest encoded partition, clustering or index key that can be stored
    // @note set by the partition tree, whose values hold the key without its token and, at the
    // least, the page of a record
    constexpr U64 MAX_STORED_KEY_BYTES = NumericLimits<U16>::max() - sizeof(U16) - BLOB_RECORD_BYTES + sizeof(S64);
}

// The trees of a table that hold one record per partition, addressed by encoded partition keys.
//
// The tree key is the partition's token and a tie, which counts up from 0 without gaps through the
// partitions that share the token, in key order. The value is the U16 length of the partition key's
// columns, the columns, then the record.
export namespace cql::engine::partition_tree {
    using btree::SearchStrategy;

    S64     token_of(KeyView pk);
    KeyView columns_of(KeyView pk);

    // orders the columns of partition keys that share a token
    // @note no columns are equal to any, and keys that compare equal but differ, such as the decimals
    // 1.0 and 1.00, are ordered by their bytes
    Ordering compare_columns(const schema::Table& tbl, KeyView a, KeyView b);

    template<pager::Handle H>
    using Tree = schema::PartitionBTree<H>;

    template<pager::Handle H>
    using Iterator = btree::Iterator<Tree<H>, KeyView>;

    // the parts of a tree's value, pointing into it
    KeyView      stored_columns(KeyView value);
    StoredRecord stored_record(KeyView value);

    // ========================================================================
    // one record
    // ========================================================================
    // empty when there is none; `overflow` holds it when the partition key is too long for a leaf
    // @note valid until the tree is next written or the transaction ends
    template<pager::Handle H>
    coroutine::Task<StoredRecord> find(Tree<H>& tree, const schema::Table& tbl, KeyView pk, UniquePtr<U8>& overflow);

    // where a partition's record is, or where it would be added
    // @note valid until the tree is next written
    struct Place {
        schema::PartitionKey key;
        btree::Place         in_tree;
        bool                 found;
    };

    // find(), and where the record is
    coroutine::Task<StoredRecord> find(Tree<pager::WriteHandle>& tree, const schema::Table& tbl, KeyView pk, UniquePtr<U8>& overflow, Place& place);
    // adds a record, or replaces the one with the same key, at the place find() gave for `pk`
    coroutine::Task<void> put(Tree<pager::WriteHandle>& tree, Place& place, KeyView pk, const DynamicArray<U8>& record);

    // adds a record, or replaces the one with the same key
    coroutine::Task<void> put(Tree<pager::WriteHandle>& tree, const schema::Table& tbl, KeyView pk, const DynamicArray<U8>& record);
    // false when there is none
    coroutine::Task<bool> remove(Tree<pager::WriteHandle>& tree, const schema::Table& tbl, KeyView pk);

    // ========================================================================
    // iteration
    // ========================================================================
    DynamicArray<U8> join_key(S64 token, KeyView columns);

    // the encoded partition key
    template<pager::Handle H>
    DynamicArray<U8> key_of(const Iterator<H>& it) {
        return join_key(it.key().token, stored_columns(*it));
    }

    // the record with the key `pk`, or the first one not before it, or the first one after it
    template<SearchStrategy Strategy, pager::Handle H>
    coroutine::Task<Iterator<H>> seek(Tree<H>& tree, const schema::Table& tbl, KeyView pk) {
        static_assert(Strategy == SearchStrategy::RequireEquality || Strategy == SearchStrategy::FirstGreaterEqual || Strategy == SearchStrategy::FirstGreater);

        KeyView columns = columns_of(pk);
        S64     token   = token_of(pk);
        auto    end     = btree::end<KeyView>(tree);
        auto    it      = co_await btree::find_it<KeyView, SearchStrategy::FirstGreaterEqual>(tree, schema::PartitionKey{.token = token, .tie = 0});
        while (it != end && it.key().token == token) {
            Ordering order = compare_columns(tbl, stored_columns(*it), columns);
            if (order == Ordering::Greater || (order == Ordering::Equal && Strategy != SearchStrategy::FirstGreater)) {
                if (Strategy == SearchStrategy::RequireEquality && order != Ordering::Equal) {
                    break;
                }
                co_return move(it);
            }
            co_await it.advance();
        }
        if constexpr (Strategy == SearchStrategy::RequireEquality) {
            co_return btree::end<KeyView>(tree);
        } else {
            co_return move(it);
        }
    }
}
