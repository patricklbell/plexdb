export module plexdb.btree.slots;

import plexdb.base;
import plexdb.os;
import plexdb.arena;
import plexdb.threads;

import plexdb.btree.policy;
import plexdb.btree.types;

export namespace plexdb::btree {
    // ========================================================================
    // FixedLeafSlots — both key and value are fixed-stride
    // ========================================================================
    struct FixedLeafSlots {
        U8*       base;
        CountType count;
        CountType capacity;
        U16       key_stride;
        U16       val_stride;

        U8* keys_base() const noexcept {
            return base;
        }
        U8* vals_base() const noexcept {
            return base + capacity * key_stride;
        }
    };

    TArrayView<const U8, U16> key_at(const FixedLeafSlots& s, CountType i) noexcept {
        return {s.keys_base() + i * s.key_stride, s.key_stride};
    }
    TArrayView<U8, U16> value_at(FixedLeafSlots& s, CountType i) noexcept {
        return {s.vals_base() + i * s.val_stride, s.val_stride};
    }
    TArrayView<const U8, U16> value_at(const FixedLeafSlots& s, CountType i) noexcept {
        return {s.vals_base() + i * s.val_stride, s.val_stride};
    }
    bool insert(FixedLeafSlots& s, CountType i, TArrayView<const U8, U16> k, TArrayView<const U8, U16> v) noexcept {
        if (s.count >= s.capacity) {
            return false;
        }
        U8* kp = s.keys_base() + i * s.key_stride;
        U8* vp = s.vals_base() + i * s.val_stride;
        os::memory_move(kp + s.key_stride, kp, (s.count - i) * s.key_stride);
        os::memory_move(vp + s.val_stride, vp, (s.count - i) * s.val_stride);
        os::memory_copy(kp, k.ptr, s.key_stride);
        os::memory_copy(vp, v.ptr, s.val_stride);
        s.count++;
        return true;
    }
    void remove(FixedLeafSlots& s, CountType i) noexcept {
        U8* kp = s.keys_base() + (i + 1) * s.key_stride;
        U8* vp = s.vals_base() + (i + 1) * s.val_stride;
        os::memory_move(kp - s.key_stride, kp, (s.count - i - 1) * s.key_stride);
        os::memory_move(vp - s.val_stride, vp, (s.count - i - 1) * s.val_stride);
        s.count--;
    }
    U16 free_bytes(const FixedLeafSlots& s) noexcept {
        return static_cast<U16>((s.capacity - s.count) * (s.key_stride + s.val_stride));
    }
    U16 used_bytes(const FixedLeafSlots& s) noexcept {
        return static_cast<U16>(s.count * (s.key_stride + s.val_stride));
    }
    U16 capacity_bytes(const FixedLeafSlots& s) noexcept {
        return static_cast<U16>(s.capacity * (s.key_stride + s.val_stride));
    }
    void copy_suffix_to(const FixedLeafSlots& src, CountType from, FixedLeafSlots& dst) noexcept {
        CountType n = static_cast<CountType>(src.count - from);
        os::memory_copy(dst.keys_base(), src.keys_base() + from * src.key_stride, n * src.key_stride);
        os::memory_copy(dst.vals_base(), src.vals_base() + from * src.val_stride, n * src.val_stride);
        dst.count = n;
    }

    // ========================================================================
    // FixedInternalSlots — fixed-stride keys + NodeRef children
    // ========================================================================
    struct FixedInternalSlots {
        U8*       base;
        CountType count;
        CountType capacity;
        U16       key_stride;

        U8* keys_base() const noexcept {
            return base;
        }
        NodeRef* children_base() const noexcept {
            return reinterpret_cast<NodeRef*>(base + capacity * key_stride);
        }
    };

    TArrayView<const U8, U16> key_at(const FixedInternalSlots& s, CountType i) noexcept {
        return {s.keys_base() + i * s.key_stride, s.key_stride};
    }
    NodeRef& child_at(FixedInternalSlots& s, CountType i) noexcept {
        return s.children_base()[i];
    }
    NodeRef child_at(const FixedInternalSlots& s, CountType i) noexcept {
        return s.children_base()[i];
    }
    // overwrite key bytes at index i without touching children
    void replace_key(FixedInternalSlots& s, CountType i, TArrayView<const U8, U16> k) noexcept {
        os::memory_copy(s.keys_base() + i * s.key_stride, k.ptr, s.key_stride);
    }
    // insert key at index i (shifts keys i..count-1 right; children shifted separately)
    bool insert_key(FixedInternalSlots& s, CountType i, TArrayView<const U8, U16> k) noexcept {
        if (s.count >= s.capacity) {
            return false;
        }
        U8* kp = s.keys_base() + i * s.key_stride;
        os::memory_move(kp + s.key_stride, kp, (s.count - i) * s.key_stride);
        os::memory_copy(kp, k.ptr, s.key_stride);
        return true;
    }
    // insert child ref at child index i (i.e., after key i-1), shifts children i..count right
    void insert_child(FixedInternalSlots& s, CountType i, NodeRef ref) noexcept {
        NodeRef* cp = s.children_base() + i;
        os::memory_move(cp + 1, cp, (s.count - i + 1) * sizeof(NodeRef));
        *cp = ref;
    }
    // remove key at index i and child at index i+1
    void remove(FixedInternalSlots& s, CountType i) noexcept {
        U8* kp = s.keys_base() + (i + 1) * s.key_stride;
        os::memory_move(kp - s.key_stride, kp, (s.count - i - 1) * s.key_stride);
        NodeRef* cp = s.children_base() + i + 2;
        os::memory_move(cp - 1, cp, (s.count - i - 1) * sizeof(NodeRef));
        s.count--;
    }
    U16 free_bytes(const FixedInternalSlots& s) noexcept {
        return static_cast<U16>((s.capacity - s.count) * (s.key_stride + sizeof(NodeRef)));
    }
    U16 used_bytes(const FixedInternalSlots& s) noexcept {
        return static_cast<U16>(s.count * (s.key_stride + sizeof(NodeRef)));
    }
    U16 capacity_bytes(const FixedInternalSlots& s) noexcept {
        return static_cast<U16>(s.capacity * (s.key_stride + sizeof(NodeRef)));
    }
    void copy_suffix_to(const FixedInternalSlots& src, CountType from, FixedInternalSlots& dst) noexcept {
        CountType n = static_cast<CountType>(src.count - from);
        os::memory_copy(dst.keys_base(), src.keys_base() + from * src.key_stride, n * src.key_stride);
        // copy children from index from (inclusive) through count (inclusive) = n+1 children
        os::memory_copy(dst.children_base(), src.children_base() + from, (n + 1) * sizeof(NodeRef));
        dst.count = n;
    }

    // ========================================================================
    // SlottedPage: varlen entries, each a key directly followed by its value
    // ========================================================================
    struct SlotEntry {
        U16 off;
        U16 key_len;
        U16 val_len;
    };

    // The slot directory grows up from `base` and the entries grow down from the end of the page.
    // The entries are packed: the only free space is between the two.
    struct SlottedPage {
        U8*       base;
        CountType count;
        U16       page_size;

        SlotEntry* slots() const noexcept {
            return reinterpret_cast<SlotEntry*>(base);
        }
    };

    inline U16 entry_bytes(U64 key_len, U64 val_len) noexcept {
        return static_cast<U16>(sizeof(SlotEntry) + key_len + val_len);
    }

    TArrayView<const U8, U16> key_at(const SlottedPage& p, CountType i) noexcept {
        const SlotEntry& e = p.slots()[i];
        return {p.base + e.off, e.key_len};
    }

    TArrayView<U8, U16> value_at(const SlottedPage& p, CountType i) noexcept {
        const SlotEntry& e = p.slots()[i];
        return {p.base + e.off + e.key_len, e.val_len};
    }

    // the lowest byte used by an entry
    // @perf O(n), so only for writes
    inline U16 entries_start(const SlottedPage& p) noexcept {
        U16 start = p.page_size;
        for (CountType i = 0; i < p.count; i++) {
            start = min(start, p.slots()[i].off);
        }
        return start;
    }

    U16 free_bytes(const SlottedPage& p) noexcept {
        return static_cast<U16>(entries_start(p) - p.count * sizeof(SlotEntry));
    }

    U16 used_bytes(const SlottedPage& p) noexcept {
        return static_cast<U16>(p.page_size - free_bytes(p));
    }

    U16 capacity_bytes(const SlottedPage& p) noexcept {
        return p.page_size;
    }

    // stores an entry that ends at `end`, for the slot `e`
    inline void store_entry(SlottedPage& p, SlotEntry& e, U16 end, TArrayView<const U8, U16> k, TArrayView<const U8, U16> v) noexcept {
        e = SlotEntry{.off = static_cast<U16>(end - k.length - v.length), .key_len = k.length, .val_len = v.length};
        os::memory_copy(p.base + e.off, k.ptr, k.length);
        os::memory_copy(p.base + e.off + k.length, v.ptr, v.length);
    }

    // false when the entry does not fit
    // @note `k` and `v` must not point into the page
    bool insert(SlottedPage& p, CountType i, TArrayView<const U8, U16> k, TArrayView<const U8, U16> v) noexcept {
        if (free_bytes(p) < entry_bytes(k.length, v.length)) {
            return false;
        }
        U16        end   = entries_start(p);
        SlotEntry* slots = p.slots();
        os::memory_move(slots + i + 1, slots + i, (p.count - i) * sizeof(SlotEntry));
        store_entry(p, slots[i], end, k, v);
        p.count++;
        return true;
    }

    void remove(SlottedPage& p, CountType i) noexcept {
        SlotEntry* slots = p.slots();
        U16        start = entries_start(p);
        U16        off   = slots[i].off;
        U16        len   = static_cast<U16>(slots[i].key_len + slots[i].val_len);
        os::memory_move(p.base + start + len, p.base + start, off - start);
        os::memory_move(slots + i, slots + i + 1, (p.count - i - 1) * sizeof(SlotEntry));
        p.count--;
        for (CountType j = 0; j < p.count; j++) {
            slots[j].off += slots[j].off < off ? len : U16(0);
        }
    }

    // copies the entries [from, to) of `src` to `dst`, which is empty
    void copy_entries(const SlottedPage& src, CountType from, CountType to, SlottedPage& dst) noexcept {
        U16 end = dst.page_size;
        for (CountType i = from; i < to; i++) {
            SlotEntry& e = dst.slots()[dst.count++];
            store_entry(dst, e, end, key_at(src, i), value_at(src, i));
            end = e.off;
        }
    }

    void copy_suffix_to(const SlottedPage& src, CountType from, SlottedPage& dst) noexcept {
        copy_entries(src, from, src.count, dst);
    }

    // keeps the first `count` entries
    void truncate(SlottedPage& p, CountType count) noexcept {
        threads::Scope sc   = threads::scratch();
        SlottedPage    kept = {.base = arena::push_array_no_zero<U8>(*sc.arena, p.page_size), .count = 0, .page_size = p.page_size};
        copy_entries(p, 0, count, kept);
        U16 start = entries_start(kept);
        os::memory_copy(p.base, kept.base, count * sizeof(SlotEntry));
        os::memory_copy(p.base + start, kept.base + start, p.page_size - start);
        p.count = count;
    }

    // the count of leading entries that hold about half of the used bytes
    CountType balanced_split(const SlottedPage& p) noexcept {
        U16       half  = static_cast<U16>(used_bytes(p) / 2);
        U16       acc   = 0;
        CountType count = 0;
        while (count < p.count && acc < half) {
            acc += entry_bytes(p.slots()[count].key_len, p.slots()[count].val_len);
            count++;
        }
        return count;
    }
}
