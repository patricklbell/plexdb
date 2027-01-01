module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

export module plexdb.btree.algorithm;

export import plexdb.btree.in_memory.detail;
export import plexdb.btree.paged.detail;

import plexdb.base;
import plexdb.os;
import plexdb.arena;
import plexdb.coroutine;

import plexdb.btree.constraint;
import plexdb.btree.policy;
import plexdb.btree.types;
import plexdb.btree.node;
import plexdb.btree.slots;
import plexdb.btree.iterator;

export namespace plexdb::btree {
    // @note occupancy policy (fullness/underflow/split-point) lives here, not in
    // btree.node — node/page code has no notion of the tree's order
    template<KeyPolicy KP, ValuePolicy VP>
    bool is_leaf_full(const Node* node, U32 node_size, KP kp, VP vp, U16 next_key_bytes, U16 next_val_bytes) noexcept {
        auto page = leaf_page(node, node_size, kp, vp);
        if constexpr (KP::is_fixed_size && VP::is_fixed_size) {
            return page.count >= page.capacity;
        } else {
            return free_bytes(page) < entry_bytes(next_key_bytes, next_val_bytes);
        }
    }

    template<KeyPolicy KP>
    bool is_internal_full(const Node* node, U32 node_size, KP kp, U16 next_key_bytes) noexcept {
        auto page = internal_page(node, node_size, kp);
        if constexpr (KP::is_fixed_size) {
            return page.count >= page.capacity;
        } else {
            return free_bytes(page) < entry_bytes(next_key_bytes, sizeof(NodeRef));
        }
    }

    template<KeyPolicy KP, ValuePolicy VP>
    bool is_underfull_leaf(const Node* node, U32 ns, KP kp, VP vp) noexcept {
        auto page = leaf_page(node, ns, kp, vp);
        return static_cast<U32>(used_bytes(page)) * 2 < capacity_bytes(page);
    }

    // @note fixed-size keys make every entry the same width, so two nodes each
    // below half of a shared integer capacity always sum with one separator to
    // at most that capacity (classic B-tree occupancy proof); varlen separators
    // aren't uniform width, so the threshold must reserve max_key_bytes (see
    // Header::max_key_bytes) worth of headroom for the merge's pulled-down
    // separator instead of relying on that proof
    template<KeyPolicy KP>
    bool is_underfull_internal(const Node* node, U32 ns, KP kp, U16 max_key_bytes) noexcept {
        auto page = internal_page(node, ns, kp);
        if (page.count == 0) {
            return true;
        }
        if constexpr (KP::is_fixed_size) {
            return static_cast<U32>(used_bytes(page)) * 2 < capacity_bytes(page);
        } else {
            U32 reserve   = entry_bytes(max_key_bytes, sizeof(NodeRef));
            U32 cap       = capacity_bytes(page);
            U32 threshold = max(cap, reserve) - reserve;
            return static_cast<U32>(used_bytes(page)) * 2 < threshold;
        }
    }

    // @note m follows the reference course's m = ceil((n+1)/2), but taken over
    // n keys rather than n+1 since this implementation splits eagerly on
    // descent (CLRS's strategy) rather than via the course's lazy virtual
    // overflow node
    template<KeyPolicy KP, ValuePolicy VP>
    CountType split_index_leaf(const Node* node, U32 node_size, KP kp, VP vp) noexcept {
        assert_true(node->key_count > 0, "split_index_leaf: cannot split an empty leaf");
        if constexpr (KP::is_fixed_size && VP::is_fixed_size) {
            return static_cast<CountType>((node->key_count + 1) / 2);
        } else {
            auto page = leaf_page(node, node_size, kp, vp);
            return max(min(balanced_split(page), static_cast<CountType>(page.count - 1)), CountType(1));
        }
    }

    template<KeyPolicy KP>
    CountType split_index_internal(const Node* node, U32 node_size, KP kp) noexcept {
        assert_true(node->key_count > 0, "split_index_internal: cannot split an empty internal node");
        if constexpr (KP::is_fixed_size) {
            return static_cast<CountType>((node->key_count + 1) / 2);
        } else {
            auto page = internal_page(node, node_size, kp);
            // @note the last key of the first half moves up as the separator, so each half keeps a key only
            // when 2 <= index < count
            assert_true(page.count >= 3, "split_index_internal: an internal node needs 3 keys to split");
            return min(max(balanced_split(page), CountType(2)), static_cast<CountType>(page.count - 1));
        }
    }

    // @note compiled out unless PLEXDB_DEBUG
    template<KeyPolicy KP, ValuePolicy VP>
    void assert_sorted_leaf(const Node* node, U32 ns, KP kp, VP vp) noexcept {
        if constexpr (k_debug) {
            for (CountType i = 1; i < node->key_count; i++) {
                auto ab = leaf_get_key_bytes(node, ns, kp, vp, static_cast<CountType>(i - 1));
                auto bb = leaf_get_key_bytes(node, ns, kp, vp, i);
                auto a  = read_key(kp, ab.ptr, ab.length);
                auto b  = read_key(kp, bb.ptr, bb.length);
                assert_true(compare_key(kp, a, b) == Ordering::Less, "leaf keys must be strictly increasing");
            }
        }
    }

    template<KeyPolicy KP>
    void assert_sorted_internal(const Node* node, U32 ns, KP kp) noexcept {
        if constexpr (k_debug) {
            for (CountType i = 1; i < node->key_count; i++) {
                auto a = internal_get_key(node, ns, kp, static_cast<CountType>(i - 1));
                auto b = internal_get_key(node, ns, kp, i);
                assert_true(compare_key(kp, a, b) == Ordering::Less, "internal separator keys must be strictly increasing");
            }
        }
    }

    template<KeyPolicy KP, ValuePolicy VP>
    void transfer_from_left(Node* parent, Node* left, Node* node, CountType node_idx, U32 ns, KP kp, VP vp, bool is_leaf) noexcept {
        assert_true(node_idx >= 1, "transfer_from_left requires a left sibling to exist");
        CountType pre_parent_count = parent->key_count;

        if (is_leaf) {
            auto      left_page = leaf_page(left, ns, kp, vp);
            auto      node_page = leaf_page(node, ns, kp, vp);
            CountType ll        = static_cast<CountType>(left->key_count - 1);
            auto      lk        = key_at(left_page, ll);
            auto      lv        = value_at(left_page, ll);
            insert(node_page, 0, lk, lv);
            node->key_count = node_page.count;
            internal_set_sep(parent, ns, kp, static_cast<CountType>(node_idx - 1), lk);
            remove(left_page, ll);
            left->key_count = left_page.count;
        } else {
            if constexpr (KP::is_fixed_size) {
                using KT          = typename KP::key_type;
                constexpr auto ks = KP::key_stride;
                assert_true_always(node->key_count < max_keys_internal(ns, ks), "the internal node has no room for the key");
                os::memory_shift_up(keys<KT>(node));
                node->key_count++;
                os::memory_shift_up(children(node, ns, ks));
                children(node, ns, ks)[0]      = children(left, ns, ks)[left->key_count];
                keys<KT>(node)[0]              = keys<KT>(parent)[node_idx - 1];
                keys<KT>(parent)[node_idx - 1] = keys<KT>(left)[left->key_count - 1];
                left->key_count--;
            } else {
                CountType ll  = static_cast<CountType>(left->key_count - 1);
                CountType sep = static_cast<CountType>(node_idx - 1);
                internal_insert_entry(node, ns, kp, 0, internal_get_key_bytes(parent, ns, kp, sep), internal_child(node, ns, kp, 0));
                internal_set_first_child(node, ns, kp, internal_child(left, ns, kp, left->key_count));
                internal_set_sep(parent, ns, kp, sep, internal_get_key_bytes(left, ns, kp, ll));
                internal_truncate(left, ns, kp, ll);
            }
        }

        assert_true(parent->key_count == pre_parent_count, "transfer must not change the parent's key count");
        if (is_leaf) {
            assert_sorted_leaf(node, ns, kp, vp);
            assert_sorted_leaf(left, ns, kp, vp);
        } else {
            assert_sorted_internal(node, ns, kp);
            assert_sorted_internal(left, ns, kp);
        }
        assert_sorted_internal(parent, ns, kp);
    }

    template<KeyPolicy KP, ValuePolicy VP>
    void transfer_from_right(Node* parent, Node* right, Node* node, CountType node_idx, U32 ns, KP kp, VP vp, bool is_leaf) noexcept {
        assert_true(node_idx < parent->key_count, "transfer_from_right requires a right sibling to exist");
        CountType pre_parent_count = parent->key_count;

        if (is_leaf) {
            auto right_page = leaf_page(right, ns, kp, vp);
            auto node_page  = leaf_page(node, ns, kp, vp);
            auto rk         = key_at(right_page, 0);
            auto rv         = value_at(right_page, 0);
            insert(node_page, node_page.count, rk, rv);
            node->key_count = node_page.count;
            remove(right_page, 0);
            right->key_count = right_page.count;
            auto new_sep     = key_at(right_page, 0);
            internal_set_sep(parent, ns, kp, node_idx, new_sep);
        } else {
            if constexpr (KP::is_fixed_size) {
                using KT          = typename KP::key_type;
                constexpr auto ks = KP::key_stride;
                assert_true_always(node->key_count < max_keys_internal(ns, ks), "the internal node has no room for the key");
                node->key_count++;
                children(node, ns, ks)[node->key_count] = children(right, ns, ks)[0];
                keys<KT>(node)[node->key_count - 1]     = keys<KT>(parent)[node_idx];
                keys<KT>(parent)[node_idx]              = keys<KT>(right)[0];
                os::memory_shift_down(view_shift_up(children(right, ns, ks)));
                os::memory_shift_down(view_shift_up(keys<KT>(right)));
                right->key_count--;
            } else {
                auto right_page = internal_page(right, ns, kp);
                internal_insert_entry(node, ns, kp, node->key_count, internal_get_key_bytes(parent, ns, kp, node_idx), internal_child(right, ns, kp, 0));
                internal_set_sep(parent, ns, kp, node_idx, key_at(right_page, 0));
                internal_set_first_child(right, ns, kp, internal_child(right, ns, kp, 1));
                remove(right_page, 0);
                right->key_count = right_page.count;
            }
        }

        assert_true(parent->key_count == pre_parent_count, "transfer must not change the parent's key count");
        if (is_leaf) {
            assert_sorted_leaf(node, ns, kp, vp);
            assert_sorted_leaf(right, ns, kp, vp);
        } else {
            assert_sorted_internal(node, ns, kp);
            assert_sorted_internal(right, ns, kp);
        }
        assert_sorted_internal(parent, ns, kp);
    }

    template<BTree BT, KeyPolicy KP, ValuePolicy VP>
    coroutine::Task<void> merge(BT& t, NodeRef a_ref, Node* a, Node* b, Node* parent, CountType a_idx, U32 ns, KP kp, VP vp, bool is_leaf) {
        assert_true(a_idx < parent->key_count, "merge requires a valid separator between a and b");
        CountType pre_parent_count = parent->key_count;

        a->next = b->next;
        if (a->next != 0) {
            (co_await update_node(t, a->next))->prev = a_ref;
        }

        if constexpr (KP::is_fixed_size && VP::is_fixed_size) {
            using KT          = typename KP::key_type;
            constexpr auto ks = KP::key_stride;
            constexpr auto vs = VP::value_stride;

            // @note merging internal nodes also pulls the separator down
            U32 merged_count = static_cast<U32>(a->key_count) + b->key_count + !is_leaf;
            U32 capacity     = is_leaf ? max_keys_leaf(ns, ks, vs) : max_keys_internal(ns, ks);
            assert_true_always(merged_count <= capacity, "the merged entries do not fit in one node");
            if (!is_leaf) {
                a->key_count++;
                keys<KT>(a)[a->key_count - 1] = keys<KT>(parent)[a_idx];
                os::memory_copy<false>(view_shift_up(children(a, ns, ks), a->key_count), children(b, ns, ks));
            } else {
                os::memory_copy<false>(view_shift_up(values(a, ns, ks, vs), a->key_count), values(b, ns, ks, vs));
            }
            os::memory_copy<false>(view_shift_up(keys<KT>(a), a->key_count), keys<KT>(b));
            a->key_count += b->key_count;
            CountType b_idx = static_cast<CountType>(a_idx + 1);
            os::memory_shift_down(view_shift_up(keys<KT>(parent), b_idx));
            os::memory_shift_down(view_shift_up(children(parent, ns, ks), static_cast<CountType>(b_idx + 1)));
            parent->key_count--;
        } else {
            auto parent_page = internal_page(parent, ns, kp);
            if (!is_leaf) {
                internal_insert_entry(a, ns, kp, a->key_count, key_at(parent_page, a_idx), internal_child(b, ns, kp, 0));
                for (CountType i = 0; i < b->key_count; i++) {
                    internal_insert_entry(a, ns, kp, a->key_count, internal_get_key_bytes(b, ns, kp, i), internal_child(b, ns, kp, static_cast<CountType>(i + 1)));
                }
            } else {
                auto a_page = leaf_page(a, ns, kp, vp);
                auto b_page = leaf_page(b, ns, kp, vp);
                for (CountType i = 0; i < b->key_count; i++) {
                    insert(a_page, a_page.count, key_at(b_page, i), value_at(b_page, i));
                }
                a->key_count = a_page.count;
            }
            remove(parent_page, a_idx);
            parent->key_count = parent_page.count;
        }

        assert_true(parent->key_count == pre_parent_count - 1, "merge must remove exactly one entry from the parent");
        if (is_leaf) {
            assert_sorted_leaf(a, ns, kp, vp);
        } else {
            assert_sorted_internal(a, ns, kp);
        }
        assert_sorted_internal(parent, ns, kp);
    }

    template<BTree BT>
    coroutine::Task<void> insert_child_to_right(BT& t, U32 ns, Node* parent, CountType idx, TArrayView<const U8, U16> key_bytes, NodeRef child_ref, Node* child) {
        auto kp = key_policy(t);
        internal_insert_entry(parent, ns, kp, idx, key_bytes, child_ref);
        NodeRef prev_ref = internal_child(parent, ns, kp, idx);
        Node*   prev     = co_await update_node(t, prev_ref);
        child->next      = prev->next;
        child->prev      = prev_ref;
        prev->next       = child_ref;

        if (child->next != 0) {
            (co_await update_node(t, child->next))->prev = child_ref;
        }
    }

    template<BTree BT, KeyPolicy KP, ValuePolicy VP>
    coroutine::Task<void> split_child(BT& t, U32 ns, KP kp, VP vp, Node* parent, CountType child_idx, bool is_child_leaf) {
        ZoneScopedN("btree::split");

        NodeRef   left_ref  = internal_child(parent, ns, kp, child_idx);
        Node*     left      = co_await update_node(t, left_ref);
        CountType pre_count = left->key_count;

        NodeRef right_ref;
        if (is_child_leaf) {
            right_ref = co_await create_leaf(t);
        } else {
            right_ref = co_await create_internal(t);
        }
        Node* right = co_await update_node(t, right_ref);

        // @note the separator is copied to the parent before the left half drops it
        CountType left_count;
        if (is_child_leaf) {
            left_count = split_index_leaf(left, ns, kp, vp);
            leaf_copy_suffix(left, right, ns, kp, vp, left_count);
            co_await insert_child_to_right(t, ns, parent, child_idx, leaf_get_key_bytes(right, ns, kp, vp, 0), right_ref, right);
            leaf_truncate(left, ns, kp, vp, left_count);
            assert_true(static_cast<CountType>(left->key_count + right->key_count) == pre_count, "split_child: leaf split must preserve the total key count");
            assert_sorted_leaf(left, ns, kp, vp);
            assert_sorted_leaf(right, ns, kp, vp);
        } else {
            CountType first_right = split_index_internal(left, ns, kp);
            left_count            = static_cast<CountType>(first_right - 1);
            internal_copy_suffix(left, right, ns, kp, first_right);
            co_await insert_child_to_right(t, ns, parent, child_idx, internal_get_key_bytes(left, ns, kp, left_count), right_ref, right);
            internal_truncate(left, ns, kp, left_count);
            assert_true(static_cast<CountType>(left->key_count + right->key_count + 1) == pre_count, "split_child: internal split must preserve the total key count (separator extracted)");
            assert_sorted_internal(left, ns, kp);
            assert_sorted_internal(right, ns, kp);
        }
        assert_true(left->key_count >= 1, "split_child: left half has no keys");
        assert_true(right->key_count >= 1, "split_child: right half has no keys");
    }

    // Walks to the leaf for `key` and splits each node on the way that has no room for one more
    // entry: `key` with a value of `value_bytes` in the leaf, the tree's longest key elsewhere.
    template<BTree BT>
    coroutine::Task<NodeRef> split_path(BT& t, BTreeKeyType<BT> key, U16 value_bytes) {
        auto kp        = key_policy(t);
        auto vp        = value_policy(t);
        U32  ns        = node_size(t);
        U16  key_bytes = stored_key_size(kp, key);

        const auto& h             = *(co_await read_header(t));
        U16         max_key_bytes = max(h.max_key_bytes, key_bytes);
        auto        is_full       = [&](const Node* n, bool is_leaf) {
            return is_leaf ? is_leaf_full(n, ns, kp, vp, key_bytes, value_bytes) : is_internal_full(n, ns, kp, max_key_bytes);
        };

        const Node* root = co_await read_node(t, h.root);
        if (is_full(root, h.depth == 0)) {
            NodeRef new_root_ref = co_await create_internal(t);
            Node*   new_root     = co_await update_node(t, new_root_ref);
            internal_set_first_child(new_root, ns, kp, h.root);
            co_await split_child(t, ns, kp, vp, new_root, 0, h.depth == 0);
            auto& hw = *(co_await update_header(t));
            hw.root  = new_root_ref;
            hw.depth++;
        }

        const auto& tree  = *(co_await read_header(t));
        NodeRef     n_ref = tree.root;
        for (U64 depth = 1; depth <= tree.depth; depth++) {
            const Node* n       = co_await read_node(t, n_ref);
            CountType   idx     = internal_bsearch_gt(n, ns, kp, key);
            NodeRef     child   = internal_child(n, ns, kp, idx);
            bool        is_leaf = depth == tree.depth;
            if (is_full(co_await read_node(t, child), is_leaf)) {
                co_await split_child(t, ns, kp, vp, co_await update_node(t, n_ref), idx, is_leaf);
                n     = co_await read_node(t, n_ref);
                child = internal_child(n, ns, kp, internal_bsearch_gt(n, ns, kp, key));
            }
            n_ref = child;
        }
        co_return n_ref;
    }

    template<BTree BT>
    coroutine::Task<bool> insert_impl(BT& t, BTreeKeyType<BT> key, TArrayView<const U8, U16> value) {
        ZoneScopedN("btree::insert");
        auto kp = key_policy(t);
        auto vp = value_policy(t);
        U32  ns = node_size(t);

        U16 value_bytes = stored_value_size(vp, value);
        assert_true_always(is_entry_size_valid(ns, kp, vp, stored_key_size(kp, key), value_bytes), "the entry is too large for a node");

        Node* leaf   = co_await update_node(t, co_await split_path(t, key, value_bytes));
        bool  is_new = leaf_upsert(leaf, ns, kp, vp, leaf_bsearch_geq(leaf, ns, kp, vp, key), key, value);
        assert_sorted_leaf(leaf, ns, kp, vp);
        if (is_new) {
            auto& h = *(co_await update_header(t));
            h.size++;
            h.max_key_bytes = max(h.max_key_bytes, stored_key_size(kp, key));
        }
        co_return is_new;
    }

    template<bool Mutable>
    struct Search {
        Conditional<Mutable, Node*, const Node*> leaf         = nullptr;
        CountType                                idx          = 0;
        Conditional<Mutable, U8*, const U8*>     value        = nullptr;
        U16                                      value_length = 0;
        [[nodiscard]] constexpr explicit         operator bool() const noexcept {
            return leaf != nullptr;
        }
    };

    template<bool Mutable, BTree BT>
    coroutine::Task<Search<Mutable>> search_impl(BT& t, BTreeKeyType<BT> key) {
        ZoneScopedN("btree::search");
        auto kp = key_policy(t);
        auto vp = value_policy(t);

        const auto& h  = *(co_await read_header(t));
        U32         ns = node_size(t);

        NodeRef n_ref = h.root;
        for (CountType depth = 0; depth < h.depth; depth++) {
            const Node* n   = co_await read_node(t, n_ref);
            CountType   idx = internal_bsearch_gt(n, ns, kp, key);
            n_ref           = internal_child(n, ns, kp, idx);
        }

        if constexpr (Mutable) {
            Node*     n   = co_await update_node(t, n_ref);
            CountType idx = leaf_bsearch_geq(n, ns, kp, vp, key);
            if (leaf_key_eq(n, ns, kp, vp, idx, key)) {
                auto v = leaf_value_mut(n, ns, kp, vp, idx);
                co_return Search<true>{n, idx, v.ptr, v.length};
            }
            co_return Search<true>{};
        } else {
            const Node* n   = co_await read_node(t, n_ref);
            CountType   idx = leaf_bsearch_geq(n, ns, kp, vp, key);
            if (leaf_key_eq(n, ns, kp, vp, idx, key)) {
                auto v = leaf_value_const(n, ns, kp, vp, idx);
                co_return Search<false>{n, idx, v.ptr, v.length};
            }
            co_return Search<false>{};
        }
    }

    // Delete
    struct RemoveStackItem {
        NodeRef   node;
        CountType idx;
    };

    template<BTree BT>
    coroutine::Task<bool> remove_impl(BT& t, BTreeKeyType<BT> key) {
        ZoneScopedN("btree::remove");
        auto kp = key_policy(t);
        auto vp = value_policy(t);

        const auto& h  = *(co_await read_header(t));
        U32         ns = node_size(t);

        // @note rebalancing may replace a separator with a longer one, so when a node on the path has
        // no room for the longest, the path is split and walked again
        Stack<RemoveStackItem> stack{};
        Arena                  stack_arena{sizeof(decltype(stack)::Node) * (h.depth + 1)};
        NodeRef                node_ref = h.root;
        CountType              idx      = 0;
        for (bool has_room = false; !has_room;) {
            has_room = true;
            stack    = {};
            node_ref = h.root;
            for (U64 depth = 0; depth < h.depth; depth++) {
                const Node* node = co_await read_node(t, node_ref);
                assert_true(node->key_count >= 1, "remove_impl: internal node has key_count=0 — btree is corrupt");
                has_room = has_room && (BTreeKP<BT>::is_fixed_size || !is_internal_full(node, ns, kp, h.max_key_bytes));
                idx      = internal_bsearch_gt(node, ns, kp, key);
                push_front(stack_arena, stack, RemoveStackItem{node_ref, idx});
                node_ref = internal_child(node, ns, kp, idx);
            }
            const Node* leaf = co_await read_node(t, node_ref);
            idx              = leaf_bsearch_geq(leaf, ns, kp, vp, key);
            if (!leaf_key_eq(leaf, ns, kp, vp, idx, key)) {
                co_return false;
            }
            if (!has_room) {
                co_await split_path(t, key, 0);
            }
        }

        Node* node = co_await update_node(t, node_ref);
        leaf_remove(node, ns, kp, vp, idx);
        assert_sorted_leaf(node, ns, kp, vp);

        bool is_leaf = true;
        while (true) {
            bool underfull = is_leaf
                               ? is_underfull_leaf(node, ns, kp, vp)
                               : is_underfull_internal(node, ns, kp, h.max_key_bytes);
            if (!underfull) {
                break;
            }

            if (stack.length == 0) {
                if (node->key_count != 0 || h.depth == 0) {
                    break;
                }
                NodeRef new_root = internal_child(node, ns, kp, 0);
                co_await delete_node(t, node_ref);
                auto& hw = *(co_await update_header(t));
                hw.root  = new_root;
                hw.depth--;
                hw.size--;
                co_return true;
            }

            RemoveStackItem* item = front(stack);
            pop_front(stack);
            NodeRef&   parent_ref = item->node;
            CountType& item_idx   = item->idx;
            Node*      parent     = co_await update_node(t, parent_ref);

            NodeRef left_ref = (item_idx > 0)
                                 ? internal_child(parent, ns, kp, static_cast<CountType>(item_idx - 1))
                                 : 0;
            Node*   left     = nullptr;
            if (left_ref != 0) {
                left = co_await update_node(t, left_ref);
            }
            // @note a single oversized varlen entry can make a node byte-wise
            // "not underfull" with only one key; key_count >= 2 keeps a donor
            // transfer from emptying it
            bool left_has_spare = left && left->key_count >= 2
                               && !(is_leaf ? is_underfull_leaf(left, ns, kp, vp) : is_underfull_internal(left, ns, kp, h.max_key_bytes));
            if (left_has_spare) {
                transfer_from_left(parent, left, node, item_idx, ns, kp, vp, is_leaf);
                break;
            }

            NodeRef right_ref = (item_idx < parent->key_count)
                                  ? internal_child(parent, ns, kp, static_cast<CountType>(item_idx + 1))
                                  : 0;
            Node*   right     = nullptr;
            if (right_ref != 0) {
                right = co_await update_node(t, right_ref);
            }
            bool right_has_spare = right && right->key_count >= 2
                                && !(is_leaf ? is_underfull_leaf(right, ns, kp, vp) : is_underfull_internal(right, ns, kp, h.max_key_bytes));
            if (right_has_spare) {
                transfer_from_right(parent, right, node, item_idx, ns, kp, vp, is_leaf);
                break;
            }

            assert_true(left || right, "node must have at least one sibling.");

            if (left) {
                co_await merge(t, left_ref, left, node, parent, static_cast<CountType>(item_idx - 1), ns, kp, vp, is_leaf);
                co_await delete_node(t, node_ref);
            } else {
                co_await merge(t, node_ref, node, right, parent, item_idx, ns, kp, vp, is_leaf);
                co_await delete_node(t, right_ref);
            }

            node_ref = parent_ref;
            node     = parent;
            is_leaf  = false;
        }

        (co_await update_header(t))->size--;
        co_return true;
    }

    template<BTree BT>
    coroutine::Task<void> truncate_impl(BT& t) {
        auto& h  = *(co_await update_header(t));
        U32   ns = node_size(t);
        auto  kp = key_policy(t);

        Node* n_root = co_await update_node(t, h.root);
        if (h.depth > 0) {
            NodeRef curr_ref = internal_child(n_root, ns, kp, 0);
            for (CountType depth = 1; depth <= h.depth; depth++) {
                const Node* curr = co_await read_node(t, curr_ref);
                if (curr->prev == 0) {
                    while (curr->next != 0) {
                        NodeRef next_ref = curr->next;
                        co_await delete_node(t, curr_ref);
                        curr_ref = next_ref;
                        curr     = co_await read_node(t, curr_ref);
                    }
                    if (depth != h.depth) {
                        NodeRef right_most = internal_child(curr, ns, kp, curr->key_count);
                        co_await delete_node(t, curr_ref);
                        curr_ref = right_most;
                    } else {
                        co_await delete_node(t, curr_ref);
                    }
                } else {
                    assert_true(curr->next == 0, "first node in level must be left-most or right-most");
                    while (curr->prev != 0) {
                        NodeRef prev_ref = curr->prev;
                        co_await delete_node(t, curr_ref);
                        curr_ref = prev_ref;
                        curr     = co_await read_node(t, curr_ref);
                    }
                    if (depth != h.depth) {
                        NodeRef left_most = internal_child(curr, ns, kp, 0);
                        co_await delete_node(t, curr_ref);
                        curr_ref = left_most;
                    } else {
                        co_await delete_node(t, curr_ref);
                    }
                }
            }
        }

        NodeRef old_root_ref = h.root;
        NodeRef new_root_ref = co_await create_leaf(t);
        Node*   new_root     = co_await update_node(t, new_root_ref);
        new_root->key_count  = 0;
        new_root->prev       = 0;
        new_root->next       = 0;

        auto& hw         = *(co_await update_header(t));
        hw.root          = new_root_ref;
        hw.leaves        = new_root_ref;
        hw.size          = 0;
        hw.depth         = 0;
        hw.max_key_bytes = 0;
        co_await delete_node(t, old_root_ref);
    }

    // Iteration
    template<BTree BT>
    coroutine::Task<IteratorImpl<BTreeKP<BT>, BTreeVP<BT>>> begin_iterator_impl(BT& t) {
        using Impl    = IteratorImpl<BTreeKP<BT>, BTreeVP<BT>>;
        const auto& h = *(co_await read_header(t));
        if (h.size == 0) {
            co_return Impl{};
        }

        auto    kp    = key_policy(t);
        auto    vp    = value_policy(t);
        U32     ns    = node_size(t);
        NodeRef n_ref = h.root;
        for (CountType depth = 0; depth < h.depth; depth++) {
            const Node* n = co_await read_node(t, n_ref);
            assert_true(n->key_count > 0, "internal node must have at least one key");
            n_ref = internal_child(n, ns, kp, 0);
        }

        const Node* n = co_await read_node(t, n_ref);
        assert_true(n->key_count > 0, "leaf node must have at least one value");

        Impl it{};
        it.node_size = ns;
        it.leaf_buf  = UniquePtr<U8>{os::allocate(ns)};
        os::memory_copy(it.leaf_buf.ptr, n, ns);
        it.leaf = reinterpret_cast<const Node*>(it.leaf_buf.ptr);
        it.ref  = n_ref;
        it.idx  = 0_u16;
        it.kp   = kp;
        it.vp   = vp;
        co_return move(it);
    }

    // Advances the iterator in place; opens no transaction — caller must ensure one is
    // active if the iterator is backed by a paged btree.
    template<BTree BT>
    coroutine::Task<void> next_iterator_inplace(
        BT& t, IteratorImpl<BTreeKP<BT>, BTreeVP<BT>>& it
    ) {
        assert_true(it.leaf != nullptr, "cannot advance past end");

        if (it.idx == it.leaf->key_count - 1) {
            if (it.leaf->next != 0) {
                NodeRef     next_ref  = it.leaf->next;
                const Node* next_node = co_await read_node(t, next_ref);
                os::memory_copy(it.leaf_buf.ptr, next_node, it.node_size);
                it.leaf = reinterpret_cast<const Node*>(it.leaf_buf.ptr);
                it.ref  = next_ref;
                it.idx  = 0_u16;
            } else {
                it.leaf_buf = {};
                it.leaf     = nullptr;
                it.ref      = 0;
                it.idx      = 0;
            }
            co_return;
        }

        it.idx = static_cast<CountType>(it.idx + 1_u16);
    }

    // Moves the iterator one position backward in place. Falls off the start the same
    // way next_iterator_inplace falls off the end: leaf=nullptr, ref=0, idx=0 — so it
    // compares equal to end() and serves as the reverse-iteration sentinel.
    template<BTree BT>
    coroutine::Task<void> prev_iterator_inplace(
        BT& t, IteratorImpl<BTreeKP<BT>, BTreeVP<BT>>& it
    ) {
        assert_true(it.leaf != nullptr, "cannot advance past end");

        if (it.idx == 0) {
            if (it.leaf->prev != 0) {
                NodeRef     prev_ref  = it.leaf->prev;
                const Node* prev_node = co_await read_node(t, prev_ref);
                os::memory_copy(it.leaf_buf.ptr, prev_node, it.node_size);
                it.leaf = reinterpret_cast<const Node*>(it.leaf_buf.ptr);
                it.ref  = prev_ref;
                it.idx  = static_cast<CountType>(it.leaf->key_count - 1_u16);
            } else {
                it.leaf_buf = {};
                it.leaf     = nullptr;
                it.ref      = 0;
                it.idx      = 0;
            }
            co_return;
        }

        it.idx = static_cast<CountType>(it.idx - 1_u16);
    }

    template<BTree BT>
    coroutine::Task<IteratorImpl<BTreeKP<BT>, BTreeVP<BT>>> rbegin_iterator_impl(BT& t) {
        using Impl    = IteratorImpl<BTreeKP<BT>, BTreeVP<BT>>;
        const auto& h = *(co_await read_header(t));
        if (h.size == 0) {
            co_return Impl{};
        }

        auto    kp    = key_policy(t);
        auto    vp    = value_policy(t);
        U32     ns    = node_size(t);
        NodeRef n_ref = h.root;
        for (CountType depth = 0; depth < h.depth; depth++) {
            const Node* n = co_await read_node(t, n_ref);
            assert_true(n->key_count > 0, "internal node must have at least one key");
            n_ref = internal_child(n, ns, kp, n->key_count);
        }

        const Node* n = co_await read_node(t, n_ref);
        assert_true(n->key_count > 0, "leaf node must have at least one value");

        Impl it{};
        it.node_size = ns;
        it.leaf_buf  = UniquePtr<U8>{os::allocate(ns)};
        os::memory_copy(it.leaf_buf.ptr, n, ns);
        it.leaf = reinterpret_cast<const Node*>(it.leaf_buf.ptr);
        it.ref  = n_ref;
        it.idx  = static_cast<CountType>(n->key_count - 1_u16);
        it.kp   = kp;
        it.vp   = vp;
        co_return move(it);
    }

    template<SearchStrategy Strategy, BTree BT>
    coroutine::Task<IteratorImpl<BTreeKP<BT>, BTreeVP<BT>>> search_iterator_impl(
        BT& t, BTreeKeyType<BT> key
    ) {
        using Impl        = IteratorImpl<BTreeKP<BT>, BTreeVP<BT>>;
        const auto& h     = *(co_await read_header(t));
        auto        kp    = key_policy(t);
        auto        vp    = value_policy(t);
        U32         ns    = node_size(t);
        NodeRef     n_ref = h.root;
        // @note a comparator may rank many keys equal to the search key (a prefix), so a search for
        // the first of them, or for the last key before them, descends left of an equal separator
        constexpr bool descend_left = Strategy == SearchStrategy::FirstGreaterEqual || Strategy == SearchStrategy::LastLess;
        for (CountType depth = 0; depth < h.depth; depth++) {
            const Node* n   = co_await read_node(t, n_ref);
            CountType   idx = descend_left ? internal_bsearch_geq(n, ns, kp, key) : internal_bsearch_gt(n, ns, kp, key);
            n_ref           = internal_child(n, ns, kp, idx);
        }

        const Node* n     = co_await read_node(t, n_ref);
        auto        mk_it = [&](const Node* src, NodeRef ref, CountType i) {
            Impl it{};
            it.node_size = ns;
            it.leaf_buf  = UniquePtr<U8>{os::allocate(ns)};
            os::memory_copy(it.leaf_buf.ptr, src, ns);
            it.leaf = reinterpret_cast<const Node*>(it.leaf_buf.ptr);
            it.ref  = ref;
            it.idx  = i;
            it.kp   = kp;
            it.vp   = vp;
            return it;
        };

        if constexpr (Strategy == SearchStrategy::RequireEquality) {
            CountType idx = leaf_bsearch_geq(n, ns, kp, vp, key);
            if (leaf_key_eq(n, ns, kp, vp, idx, key)) {
                co_return mk_it(n, n_ref, idx);
            }
            co_return {};
        } else if constexpr (Strategy == SearchStrategy::FirstGreaterEqual) {
            CountType idx = leaf_bsearch_geq(n, ns, kp, vp, key);
            if (idx < n->key_count) {
                co_return mk_it(n, n_ref, idx);
            }
            if (n->next != 0) {
                NodeRef     nr = n->next;
                const Node* nn = co_await read_node(t, nr);
                co_return mk_it(nn, nr, 0_u16);
            }
            co_return {};
        } else if constexpr (Strategy == SearchStrategy::FirstGreater) {
            CountType idx = leaf_bsearch_gt(n, ns, kp, vp, key);
            if (idx < n->key_count) {
                co_return mk_it(n, n_ref, idx);
            }
            if (n->next != 0) {
                NodeRef     nr = n->next;
                const Node* nn = co_await read_node(t, nr);
                co_return mk_it(nn, nr, 0_u16);
            }
            co_return {};
        } else if constexpr (Strategy == SearchStrategy::LastLessEqual) {
            CountType idx = leaf_bsearch_leq(n, ns, kp, vp, key);
            if (idx < n->key_count) {
                co_return mk_it(n, n_ref, idx);
            }
            if (n->prev != 0) {
                NodeRef     pr = n->prev;
                const Node* pp = co_await read_node(t, pr);
                if (pp->key_count > 0) {
                    co_return mk_it(pp, pr, static_cast<CountType>(pp->key_count - CountType{1}));
                }
            }
            co_return {};
        } else if constexpr (Strategy == SearchStrategy::LastLess) {
            CountType idx = leaf_bsearch_lt(n, ns, kp, vp, key);
            if (idx < n->key_count) {
                co_return mk_it(n, n_ref, idx);
            }
            if (n->prev != 0) {
                NodeRef     pr = n->prev;
                const Node* pp = co_await read_node(t, pr);
                if (pp->key_count > 0) {
                    co_return mk_it(pp, pr, static_cast<CountType>(pp->key_count - CountType{1}));
                }
            }
            co_return {};
        }
        co_return {};
    }
}
