module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

export module plexdb.btree.algorithm;

export import plexdb.btree.in_memory.detail;
export import plexdb.btree.paged.detail;

import plexdb.base;
import plexdb.os;
import plexdb.coroutine;
import plexdb.dynamic.containers;

import plexdb.btree.constraint;
import plexdb.btree.policy;
import plexdb.btree.types;
import plexdb.btree.node;
import plexdb.btree.slots;
import plexdb.btree.iterator;

export namespace plexdb::btree {
    // ========================================================================
    // overflow pages
    // ========================================================================
    template<BTree BT>
    coroutine::Task<NodeRef> write_overflow(BT& t, TArrayView<const U8, U16> bytes) {
        const U32 page_bytes = overflow_page_bytes(node_size(t));
        NodeRef   first      = 0;
        Node*     last       = nullptr;
        for (U32 at = 0; at < bytes.length; at += page_bytes) {
            NodeRef ref  = co_await create_leaf(t);
            Node*   node = co_await update_node(t, ref);
            os::memory_copy(node_data(node), bytes.ptr + at, min(page_bytes, bytes.length - at));
            if (last == nullptr) {
                first = ref;
            } else {
                last->next = ref;
            }
            last = node;
        }
        co_return first;
    }

    // replaces as many bytes as were written
    template<BTree BT>
    coroutine::Task<void> update_overflow(BT& t, NodeRef ref, TArrayView<const U8, U16> bytes) {
        const U32 page_bytes = overflow_page_bytes(node_size(t));
        for (U32 at = 0; at < bytes.length; at += page_bytes) {
            assert_true_always(ref != 0, "the overflow pages are shorter than the entry");
            Node* node = co_await update_node(t, ref);
            os::memory_copy(node_data(node), bytes.ptr + at, min(page_bytes, bytes.length - at));
            ref = node->next;
        }
    }

    template<BTree BT>
    coroutine::Task<void> read_overflow(BT& t, NodeRef ref, U8* out, U16 length) {
        const U32 page_bytes = overflow_page_bytes(node_size(t));
        for (U32 at = 0; at < length; at += page_bytes) {
            assert_true_always(ref != 0, "the overflow pages are shorter than the entry");
            const Node* node = co_await read_node(t, ref);
            os::memory_copy(out + at, node_data(node), min(page_bytes, length - at));
            ref = node->next;
        }
    }

    template<BTree BT>
    coroutine::Task<NodeRef> copy_overflow(BT& t, NodeRef ref, U16 length) {
        UniquePtr<U8> bytes{os::allocate(length), length};
        co_await read_overflow(t, ref, bytes.ptr, length);
        co_return co_await write_overflow(t, {bytes.ptr, length});
    }

    template<BTree BT>
    coroutine::Task<void> free_overflow(BT& t, NodeRef ref) {
        while (ref != 0) {
            NodeRef next = (co_await read_node(t, ref))->next;
            co_await delete_node(t, ref);
            ref = next;
        }
    }

    // frees the overflow pages of an entry
    // @note `cell` may point into a node, which stays in place while it is written
    template<BTree BT>
    coroutine::Task<void> free_cell(BT& t, auto page, Cell cell) {
        if (has_overflow_key(page, cell)) {
            co_await free_overflow(t, os::memory_cast<NodeRef>(cell.key));
        }
        if (has_overflow_value(page, cell)) {
            co_await free_overflow(t, os::memory_cast<NodeRef>(cell.value));
        }
    }

    // ========================================================================
    // search
    // ========================================================================
    // Finishes a search that stopped at a key in overflow pages.
    // @note reading them may evict the node, so it is read again each time
    template<BinarySearchPolicy Policy, BTree BT>
    coroutine::Task<CountType> search_overflow(BT& t, NodeRef ref, bool is_leaf, BTreeKeyType<BT> key, SearchRange r) {
        auto kp = key_policy(t);
        auto vp = value_policy(t);
        U32  ns = node_size(t);

        UniquePtr<U8> bytes{os::allocate(NumericLimits<U16>::max()), NumericLimits<U16>::max()};
        while (r.lo < r.hi) {
            CountType mid  = middle(r);
            Cell      cell = with_page(co_await read_node(t, ref), ns, kp, vp, is_leaf, [&](auto page) { return cell_at(page, mid); });
            co_await read_overflow(t, os::memory_cast<NodeRef>(cell.key), bytes.ptr, cell.key_length);
            narrow<Policy>(r, mid, compare_key(kp, read_key(kp, bytes.ptr, cell.key_length), key));
            with_page(co_await read_node(t, ref), ns, kp, vp, is_leaf, [&](auto page) { search_page<Policy>(page, kp, key, r); });
        }
        co_return r.lo;
    }

    template<BTree BT>
    coroutine::Task<bool> equals_overflow(BT& t, NodeRef key_ref, U16 key_length, BTreeKeyType<BT> key) {
        auto          kp = key_policy(t);
        UniquePtr<U8> bytes{os::allocate(key_length), key_length};
        co_await read_overflow(t, key_ref, bytes.ptr, key_length);
        co_return compare_key(kp, read_key(kp, bytes.ptr, key_length), key) == Ordering::Equal;
    }

    inline void push(Path& path, PathItem item) {
        assert_true_always(path.length < Path::MAX_DEPTH, "the tree is too deep");
        path.items[path.length++] = item;
    }
    inline PathItem pop(Path& path) noexcept {
        return path.items[--path.length];
    }

    // the leaf for `key`; fills `path` when there is one
    template<BinarySearchPolicy Policy, BTree BT>
    coroutine::Task<NodeRef> find_leaf(BT& t, BTreeKeyType<BT> key, Path* path = nullptr) {
        auto   kp  = key_policy(t);
        auto   vp  = value_policy(t);
        U32    ns  = node_size(t);
        Header h   = *(co_await read_header(t));
        auto   ref = h.root;
        for (U64 depth = 0; depth < h.depth; depth++) {
            const Node* node = co_await read_node(t, ref);
            assert_true(node->key_count >= 1, "an internal node has no keys");
            SearchRange r{.lo = 0, .hi = node->key_count};
            search_page<Policy>(internal_page(node, ns, kp, vp), kp, key, r);
            if (r.lo < r.hi) {
                r.lo = co_await search_overflow<Policy>(t, ref, false, key, r);
                node = co_await read_node(t, ref);
            }
            if (path != nullptr) {
                push(*path, {.node = ref, .child_idx = r.lo});
            }
            ref = internal_child(node, ns, kp, vp, r.lo);
        }
        co_return ref;
    }

    // the position of the first key in the leaf that is not before `key`, or is after it
    template<BinarySearchPolicy Policy, BTree BT>
    coroutine::Task<CountType> find_in_leaf(BT& t, NodeRef ref, BTreeKeyType<BT> key) {
        auto        kp   = key_policy(t);
        const Node* node = co_await read_node(t, ref);
        SearchRange r{.lo = 0, .hi = node->key_count};
        search_page<Policy>(leaf_page(node, node_size(t), kp, value_policy(t)), kp, key, r);
        co_return r.lo == r.hi ? r.lo : co_await search_overflow<Policy>(t, ref, true, key, r);
    }

    template<BTree BT>
    coroutine::Task<bool> is_key_at(BT& t, NodeRef ref, CountType idx, BTreeKeyType<BT> key) {
        auto        kp   = key_policy(t);
        const Node* node = co_await read_node(t, ref);
        if (idx >= node->key_count) {
            co_return false;
        }
        auto page = leaf_page(node, node_size(t), kp, value_policy(t));
        Cell cell = cell_at(page, idx);
        if (has_overflow_key(page, cell)) {
            co_return co_await equals_overflow(t, os::memory_cast<NodeRef>(cell.key), cell.key_length, key);
        }
        co_return compare_key(kp, read_key(kp, cell.key, cell.key_length), key) == Ordering::Equal;
    }

    template<BTree BT>
    coroutine::Task<Position> find_key(BT& t, BTreeKeyType<BT> key, Path* path = nullptr) {
        constexpr auto policy = BinarySearchPolicy::GreaterEqual;

        auto        kp   = key_policy(t);
        NodeRef     leaf = co_await find_leaf<BinarySearchPolicy::Greater>(t, key, path);
        auto        page = leaf_page(co_await read_node(t, leaf), node_size(t), kp, value_policy(t));
        SearchRange r{.lo = 0, .hi = page.count};
        search_page<policy>(page, kp, key, r);
        if (r.lo < r.hi) {
            r.lo = co_await search_overflow<policy>(t, leaf, true, key, r);
            co_return Position{.leaf = leaf, .idx = r.lo, .found = co_await is_key_at(t, leaf, r.lo, key)};
        }
        if (r.lo == page.count) {
            co_return Position{.leaf = leaf, .idx = r.lo, .found = false};
        }
        Cell cell  = cell_at(page, r.lo);
        bool found = has_overflow_key(page, cell)
                       ? co_await equals_overflow(t, os::memory_cast<NodeRef>(cell.key), cell.key_length, key)
                       : compare_key(kp, read_key(kp, cell.key, cell.key_length), key) == Ordering::Equal;
        co_return Position{.leaf = leaf, .idx = r.lo, .found = found};
    }

    template<BTree BT>
    coroutine::Task<void> locate_impl(BT& t, BTreeKeyType<BT> key, Place& place) {
        ZoneScopedN("btree::locate");
        place.path.length = 0;
        place.at          = co_await find_key(t, key, &place.path);
    }

    template<BTree BT>
    coroutine::Task<bool> find_impl(BT& t, BTreeKeyType<BT> key, U8* out_value, U16 max_size, U16* out_size) {
        ZoneScopedN("btree::find");
        Position at = co_await find_key(t, key);
        if (!at.found) {
            co_return false;
        }
        auto page = leaf_page(co_await read_node(t, at.leaf), node_size(t), key_policy(t), value_policy(t));
        Cell cell = cell_at(page, at.idx);
        U16  size = min(cell.value_length, max_size);
        if (out_size) {
            *out_size = cell.value_length;
        }
        if (has_overflow_value(page, cell)) {
            co_await read_overflow(t, os::memory_cast<NodeRef>(cell.value), out_value, size);
        } else {
            os::memory_copy(out_value, cell.value, size);
        }
        co_return true;
    }

    template<BTree BT>
    coroutine::Task<Optional<TArrayView<const U8, U16>>> view_at_impl(BT& t, Position at, UniquePtr<U8>& overflow) {
        if (!at.found) {
            co_return Optional<TArrayView<const U8, U16>>{};
        }
        auto page = leaf_page(co_await read_node(t, at.leaf), node_size(t), key_policy(t), value_policy(t));
        Cell cell = cell_at(page, at.idx);
        if (has_overflow_value(page, cell)) {
            overflow = UniquePtr<U8>{os::allocate(cell.value_length), cell.value_length};
            co_await read_overflow(t, os::memory_cast<NodeRef>(cell.value), overflow.ptr, cell.value_length);
            co_return TArrayView<const U8, U16>{overflow.ptr, cell.value_length};
        }
        co_return TArrayView<const U8, U16>{cell.value, cell.value_length};
    }

    template<BTree BT>
    coroutine::Task<Optional<TArrayView<const U8, U16>>> find_view_impl(BT& t, BTreeKeyType<BT> key, UniquePtr<U8>& overflow) {
        ZoneScopedN("btree::find_view");
        co_return co_await view_at_impl(t, co_await find_key(t, key), overflow);
    }

    // @note compiled out unless PLEXDB_DEBUG, and skips keys in overflow pages
    template<KeyPolicy KP, ValuePolicy VP>
    void assert_sorted(const Node* node, U32 ns, KP kp, VP vp, bool is_leaf) {
        if constexpr (k_debug) {
            with_page(node, ns, kp, vp, is_leaf, [&](auto page) {
                for (CountType i = 1; i < page.count; i++) {
                    Cell a = cell_at(page, static_cast<CountType>(i - 1));
                    Cell b = cell_at(page, i);
                    if (has_overflow_key(page, a) || has_overflow_key(page, b)) {
                        continue;
                    }
                    Ordering ordering = compare_key(kp, read_key(kp, a.key, a.key_length), read_key(kp, b.key, b.key_length));
                    assert_true(ordering == Ordering::Less, "the keys of a node must be strictly increasing");
                }
            });
        }
    }

    // ========================================================================
    // insert
    // ========================================================================
    // the stored bytes of a key that moves between nodes
    struct OwnedKey {
        UniquePtr<U8> bytes{};
        U16           length = 0;
        U64           head   = 0;
    };

    OwnedKey copy_key(const auto& page, const Cell& cell) {
        U32      size = has_overflow_key(page, cell) ? U32(sizeof(NodeRef)) : U32(cell.key_length);
        OwnedKey key{
            .bytes  = UniquePtr<U8>{os::allocate(max(size, 1u)), max(size, 1u)},
            .length = cell.key_length,
            .head   = cell.head,
        };
        os::memory_copy(key.bytes.ptr, cell.key, size);
        return key;
    }

    inline Cell internal_cell(const OwnedKey& key, const NodeRef& child) noexcept {
        return {.key_length = key.length, .value_length = sizeof(NodeRef), .key = key.bytes.ptr, .value = reinterpret_cast<const U8*>(&child), .head = key.head};
    }

    // the separator left of a leaf: a copy of its first key, with its own overflow pages
    template<BTree BT>
    coroutine::Task<OwnedKey> make_separator(BT& t, const Node* leaf) {
        auto     page = leaf_page(leaf, node_size(t), key_policy(t), value_policy(t));
        Cell     cell = cell_at(page, 0);
        OwnedKey key  = copy_key(page, cell);
        if (has_overflow_key(page, cell)) {
            NodeRef copy = co_await copy_overflow(t, os::memory_cast<NodeRef>(cell.key), cell.key_length);
            os::memory_copy(key.bytes.ptr, &copy, sizeof(copy));
        }
        co_return move(key);
    }

    template<BTree BT>
    coroutine::Task<void> link_right_sibling(BT& t, NodeRef left_ref, Node* left, NodeRef right_ref, Node* right) {
        right->prev = left_ref;
        right->next = left->next;
        left->next  = right_ref;
        if (right->next != 0) {
            (co_await update_node(t, right->next))->prev = right_ref;
        }
    }

    // Inserts an entry into the node `ref`, which `path` leads to. A node without room is split, and
    // the separator of its halves is inserted into its parent in turn.
    template<BTree BT>
    coroutine::Task<void> insert_cell(BT& t, Path& path, NodeRef ref, CountType idx, Cell cell, bool is_leaf) {
        auto kp = key_policy(t);
        auto vp = value_policy(t);
        U32  ns = node_size(t);

        OwnedKey separator;
        NodeRef  right_ref = 0;
        while (true) {
            Node* node     = co_await update_node(t, ref);
            bool  inserted = with_page(node, ns, kp, vp, is_leaf, [&](auto page) {
                if (!has_room(page, cell)) {
                    return false;
                }
                insert(page, idx, cell);
                return true;
            });
            if (inserted) {
                assert_sorted(node, ns, kp, vp, is_leaf);
                co_return;
            }

            ZoneScopedN("btree::split");
            NodeRef  new_ref = is_leaf ? co_await create_leaf(t) : co_await create_internal(t);
            Node*    right   = co_await update_node(t, new_ref);
            OwnedKey new_separator;
            co_await link_right_sibling(t, ref, node, new_ref, right);
            if (is_leaf) {
                auto      page       = leaf_page(node, ns, kp, vp);
                auto      right_page = leaf_page(right, ns, kp, vp);
                CountType left_count = max(min(balanced_split(page), static_cast<CountType>(page.count - 1)), CountType(1));
                append_suffix(right_page, page, left_count);
                truncate(page, left_count);
                new_separator = co_await make_separator(t, right);
                if (idx <= left_count) {
                    insert(page, idx, cell);
                } else {
                    insert(right_page, static_cast<CountType>(idx - left_count), cell);
                }
            } else {
                // @note the key before the right half moves up, so each half keeps one only when
                // 2 <= first_right < count
                auto      page               = internal_page(node, ns, kp, vp);
                auto      right_page         = internal_page(right, ns, kp, vp);
                CountType first_right        = min(max(balanced_split(page), CountType(2)), static_cast<CountType>(page.count - 1));
                CountType left_count         = static_cast<CountType>(first_right - 1);
                *first_child_ptr(right_page) = child_at(page, first_right);
                append_suffix(right_page, page, first_right);
                new_separator = copy_key(page, cell_at(page, left_count));
                truncate(page, left_count);
                if (idx <= left_count) {
                    insert(page, idx, cell);
                } else {
                    insert(right_page, static_cast<CountType>(idx - first_right), cell);
                }
            }
            assert_true_always(node->key_count >= 1 && right->key_count >= 1, "a split must leave keys in both halves");
            assert_sorted(node, ns, kp, vp, is_leaf);
            assert_sorted(right, ns, kp, vp, is_leaf);

            // @note `cell` points into the previous separator until here
            separator = move(new_separator);
            right_ref = new_ref;
            cell      = internal_cell(separator, right_ref);
            is_leaf   = false;
            if (path.length == 0) {
                NodeRef root_ref  = co_await create_internal(t);
                auto    root_page = internal_page(co_await update_node(t, root_ref), ns, kp, vp);

                *first_child_ptr(root_page) = ref;
                insert(root_page, 0, cell);
                Header& h = *(co_await update_header(t));
                h.root    = root_ref;
                h.depth++;
                co_return;
            }
            PathItem parent = pop(path);
            ref             = parent.node;
            idx             = parent.child_idx;
        }
    }

    // replaces a value with one of the same length
    template<BTree BT>
    coroutine::Task<void> overwrite_value(BT& t, NodeRef leaf, CountType idx, TArrayView<const U8, U16> value) {
        auto vp   = value_policy(t);
        auto page = leaf_page(co_await update_node(t, leaf), node_size(t), key_policy(t), vp);
        Cell cell = cell_at(page, idx);
        assert_true_always(cell.value_length == stored_value_size(vp, value), "the value does not have the length of the one it replaces");
        if (has_overflow_value(page, cell)) {
            co_await update_overflow(t, os::memory_cast<NodeRef>(cell.value), value);
        } else {
            write_value(vp, const_cast<U8*>(cell.value), value);
        }
    }

    // `place` is where `key` was located
    template<BTree BT>
    coroutine::Task<void> insert_at_impl(BT& t, Place& place, BTreeKeyType<BT> key, TArrayView<const U8, U16> value) {
        ZoneScopedN("btree::insert");
        using KP = BTreeKP<BT>;
        auto kp  = key_policy(t);
        auto vp  = value_policy(t);
        U32  ns  = node_size(t);
        assert_true_always(is_node_size_valid(ns, kp, vp), "the nodes do not suit the entries");
        U16 key_length   = stored_key_size(kp, key);
        U16 value_length = stored_value_size(vp, value);

        const Position at = place.at;
        if constexpr (k_debug) {
            Position now = co_await find_key(t, key);
            assert_true(now.leaf == at.leaf && now.idx == at.idx && now.found == at.found, "the tree was written since the key was located");
        }
        // @note keys that compare equal can differ in bytes, and the one that is stored stays
        UniquePtr<U8> stored_key{};
        if (at.found) {
            auto page = leaf_page(co_await update_node(t, at.leaf), ns, kp, vp);
            Cell cell = cell_at(page, at.idx);
            if (cell.value_length == value_length) {
                co_await overwrite_value(t, at.leaf, at.idx, value);
                co_return;
            }
            if constexpr (!KP::is_fixed_size) {
                U16 stored_bytes = has_overflow_key(page, cell) ? U16(sizeof(NodeRef)) : cell.key_length;
                stored_key       = UniquePtr<U8>{os::allocate(stored_bytes), stored_bytes};
                os::memory_copy(stored_key.ptr, cell.key, stored_bytes);
                key_length = cell.key_length;
            }
            if (has_overflow_value(page, cell)) {
                co_await free_overflow(t, os::memory_cast<NodeRef>(cell.value));
            }
            remove(page, at.idx);
        }

        UniquePtr<U8> padded{};
        if (value.length != value_length) {
            padded = UniquePtr<U8>{os::allocate(value_length), value_length};
            write_value(vp, padded.ptr, value);
            value = {padded.ptr, value_length};
        }
        Cell cell{.key_length = key_length, .value_length = value_length, .key = nullptr, .value = value.ptr, .head = key_head(kp, key).bits};
        if constexpr (KP::is_fixed_size) {
            cell.key = reinterpret_cast<const U8*>(&key);
        } else {
            cell.key = key.ptr;
        }
        NodeRef key_ref   = 0;
        NodeRef value_ref = 0;
        if constexpr (!KP::is_fixed_size || !BTreeVP<BT>::is_fixed_size) {
            CellLimits limits = cell_limits(ns, kp, vp);
            if (stored_key.ptr != nullptr) {
                cell.key = stored_key.ptr;
            } else if (key_length > limits.key) {
                key_ref  = co_await write_overflow(t, {cell.key, key_length});
                cell.key = reinterpret_cast<const U8*>(&key_ref);
            }
            if (value_length > limits.value) {
                value_ref  = co_await write_overflow(t, value);
                cell.value = reinterpret_cast<const U8*>(&value_ref);
            }
        }
        co_await insert_cell(t, place.path, at.leaf, at.idx, cell, true);
        if (!at.found) {
            (co_await update_header(t))->size++;
        }
    }

    template<BTree BT>
    coroutine::Task<void> insert_impl(BT& t, BTreeKeyType<BT> key, TArrayView<const U8, U16> value) {
        Place place;
        co_await locate_impl(t, key, place);
        co_await insert_at_impl(t, place, key, value);
    }

    template<BTree BT>
    coroutine::Task<bool> update_impl(BT& t, BTreeKeyType<BT> key, TArrayView<const U8, U16> value) {
        ZoneScopedN("btree::update");
        Position at = co_await find_key(t, key);
        if (at.found) {
            co_await overwrite_value(t, at.leaf, at.idx, value);
        }
        co_return at.found;
    }

    // ========================================================================
    // remove
    // ========================================================================
    // Moves one entry between two siblings, from `left` to `right` or back. The separator changes
    // and may be longer, so its node, which `path` leads to, can split.
    template<BTree BT>
    coroutine::Task<void> move_between_siblings(
        BT& t, Path& path, NodeRef parent_ref, CountType separator_idx, NodeRef left_ref, NodeRef right_ref, bool from_left, bool is_leaf
    ) {
        auto  kp          = key_policy(t);
        auto  vp          = value_policy(t);
        U32   ns          = node_size(t);
        Node* left        = co_await update_node(t, left_ref);
        Node* right       = co_await update_node(t, right_ref);
        auto  parent_page = internal_page(co_await update_node(t, parent_ref), ns, kp, vp);

        OwnedKey separator;
        if (is_leaf) {
            auto left_page  = leaf_page(left, ns, kp, vp);
            auto right_page = leaf_page(right, ns, kp, vp);
            if (from_left) {
                CountType last = static_cast<CountType>(left_page.count - 1);
                insert(right_page, 0, cell_at(left_page, last));
                remove(left_page, last);
            } else {
                insert(left_page, left_page.count, cell_at(right_page, 0));
                remove(right_page, 0);
            }
            separator          = co_await make_separator(t, right);
            Cell old_separator = cell_at(parent_page, separator_idx);
            if (has_overflow_key(parent_page, old_separator)) {
                co_await free_overflow(t, os::memory_cast<NodeRef>(old_separator.key));
            }
        } else {
            auto     left_page  = internal_page(left, ns, kp, vp);
            auto     right_page = internal_page(right, ns, kp, vp);
            OwnedKey lowered    = copy_key(parent_page, cell_at(parent_page, separator_idx));
            NodeRef  child      = child_at(right_page, 0);
            if (from_left) {
                CountType last = static_cast<CountType>(left_page.count - 1);
                separator      = copy_key(left_page, cell_at(left_page, last));
                insert(right_page, 0, internal_cell(lowered, child));
                *first_child_ptr(right_page) = child_at(left_page, left_page.count);
                remove(left_page, last);
            } else {
                separator = copy_key(right_page, cell_at(right_page, 0));
                insert(left_page, left_page.count, internal_cell(lowered, child));
                *first_child_ptr(right_page) = child_at(right_page, 1);
                remove(right_page, 0);
            }
        }
        assert_sorted(left, ns, kp, vp, is_leaf);
        assert_sorted(right, ns, kp, vp, is_leaf);

        remove(parent_page, separator_idx);
        co_await insert_cell(t, path, parent_ref, separator_idx, internal_cell(separator, right_ref), false);
    }

    // Moves the entries of `right` to `left` and deletes it. False when they do not fit.
    template<BTree BT>
    coroutine::Task<bool> merge_siblings(BT& t, NodeRef parent_ref, CountType separator_idx, NodeRef left_ref, NodeRef right_ref, bool is_leaf) {
        auto  kp          = key_policy(t);
        auto  vp          = value_policy(t);
        U32   ns          = node_size(t);
        Node* left        = co_await update_node(t, left_ref);
        Node* right       = co_await update_node(t, right_ref);
        auto  parent_page = internal_page(co_await update_node(t, parent_ref), ns, kp, vp);
        Cell  separator   = cell_at(parent_page, separator_idx);
        bool  merged      = with_page(left, ns, kp, vp, is_leaf, [&](auto left_page) {
            return used_bytes(left_page) + with_page(right, ns, kp, vp, is_leaf, [](auto page) { return used_bytes(page); })
                     + (is_leaf ? 0 : cell_bytes(parent_page, separator))
                <= capacity_bytes(left_page);
        });
        if (!merged) {
            co_return false;
        }

        if (is_leaf) {
            append_suffix(leaf_page(left, ns, kp, vp), leaf_page(right, ns, kp, vp), 0);
            if (has_overflow_key(parent_page, separator)) {
                co_await free_overflow(t, os::memory_cast<NodeRef>(separator.key));
            }
        } else {
            auto    left_page  = internal_page(left, ns, kp, vp);
            auto    right_page = internal_page(right, ns, kp, vp);
            NodeRef child      = child_at(right_page, 0);
            separator.value    = reinterpret_cast<const U8*>(&child);
            insert(left_page, left_page.count, separator);
            append_suffix(left_page, right_page, 0);
        }
        assert_sorted(left, ns, kp, vp, is_leaf);

        left->next = right->next;
        if (left->next != 0) {
            (co_await update_node(t, left->next))->prev = left_ref;
        }
        remove(parent_page, separator_idx);
        co_await delete_node(t, right_ref);
        co_return true;
    }

    // Refills the node `ref`, which `path` leads to, from a sibling or merges it with one. A merge
    // takes an entry from the parent, which is refilled in turn.
    // @note a node stays underfull when a sibling has nothing to spare and the two do not fit in one,
    // which needs a long separator and never leaves a node empty
    template<BTree BT>
    coroutine::Task<void> rebalance(BT& t, Path& path, NodeRef ref) {
        auto kp = key_policy(t);
        auto vp = value_policy(t);
        U32  ns = node_size(t);

        auto is_node_underfull = [&](const Node* node, bool is_leaf) {
            return node->key_count == 0 || with_page(node, ns, kp, vp, is_leaf, [](auto page) { return is_underfull(page); });
        };
        bool is_leaf = true;
        while (true) {
            const Node* node = co_await read_node(t, ref);
            if (!is_node_underfull(node, is_leaf)) {
                co_return;
            }
            if (path.length == 0) {
                if (!is_leaf && node->key_count == 0) {
                    NodeRef child = internal_child(node, ns, kp, vp, 0);
                    Header& h     = *(co_await update_header(t));
                    h.root        = child;
                    h.depth--;
                    co_await delete_node(t, ref);
                }
                co_return;
            }

            PathItem  parent_item = pop(path);
            NodeRef   parent_ref  = parent_item.node;
            CountType idx         = parent_item.child_idx;
            auto      parent_page = internal_page(co_await read_node(t, parent_ref), ns, kp, vp);
            NodeRef   left_ref    = idx > 0 ? child_at(parent_page, static_cast<CountType>(idx - 1)) : 0;
            NodeRef   right_ref   = idx < parent_page.count ? child_at(parent_page, static_cast<CountType>(idx + 1)) : 0;
            CountType left_sep    = static_cast<CountType>(idx - 1);
            assert_true_always(left_ref != 0 || right_ref != 0, "a node must have a sibling");

            // @note one large entry can fill half a node, and must not be taken
            const NodeRef siblings[] = {left_ref, right_ref};
            for (NodeRef sibling_ref : siblings) {
                if (sibling_ref == 0) {
                    continue;
                }
                const Node* sibling = co_await read_node(t, sibling_ref);
                if (sibling->key_count < 2 || is_node_underfull(sibling, is_leaf)) {
                    continue;
                }
                if (sibling_ref == left_ref) {
                    co_await move_between_siblings(t, path, parent_ref, left_sep, left_ref, ref, true, is_leaf);
                } else {
                    co_await move_between_siblings(t, path, parent_ref, idx, ref, right_ref, false, is_leaf);
                }
                co_return;
            }

            bool merged = left_ref != 0 && co_await merge_siblings(t, parent_ref, left_sep, left_ref, ref, is_leaf);
            merged      = merged || (right_ref != 0 && co_await merge_siblings(t, parent_ref, idx, ref, right_ref, is_leaf));
            if (!merged) {
                assert_true_always(node->key_count > 0, "an empty node was not refilled");
                co_return;
            }
            ref     = parent_ref;
            is_leaf = false;
        }
    }

    template<BTree BT>
    coroutine::Task<bool> remove_impl(BT& t, BTreeKeyType<BT> key) {
        ZoneScopedN("btree::remove");
        Path     path;
        Position at = co_await find_key(t, key, &path);
        if (!at.found) {
            co_return false;
        }
        auto page = leaf_page(co_await update_node(t, at.leaf), node_size(t), key_policy(t), value_policy(t));
        co_await free_cell(t, page, cell_at(page, at.idx));
        remove(page, at.idx);
        co_await rebalance(t, path, at.leaf);
        (co_await update_header(t))->size--;
        co_return true;
    }

    template<BTree BT>
    coroutine::Task<void> truncate_impl(BT& t) {
        auto kp = key_policy(t);
        auto vp = value_policy(t);
        U32  ns = node_size(t);

        Header  old   = *(co_await read_header(t));
        NodeRef first = old.root;
        for (U64 depth = 0; depth <= old.depth; depth++) {
            bool    is_leaf    = depth == old.depth;
            NodeRef next_first = is_leaf ? 0 : internal_child(co_await read_node(t, first), ns, kp, vp, 0);
            for (NodeRef ref = first; ref != 0;) {
                Node* node = co_await update_node(t, ref);
                for (CountType i = 0; i < node->key_count; i++) {
                    if (is_leaf) {
                        auto page = leaf_page(node, ns, kp, vp);
                        co_await free_cell(t, page, cell_at(page, i));
                    } else {
                        auto page = internal_page(node, ns, kp, vp);
                        co_await free_cell(t, page, cell_at(page, i));
                    }
                }
                NodeRef next = node->next;
                co_await delete_node(t, ref);
                ref = next;
            }
            first = next_first;
        }

        NodeRef root                 = co_await create_leaf(t);
        *(co_await update_header(t)) = Header{.depth = 0, .size = 0, .root = root, .leaves = root};
    }

    // ========================================================================
    // iteration
    // ========================================================================
    template<BTree BT>
    using IteratorOf = IteratorImpl<BTreeKP<BT>, BTreeVP<BT>>;

    template<KeyPolicy KP, ValuePolicy VP>
    void reset(IteratorImpl<KP, VP>& it) noexcept {
        it.leaf_buf       = {};
        it.overflow_key   = {};
        it.overflow_value = {};
        it.leaf           = nullptr;
        it.ref            = 0;
        it.idx            = 0;
    }

    template<BTree BT>
    coroutine::Task<void> load_overflow(BT& t, IteratorOf<BT>& it) {
        auto page = leaf_page(it.leaf, it.node_size, it.kp, it.vp);
        Cell cell = cell_at(page, it.idx);
        if (has_overflow_key(page, cell)) {
            it.overflow_key = UniquePtr<U8>{os::allocate(cell.key_length), cell.key_length};
            co_await read_overflow(t, os::memory_cast<NodeRef>(cell.key), it.overflow_key.ptr, cell.key_length);
        }
        if (has_overflow_value(page, cell)) {
            it.overflow_value = UniquePtr<U8>{os::allocate(cell.value_length), cell.value_length};
            co_await read_overflow(t, os::memory_cast<NodeRef>(cell.value), it.overflow_value.ptr, cell.value_length);
        }
    }

    // false when the entry is in overflow pages, which load_overflow() has to read next
    template<KeyPolicy KP, ValuePolicy VP>
    [[nodiscard]] bool set_position(IteratorImpl<KP, VP>& it, CountType idx) noexcept {
        it.idx            = idx;
        it.overflow_key   = {};
        it.overflow_value = {};
        auto page         = leaf_page(it.leaf, it.node_size, it.kp, it.vp);
        Cell cell         = cell_at(page, idx);
        return !has_overflow_key(page, cell) && !has_overflow_value(page, cell);
    }

    // @profile only a tree that can change needs its leaf copied
    template<BTree BT>
    void enter_leaf(BT& t, IteratorOf<BT>& it, NodeRef ref, const Node* node) {
        it.ref       = ref;
        it.node_size = node_size(t);
        it.kp        = key_policy(t);
        it.vp        = value_policy(t);
        it.leaf      = node;
        if (has_immutable_nodes(t)) {
            return;
        }
        if (it.leaf_buf.ptr == nullptr) {
            it.leaf_buf = UniquePtr<U8>{os::allocate(it.node_size), it.node_size};
        }
        os::memory_copy(it.leaf_buf.ptr, node, it.node_size);
        it.leaf = reinterpret_cast<const Node*>(it.leaf_buf.ptr);
    }

    // moves to the first entry of the leaf `ref`, or to the end when there is none
    template<BTree BT>
    coroutine::Task<void> enter_leaf_start(BT& t, IteratorOf<BT>& it, NodeRef ref) {
        const Node* node = ref == 0 ? nullptr : co_await read_node(t, ref);
        if (node == nullptr || node->key_count == 0) {
            reset(it);
            co_return;
        }
        enter_leaf(t, it, ref, node);
        if (!set_position(it, 0)) {
            co_await load_overflow(t, it);
        }
    }

    template<BTree BT>
    coroutine::Task<void> enter_leaf_end(BT& t, IteratorOf<BT>& it, NodeRef ref) {
        const Node* node = ref == 0 ? nullptr : co_await read_node(t, ref);
        if (node == nullptr || node->key_count == 0) {
            reset(it);
            co_return;
        }
        enter_leaf(t, it, ref, node);
        if (!set_position(it, static_cast<CountType>(it.leaf->key_count - 1))) {
            co_await load_overflow(t, it);
        }
    }

    // Opens no transaction: one must be active when the tree is paged.
    template<BTree BT>
    coroutine::Task<void> next_iterator_inplace(BT& t, IteratorOf<BT>& it) {
        assert_true(it.leaf != nullptr, "cannot advance past end");
        if (it.idx + 1 < it.leaf->key_count) {
            if (!set_position(it, static_cast<CountType>(it.idx + 1))) {
                co_await load_overflow(t, it);
            }
        } else {
            co_await enter_leaf_start(t, it, it.leaf->next);
        }
    }

    // moves one entry back, and from the first one to the end
    template<BTree BT>
    coroutine::Task<void> prev_iterator_inplace(BT& t, IteratorOf<BT>& it) {
        assert_true(it.leaf != nullptr, "cannot advance past end");
        if (it.idx > 0) {
            if (!set_position(it, static_cast<CountType>(it.idx - 1))) {
                co_await load_overflow(t, it);
            }
        } else {
            co_await enter_leaf_end(t, it, it.leaf->prev);
        }
    }

    // the first or the last leaf
    template<BTree BT>
    coroutine::Task<NodeRef> find_edge_leaf(BT& t, bool last) {
        Header  h   = *(co_await read_header(t));
        NodeRef ref = h.root;
        for (U64 depth = 0; depth < h.depth; depth++) {
            auto page = internal_page(co_await read_node(t, ref), node_size(t), key_policy(t), value_policy(t));
            ref       = child_at(page, last ? page.count : CountType(0));
        }
        co_return ref;
    }

    template<BTree BT>
    coroutine::Task<IteratorOf<BT>> begin_iterator_impl(BT& t) {
        IteratorOf<BT> it{};
        co_await enter_leaf_start(t, it, co_await find_edge_leaf(t, false));
        co_return move(it);
    }

    template<BTree BT>
    coroutine::Task<IteratorOf<BT>> rbegin_iterator_impl(BT& t) {
        IteratorOf<BT> it{};
        co_await enter_leaf_end(t, it, co_await find_edge_leaf(t, true));
        co_return move(it);
    }

    template<SearchStrategy Strategy, BTree BT>
    coroutine::Task<IteratorOf<BT>> search_iterator_impl(BT& t, BTreeKeyType<BT> key) {
        using Policy = BinarySearchPolicy;
        // @note a varlen comparator may rank many keys equal to the search key (a prefix), and the
        // first of them can be left of an equal separator, as the last key before it always is
        constexpr bool   has_prefixes = !BTreeKP<BT>::is_fixed_size;
        constexpr bool   descend_left = Strategy == SearchStrategy::LastLess || (Strategy == SearchStrategy::FirstGreaterEqual && has_prefixes);
        constexpr bool   after_equal  = Strategy == SearchStrategy::FirstGreater || Strategy == SearchStrategy::LastLessEqual;
        constexpr bool   is_last      = Strategy == SearchStrategy::LastLess || Strategy == SearchStrategy::LastLessEqual;
        constexpr Policy descent      = descend_left ? Policy::GreaterEqual : Policy::Greater;
        constexpr Policy in_leaf      = after_equal ? Policy::Greater : Policy::GreaterEqual;

        IteratorOf<BT> it{};
        NodeRef        ref = 0;
        CountType      idx = 0;
        if constexpr (Strategy == SearchStrategy::RequireEquality) {
            Position at = co_await find_key(t, key);
            if (!at.found) {
                co_return move(it);
            }
            ref = at.leaf;
            idx = at.idx;
        } else {
            ref = co_await find_leaf<descent>(t, key);
            idx = co_await find_in_leaf<in_leaf>(t, ref, key);
        }
        const Node* node = co_await read_node(t, ref);
        if (is_last && idx == 0) {
            co_await enter_leaf_end(t, it, node->prev);
        } else if (!is_last && idx == node->key_count) {
            co_await enter_leaf_start(t, it, node->next);
        } else {
            enter_leaf(t, it, ref, node);
            if (!set_position(it, static_cast<CountType>(is_last ? idx - 1 : idx))) {
                co_await load_overflow(t, it);
            }
        }
        co_return move(it);
    }

    template<KeyPolicy KP, ValuePolicy VP>
    typename KP::key_type iterator_key(const IteratorImpl<KP, VP>& it) noexcept {
        Cell cell = cell_at(leaf_page(it.leaf, it.node_size, it.kp, it.vp), it.idx);
        return read_key(it.kp, it.overflow_key.ptr ? it.overflow_key.ptr : cell.key, cell.key_length);
    }

    template<KeyPolicy KP, ValuePolicy VP>
    TArrayView<const U8, U16> iterator_value(const IteratorImpl<KP, VP>& it) noexcept {
        Cell cell = cell_at(leaf_page(it.leaf, it.node_size, it.kp, it.vp), it.idx);
        return {it.overflow_value.ptr ? it.overflow_value.ptr : cell.value, cell.value_length};
    }
}
