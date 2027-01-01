export module plexdb.btree.slots;

import plexdb.base;
import plexdb.os;
import plexdb.arena;
import plexdb.threads;

import plexdb.btree.policy;
import plexdb.btree.types;

// Views of the entries of one node. `count` refers to the node's own count, so a change through a
// view is a change to the node.
export namespace plexdb::btree {
    // One entry of any page: a key with its value, or with the child right of it. The lengths are
    // those of the whole key and value, `key` and `value` point at what the page stores of them.
    struct Cell {
        U16       key_length;
        U16       value_length;
        const U8* key;
        const U8* value;
    };

    // ========================================================================
    // FixedLeafSlots: an array of keys, then an array of values
    // ========================================================================
    struct FixedLeafSlots {
        U8*        base;
        CountType& count;
        CountType  capacity;
        U16        key_stride;
        U16        value_stride;
    };

    inline U8* key_ptr(const FixedLeafSlots& s, U32 i) noexcept {
        return s.base + i * s.key_stride;
    }
    inline U8* value_ptr(const FixedLeafSlots& s, U32 i) noexcept {
        return s.base + U32(s.capacity) * s.key_stride + i * s.value_stride;
    }
    inline Cell cell_at(const FixedLeafSlots& s, CountType i) noexcept {
        return {.key_length = s.key_stride, .value_length = s.value_stride, .key = key_ptr(s, i), .value = value_ptr(s, i)};
    }
    U32 cell_bytes(const FixedLeafSlots& s, const Cell&) noexcept {
        return U32(s.key_stride) + s.value_stride;
    }
    U32 used_bytes(const FixedLeafSlots& s) noexcept {
        return s.count * (U32(s.key_stride) + s.value_stride);
    }
    U32 capacity_bytes(const FixedLeafSlots& s) noexcept {
        return s.capacity * (U32(s.key_stride) + s.value_stride);
    }

    // @precondition the cell fits
    void insert(const FixedLeafSlots& s, CountType i, const Cell& cell) {
        assert_true_always(s.count < s.capacity, "the leaf has no room for the entry");
        assert_true_always(cell.key_length == s.key_stride && cell.value_length == s.value_stride, "the entry does not match the strides");
        os::memory_move(key_ptr(s, i + 1), key_ptr(s, i), U32(s.count - i) * s.key_stride);
        os::memory_move(value_ptr(s, i + 1), value_ptr(s, i), U32(s.count - i) * s.value_stride);
        os::memory_copy(key_ptr(s, i), cell.key, s.key_stride);
        os::memory_copy(value_ptr(s, i), cell.value, s.value_stride);
        s.count++;
    }

    void remove(const FixedLeafSlots& s, CountType i) noexcept {
        os::memory_move(key_ptr(s, i), key_ptr(s, i + 1), U32(s.count - i - 1) * s.key_stride);
        os::memory_move(value_ptr(s, i), value_ptr(s, i + 1), U32(s.count - i - 1) * s.value_stride);
        s.count--;
    }

    // appends the entries [from, src.count) of `src`
    void append_suffix(const FixedLeafSlots& dst, const FixedLeafSlots& src, CountType from) {
        U32 n = src.count - from;
        assert_true_always(dst.count + n <= dst.capacity, "the leaf has no room for the entries");
        os::memory_copy(key_ptr(dst, dst.count), key_ptr(src, from), n * src.key_stride);
        os::memory_copy(value_ptr(dst, dst.count), value_ptr(src, from), n * src.value_stride);
        dst.count += n;
    }

    // keeps the first `count` entries
    void truncate(const FixedLeafSlots& s, CountType count) noexcept {
        s.count = count;
    }

    // the count of leading entries that hold about half of the used bytes
    CountType balanced_split(const FixedLeafSlots& s) noexcept {
        return static_cast<CountType>((s.count + 1) / 2);
    }

    // ========================================================================
    // FixedInternalSlots: an array of keys, then an array of one more child
    // ========================================================================
    struct FixedInternalSlots {
        U8*        base;
        CountType& count;
        CountType  capacity;
        U16        key_stride;
    };

    inline U8* key_ptr(const FixedInternalSlots& s, U32 i) noexcept {
        return s.base + i * s.key_stride;
    }
    inline NodeRef* child_ptr(const FixedInternalSlots& s, U32 i) noexcept {
        return reinterpret_cast<NodeRef*>(s.base + U32(s.capacity) * s.key_stride) + i;
    }
    inline Cell cell_at(const FixedInternalSlots& s, CountType i) noexcept {
        return {.key_length = s.key_stride, .value_length = sizeof(NodeRef), .key = key_ptr(s, i), .value = reinterpret_cast<const U8*>(child_ptr(s, i + 1))};
    }
    U32 cell_bytes(const FixedInternalSlots& s, const Cell&) noexcept {
        return U32(s.key_stride) + sizeof(NodeRef);
    }
    U32 used_bytes(const FixedInternalSlots& s) noexcept {
        return s.count * (U32(s.key_stride) + sizeof(NodeRef));
    }
    U32 capacity_bytes(const FixedInternalSlots& s) noexcept {
        return s.capacity * (U32(s.key_stride) + sizeof(NodeRef));
    }

    // @precondition the cell fits
    void insert(const FixedInternalSlots& s, CountType i, const Cell& cell) {
        assert_true_always(s.count < s.capacity, "the internal node has no room for the entry");
        assert_true_always(cell.key_length == s.key_stride && cell.value_length == sizeof(NodeRef), "the entry does not match the strides");
        os::memory_move(key_ptr(s, i + 1), key_ptr(s, i), U32(s.count - i) * s.key_stride);
        os::memory_move(child_ptr(s, i + 2), child_ptr(s, i + 1), (s.count - i) * sizeof(NodeRef));
        os::memory_copy(key_ptr(s, i), cell.key, s.key_stride);
        os::memory_copy(child_ptr(s, i + 1), cell.value, sizeof(NodeRef));
        s.count++;
    }

    void remove(const FixedInternalSlots& s, CountType i) noexcept {
        os::memory_move(key_ptr(s, i), key_ptr(s, i + 1), U32(s.count - i - 1) * s.key_stride);
        os::memory_move(child_ptr(s, i + 1), child_ptr(s, i + 2), (s.count - i - 1) * sizeof(NodeRef));
        s.count--;
    }

    void append_suffix(const FixedInternalSlots& dst, const FixedInternalSlots& src, CountType from) {
        U32 n = src.count - from;
        assert_true_always(dst.count + n <= dst.capacity, "the internal node has no room for the entries");
        os::memory_copy(key_ptr(dst, dst.count), key_ptr(src, from), n * src.key_stride);
        os::memory_copy(child_ptr(dst, dst.count + 1), child_ptr(src, from + 1), n * sizeof(NodeRef));
        dst.count += n;
    }

    void truncate(const FixedInternalSlots& s, CountType count) noexcept {
        s.count = count;
    }

    CountType balanced_split(const FixedInternalSlots& s) noexcept {
        return static_cast<CountType>((s.count + 1) / 2);
    }

    // ========================================================================
    // SlottedPage: entries of any size, each a key directly followed by its value
    // ========================================================================
    struct Slot {
        U16 off;
        U16 key_length;
        U16 value_length;
    };

    // The slot directory grows up from `base` and the entries grow down from the end of the page.
    // The entries are packed: the only free space is between the two.
    // A key or value longer than its limit is stored in overflow pages, and the entry holds a
    // reference to the first of them instead.
    struct SlottedPage {
        U8*        base;
        CountType& count;
        U16        page_size;
        U16        key_limit;
        U16        value_limit;

        Slot* slots() const noexcept {
            return reinterpret_cast<Slot*>(base);
        }
    };

    inline U16 local_bytes(U16 length, U16 limit) noexcept {
        return length > limit ? U16(sizeof(NodeRef)) : length;
    }

    inline Cell cell_at(const SlottedPage& p, CountType i) noexcept {
        const Slot& s   = p.slots()[i];
        const U8*   key = p.base + s.off;
        return {.key_length = s.key_length, .value_length = s.value_length, .key = key, .value = key + local_bytes(s.key_length, p.key_limit)};
    }
    inline U32 entry_bytes(const SlottedPage& p, U16 key_length, U16 value_length) noexcept {
        return U32(local_bytes(key_length, p.key_limit)) + local_bytes(value_length, p.value_limit);
    }
    U32 cell_bytes(const SlottedPage& p, const Cell& cell) noexcept {
        return sizeof(Slot) + entry_bytes(p, cell.key_length, cell.value_length);
    }

    // the lowest byte used by an entry
    // @profile O(n), so only for writes
    inline U32 entries_start(const SlottedPage& p) noexcept {
        U16 start = p.page_size;
        for (CountType i = 0; i < p.count; i++) {
            start = min(start, p.slots()[i].off);
        }
        return start;
    }
    U32 used_bytes(const SlottedPage& p) noexcept {
        return p.page_size - entries_start(p) + p.count * sizeof(Slot);
    }
    U32 capacity_bytes(const SlottedPage& p) noexcept {
        return p.page_size;
    }

    // stores the entry of the slot `i` so that it ends at `end`, and returns where it starts
    inline U32 store_entry(const SlottedPage& p, CountType i, U32 end, const Cell& cell) noexcept {
        U16 key_bytes = local_bytes(cell.key_length, p.key_limit);
        U32 start     = end - entry_bytes(p, cell.key_length, cell.value_length);
        p.slots()[i]  = Slot{.off = U16(start), .key_length = cell.key_length, .value_length = cell.value_length};
        os::memory_copy(p.base + start, cell.key, key_bytes);
        os::memory_copy(p.base + start + key_bytes, cell.value, local_bytes(cell.value_length, p.value_limit));
        return start;
    }

    // @precondition the cell fits and does not point into the page
    void insert(const SlottedPage& p, CountType i, const Cell& cell) {
        U32 end = entries_start(p);
        assert_true_always(p.count * sizeof(Slot) + cell_bytes(p, cell) <= end, "the page has no room for the entry");
        assert_true(cell.key < p.base || cell.key >= p.base + p.page_size, "the entry points into the page");
        os::memory_move(p.slots() + i + 1, p.slots() + i, (p.count - i) * sizeof(Slot));
        store_entry(p, i, end, cell);
        p.count++;
    }

    void remove(const SlottedPage& p, CountType i) noexcept {
        Slot* slots = p.slots();
        U32   start = entries_start(p);
        U16   off   = slots[i].off;
        U16   size  = U16(entry_bytes(p, slots[i].key_length, slots[i].value_length));
        os::memory_move(p.base + start + size, p.base + start, off - start);
        os::memory_move(slots + i, slots + i + 1, (p.count - i - 1) * sizeof(Slot));
        p.count--;
        for (CountType j = 0; j < p.count; j++) {
            slots[j].off += slots[j].off < off ? size : U16(0);
        }
    }

    inline void append_range(const SlottedPage& dst, const SlottedPage& src, CountType from, CountType to) {
        U32 end = entries_start(dst);
        for (CountType i = from; i < to; i++) {
            Cell cell = cell_at(src, i);
            assert_true_always(dst.count * sizeof(Slot) + cell_bytes(dst, cell) <= end, "the page has no room for the entry");
            end = store_entry(dst, dst.count, end, cell);
            dst.count++;
        }
    }

    void append_suffix(const SlottedPage& dst, const SlottedPage& src, CountType from) {
        append_range(dst, src, from, src.count);
    }

    void truncate(const SlottedPage& p, CountType count) {
        threads::Scope sc         = threads::scratch();
        CountType      kept_count = 0;
        SlottedPage    kept       = {
                     .base        = arena::push_array_no_zero<U8>(*sc.arena, p.page_size),
                     .count       = kept_count,
                     .page_size   = p.page_size,
                     .key_limit   = p.key_limit,
                     .value_limit = p.value_limit,
        };
        append_range(kept, p, 0, count);
        U32 start = entries_start(kept);
        os::memory_copy(p.base, kept.base, count * sizeof(Slot));
        os::memory_copy(p.base + start, kept.base + start, p.page_size - start);
        p.count = count;
    }

    CountType balanced_split(const SlottedPage& p) noexcept {
        U32       half  = used_bytes(p) / 2;
        U32       acc   = 0;
        CountType count = 0;
        while (count < p.count && acc < half) {
            acc += cell_bytes(p, cell_at(p, count));
            count++;
        }
        return count;
    }

    // ========================================================================
    // any page
    // ========================================================================
    bool has_room(const auto& page, const Cell& cell) noexcept {
        return used_bytes(page) + cell_bytes(page, cell) <= capacity_bytes(page);
    }
    bool is_underfull(const auto& page) noexcept {
        return used_bytes(page) * 2 < capacity_bytes(page);
    }
}
