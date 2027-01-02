module;
#include <coroutine>

export module plexdb.btree;

export import plexdb.btree.in_memory;
export import plexdb.btree.paged;
export import plexdb.btree.policy;

import plexdb.base;
import plexdb.os;
import plexdb.coroutine;

import plexdb.btree.types;
import plexdb.btree.iterator;
import plexdb.btree.algorithm;
import plexdb.btree.constraint;
import plexdb.btree.node;

export namespace plexdb::btree {
    // ========================================================================
    // Iterator<BT, T> — T is the value type returned by operator*, or a byte view of the
    // value, valid until the iterator moves or its transaction ends
    // ========================================================================
    template<BTree BT, typename T>
    struct Iterator {
        IteratorImpl<BTreeKP<BT>, BTreeVP<BT>> impl;
        BT*                                    btree   = nullptr;
        bool                                   reverse = false;

        Iterator() = default;
        explicit Iterator(BT* in_btree)
            : btree(in_btree) {
        }

        coroutine::Task<void> advance() {
            if (this->reverse) {
                co_await prev_iterator_inplace(*this->btree, this->impl);
            } else {
                co_await next_iterator_inplace(*this->btree, this->impl);
            }
        }

        T operator*() const {
            auto v = iterator_value(impl);
            if constexpr (SameAs<T, TArrayView<const U8, U16>>) {
                return v;
            } else {
                assert_true_always(v.length == sizeof(T), "the value does not have the size of T");
                T val;
                os::memory_copy(&val, v.ptr, sizeof(T));
                return val;
            }
        }

        BTreeKeyType<BT> key() const {
            return iterator_key(impl);
        }

        // valid until the iterator moves
        TArrayView<const U8, U16> value() const {
            return iterator_value(impl);
        }

        bool operator==(const Iterator& other) const {
            return impl == other.impl;
        }
    };

    // ========================================================================
    // Raw byte interface — key is BTreeKeyType<BT>, value is a byte view
    // ========================================================================
    // adds an entry, or replaces the value of the one whose key compares equal
    template<BTree BT>
    coroutine::Task<void> insert(BT& t, BTreeKeyType<BT> key, TArrayView<const U8, U16> value) {
        co_await insert_impl(t, key, value);
    }

    // overwrites a value in place
    // @precondition a varlen value keeps its length, `insert` can change it
    template<BTree BT>
    coroutine::Task<bool> update(BT& t, BTreeKeyType<BT> key, TArrayView<const U8, U16> value) {
        co_return co_await update_impl(t, key, value);
    }

    // copies at most `max_size` bytes, `out_size` is the length of the whole value
    template<BTree BT>
    coroutine::Task<bool> find(BT& t, BTreeKeyType<BT> key, U8* out_value, U16 max_size, U16* out_size = nullptr) {
        co_return co_await find_impl(t, key, out_value, max_size, out_size);
    }

    // The value where its leaf holds it, or read into `overflow` when it is in overflow pages.
    // @note valid until the tree is next written or the transaction ends
    template<BTree BT>
    coroutine::Task<Optional<TArrayView<const U8, U16>>> find_view(BT& t, BTreeKeyType<BT> key, UniquePtr<U8>& overflow) {
        return find_view_impl(t, key, overflow);
    }

    // Looks a key up once for reading its value and then writing it, with view_at() and insert_at().
    template<BTree BT>
    coroutine::Task<void> locate(BT& t, BTreeKeyType<BT> key, Place& place) {
        return locate_impl(t, key, place);
    }

    // the value there as find_view() returns it, if there is one
    template<BTree BT>
    coroutine::Task<Optional<TArrayView<const U8, U16>>> view_at(BT& t, const Place& place, UniquePtr<U8>& overflow) {
        return view_at_impl(t, place.at, overflow);
    }

    // insert() for the key that was located at `place`
    template<BTree BT>
    coroutine::Task<void> insert_at(BT& t, Place& place, BTreeKeyType<BT> key, TArrayView<const U8, U16> value) {
        return insert_at_impl(t, place, key, value);
    }

    // the longest value a leaf holds without overflow pages
    template<BTree BT>
    U16 max_leaf_value_bytes(const BT& t) {
        return cell_limits(node_size(t), key_policy(t), value_policy(t)).value;
    }

    // ========================================================================
    // Typed value wrappers — T is trivially copyable, key is BTreeKeyType<BT>
    // ========================================================================
    template<typename T, BTree BT>
        requires TriviallyCopyable<T>
    coroutine::Task<void> tinsert(BT& t, BTreeKeyType<BT> key, T value) {
        co_await insert(t, key, {reinterpret_cast<const U8*>(&value), sizeof(T)});
    }

    template<typename T, BTree BT>
        requires TriviallyCopyable<T>
    coroutine::Task<bool> tupdate(BT& t, BTreeKeyType<BT> key, T value) {
        co_return co_await update(t, key, {reinterpret_cast<const U8*>(&value), sizeof(T)});
    }

    template<typename T, BTree BT>
        requires TriviallyCopyable<T> && TriviallyConstructible<T>
    coroutine::Task<Optional<T>> tfind(BT& t, BTreeKeyType<BT> key) {
        T   value;
        U16 size = 0;
        if (co_await find(t, key, reinterpret_cast<U8*>(&value), sizeof(T), &size)) {
            assert_true_always(size == sizeof(T), "the value does not have the size of T");
            co_return Optional{value};
        }
        co_return Optional<T>{};
    }

    // ========================================================================
    // Iterators — T is the value type for operator*
    // ========================================================================
    template<typename T, BTree BT>
    coroutine::Task<Iterator<BT, T>> begin(BT& t) {
        Iterator<BT, T> it{&t};
        it.impl = co_await begin_iterator_impl(*it.btree);
        co_return move(it);
    }

    template<typename T, BTree BT>
    Iterator<BT, T> end(BT&) {
        return {};
    }

    // Positions at the last key. advance() must use the iterator's `reverse=true`
    // flag (set here) to step backward; rend() is identical to end() — leaf=nullptr.
    template<typename T, BTree BT>
    coroutine::Task<Iterator<BT, T>> rbegin(BT& t) {
        Iterator<BT, T> it{&t};
        it.reverse = true;
        it.impl    = co_await rbegin_iterator_impl(*it.btree);
        co_return move(it);
    }

    template<typename T, BTree BT>
    Iterator<BT, T> rend(BT&) {
        Iterator<BT, T> it{};
        it.reverse = true;
        return it;
    }

    template<typename T, SearchStrategy Strategy, BTree BT>
    coroutine::Task<Iterator<BT, T>> find_it(BT& t, BTreeKeyType<BT> key) {
        Iterator<BT, T> it{&t};
        it.impl = co_await search_iterator_impl<Strategy>(*it.btree, key);
        co_return move(it);
    }

    // ========================================================================
    // size, truncate, remove
    // ========================================================================
    template<BTree BT>
    coroutine::Task<U64> size(BT& t) {
        co_return (co_await read_header(t))->size;
    }

    template<BTree BT>
    coroutine::Task<void> truncate(BT& t) {
        co_await truncate_impl(t);
    }

    template<BTree BT>
    coroutine::Task<bool> remove(BT& t, BTreeKeyType<BT> key) {
        co_return co_await remove_impl(t, key);
    }
}
