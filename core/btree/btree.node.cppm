export module plexdb.btree.node;

import plexdb.base;
import plexdb.os;

import plexdb.btree.types;
import plexdb.btree.policy;
import plexdb.btree.slots;

export namespace plexdb::btree {
    // the longest key and value stored in a node, longer ones go to overflow pages
    struct CellLimits {
        U16 key;
        U16 value;
    };

    // @note an entry takes at most a quarter of a node, so either half of a full node has room for
    // one more
    template<KeyPolicy KP, ValuePolicy VP>
    constexpr CellLimits cell_limits(U32 node_size, KP, VP) noexcept {
        constexpr U32 leaf_overhead     = DIRECTORY_ENTRY_BYTES;
        constexpr U32 internal_overhead = DIRECTORY_ENTRY_BYTES + sizeof(NodeRef);

        U32 leaf     = max(static_cast<U32>((node_size - sizeof(Node)) / 4), leaf_overhead) - leaf_overhead;
        U32 internal = max(static_cast<U32>((node_size - sizeof(Node) - sizeof(NodeRef)) / 4), internal_overhead) - internal_overhead;
        U32 key, value;
        if constexpr (KP::is_fixed_size) {
            key   = KP::key_stride;
            value = max(leaf, key) - key;
        } else if constexpr (VP::is_fixed_size) {
            value = VP::value_stride;
            key   = min(internal, max(leaf, value) - value);
        } else {
            value = leaf / 2;
            key   = min(internal, leaf - value);
        }
        return {.key = U16(key), .value = U16(value)};
    }

    // whether the nodes of a tree can hold its entries, or references to them, and address them with
    // 16-bit offsets
    template<KeyPolicy KP, ValuePolicy VP>
    constexpr bool is_node_size_valid(U32 node_size, KP kp, VP vp) noexcept {
        if constexpr (KP::is_fixed_size && VP::is_fixed_size) {
            return true;
        } else {
            CellLimits limits = cell_limits(node_size, kp, vp);
            return node_size - sizeof(Node) <= NumericLimits<U16>::max() && (KP::is_fixed_size || limits.key >= sizeof(NodeRef)) && (VP::is_fixed_size || limits.value >= sizeof(NodeRef));
        }
    }

    inline CountType max_keys_internal(U32 node_size, U16 key_stride) noexcept {
        assert_true(node_size >= sizeof(Node) + key_stride + 2 * sizeof(NodeRef), "enough bytes for at least one key in internal node");
        U64 count = (node_size - sizeof(Node) - sizeof(NodeRef)) / (key_stride + sizeof(NodeRef));
        return static_cast<CountType>(min(count, static_cast<U64>(NumericLimits<CountType>::max())));
    }

    inline CountType max_keys_leaf(U32 node_size, U16 key_stride, U16 value_stride) noexcept {
        assert_true(node_size >= sizeof(Node) + key_stride + value_stride, "enough bytes for at least one key in leaf node");
        U64 count = (node_size - sizeof(Node)) / (U32(key_stride) + value_stride);
        return static_cast<CountType>(min(count, static_cast<U64>(NumericLimits<CountType>::max())));
    }

    // ========================================================================
    // pages
    // ========================================================================
    inline U8* node_data(const Node* node) noexcept {
        return const_cast<U8*>(reinterpret_cast<const U8*>(node)) + sizeof(Node);
    }

    // the slotted page of a node, after `reserved_bytes` at its start
    inline SlottedPage slotted_page(const Node* node, U32 node_size, U16 reserved_bytes, CellLimits limits) noexcept {
        U32 header_bytes = static_cast<U32>(sizeof(Node)) + reserved_bytes;
        assert_true(node_size > header_bytes && node_size - header_bytes <= NumericLimits<U16>::max(), "the node size does not suit 16-bit offsets");
        return {
            .base        = node_data(node) + reserved_bytes,
            .count       = const_cast<Node*>(node)->key_count,
            .page_size   = static_cast<U16>(node_size - header_bytes),
            .key_limit   = limits.key,
            .value_limit = limits.value,
        };
    }

    template<KeyPolicy KP, ValuePolicy VP>
    auto leaf_page(const Node* node, U32 node_size, KP kp, VP vp) noexcept {
        if constexpr (KP::is_fixed_size && VP::is_fixed_size) {
            return FixedLeafSlots{
                .base         = node_data(node),
                .count        = const_cast<Node*>(node)->key_count,
                .capacity     = max_keys_leaf(node_size, KP::key_stride, VP::value_stride),
                .key_stride   = KP::key_stride,
                .value_stride = VP::value_stride,
            };
        } else {
            return slotted_page(node, node_size, 0, cell_limits(node_size, kp, vp));
        }
    }

    // An internal node with varlen keys starts with its first child. The value of each entry is the
    // child right of its key.
    template<KeyPolicy KP, ValuePolicy VP>
    auto internal_page(const Node* node, U32 node_size, KP kp, VP vp) noexcept {
        if constexpr (KP::is_fixed_size) {
            return FixedInternalSlots{
                .base       = node_data(node),
                .count      = const_cast<Node*>(node)->key_count,
                .capacity   = max_keys_internal(node_size, KP::key_stride),
                .key_stride = KP::key_stride,
            };
        } else {
            CellLimits limits = {.key = cell_limits(node_size, kp, vp).key, .value = sizeof(NodeRef)};
            return slotted_page(node, node_size, sizeof(NodeRef), limits);
        }
    }

    // calls `fn` with the page of a leaf or of an internal node
    template<KeyPolicy KP, ValuePolicy VP>
    decltype(auto) with_page(const Node* node, U32 node_size, KP kp, VP vp, bool is_leaf, auto&& fn) {
        if (is_leaf) {
            return fn(leaf_page(node, node_size, kp, vp));
        }
        return fn(internal_page(node, node_size, kp, vp));
    }

    // ========================================================================
    // children
    // ========================================================================
    inline NodeRef* first_child_ptr(const FixedInternalSlots& page) noexcept {
        return child_ptr(page, 0);
    }
    inline NodeRef* first_child_ptr(const SlottedPage& page) noexcept {
        return reinterpret_cast<NodeRef*>(page.base) - 1;
    }

    NodeRef child_at(const auto& page, CountType i) noexcept {
        return i == 0 ? *first_child_ptr(page) : os::memory_cast<NodeRef>(cell_at(page, static_cast<CountType>(i - 1)).value);
    }

    template<KeyPolicy KP, ValuePolicy VP>
    NodeRef internal_child(const Node* node, U32 node_size, KP kp, VP vp, CountType i) noexcept {
        return child_at(internal_page(node, node_size, kp, vp), i);
    }

    // ========================================================================
    // overflow
    // ========================================================================
    inline bool has_overflow_key(const SlottedPage& p, const Cell& cell) noexcept {
        return cell.key_length > p.key_limit;
    }
    inline bool has_overflow_value(const SlottedPage& p, const Cell& cell) noexcept {
        return cell.value_length > p.value_limit;
    }
    inline bool has_overflow_key(const auto&, const Cell&) noexcept {
        return false;
    }
    inline bool has_overflow_value(const auto&, const Cell&) noexcept {
        return false;
    }

    // Overflow pages are linked by Node::next and hold bytes after the node header.
    inline U32 overflow_page_bytes(U32 node_size) noexcept {
        return node_size - static_cast<U32>(sizeof(Node));
    }

    // ========================================================================
    // search
    // ========================================================================
    // the positions a binary search has left
    struct SearchRange {
        CountType lo;
        CountType hi;
    };

    inline CountType middle(SearchRange r) noexcept {
        return static_cast<CountType>(r.lo + (r.hi - r.lo) / 2);
    }

    template<BinarySearchPolicy Policy>
    void narrow(SearchRange& r, CountType mid, Ordering mid_to_key) noexcept {
        constexpr Ordering edge = Policy == BinarySearchPolicy::GreaterEqual ? Ordering::Less : Ordering::Equal;
        if (mid_to_key == Ordering::Less || mid_to_key == edge) {
            r.lo = static_cast<CountType>(mid + 1);
        } else {
            r.hi = mid;
        }
    }

    // the first position in `r` for which `is_before` is false
    // @profile no branch depends on the keys, and both next probes are fetched ahead
    inline CountType partition_point(SearchRange r, auto&& address_of, auto&& is_before) noexcept {
        U32 lo     = r.lo;
        U32 length = r.hi - r.lo;
        while (length > 1) {
            U32 half = length / 2;
            U32 next = (length - half) / 2;
            os::prefetch(address_of(lo + next));
            os::prefetch(address_of(lo + half + next));
            lo += is_before(lo + half - 1) ? half : 0;
            length -= half;
        }
        return static_cast<CountType>(lo + (length == 1 && is_before(lo) ? 1 : 0));
    }

    // leaves the positions whose head equals that of `key`
    inline void narrow_by_head(const SlottedPage& page, KeyHead key, SearchRange& r) noexcept {
        const U64* stored  = heads(page);
        auto       address = [&](U32 i) {
            return stored + i;
        };
        r.lo        = partition_point(r, address, [&](U32 i) { return (stored[i] & key.mask) < key.bits; });
        bool is_one = r.lo + 1 >= r.hi || (stored[r.lo + 1] & key.mask) > key.bits;
        if (is_one) {
            r.hi = static_cast<CountType>(r.lo + (r.lo < r.hi && (stored[r.lo] & key.mask) == key.bits ? 1 : 0));
        } else {
            r.hi = partition_point(r, address, [&](U32 i) { return (stored[i] & key.mask) <= key.bits; });
        }
    }

    // the position in a page whose keys are an array
    template<BinarySearchPolicy Policy, KeyPolicy KP>
    void search_page(const auto& page, const KP& kp, typename KP::key_type key, SearchRange& r) noexcept {
        r.lo = partition_point(
            r, [&](U32 i) { return key_ptr(page, i); },
            [&](U32 i) {
                typename KP::key_type stored = read_key(kp, key_ptr(page, i), page.key_stride);
                return Policy == BinarySearchPolicy::GreaterEqual ? stored < key : stored <= key;
            }
        );
        r.hi = r.lo;
    }

    // Searches until one position is left, or until the middle key is in overflow pages.
    template<BinarySearchPolicy Policy, KeyPolicy KP>
    void search_page(const SlottedPage& page, const KP& kp, typename KP::key_type key, SearchRange& r) noexcept {
        narrow_by_head(page, key_head(kp, key), r);
        while (r.lo < r.hi) {
            CountType mid  = middle(r);
            Cell      cell = cell_at(page, mid);
            if (has_overflow_key(page, cell)) {
                return;
            }
            narrow<Policy>(r, mid, compare_key(kp, read_key(kp, cell.key, cell.key_length), key));
        }
    }
}
