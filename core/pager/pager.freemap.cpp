module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module plexdb.pager;

import :internal;

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.pager.types;

// Each free-map (bitset) page starts a block and records which of the block's pages are in use,
// one bit per page. Blocks follow the fixed pages:
// +--------+--------+------+----------+-----+-----+-----+----------+-----+
// | header | extent | root | bitset 0 | p 4 | ... | p x | bitset 1 | ... |
// +--------+--------+------+----------+-----+-----+-----+----------+-----+
// If pages 0, 1, 8 and 68 after a bitset page are in use, its U64s are, in little endian:
// +----------------------------------------------------------------------------------+
// | 00000011 00000001 00000000 00000000 00000000 00000000 00000000 00000000 00000000 |
// +----------------------------------------------------------------------------------+
// | 00010000 00000000 00000000 00000000 00000000 00000000 00000000 00000000 00000000 |
// +----------------------------------------------------------------------------------+
//                                         ....
namespace plexdb::pager {
    static constexpr U64 PAGES_PER_ENTRY = sizeof(U64) * 8;

    static U64 entries_per_bitset(const PageVersions& versions) {
        return versions.page_size / sizeof(U64);
    }

    // pages in a block, its free-map page included
    static U64 block_stride(const PageVersions& versions) {
        return entries_per_bitset(versions) * PAGES_PER_ENTRY + 1;
    }

    // the first block that may have a free page, or `block_count` if all are full
    static U64 first_open_block(const FreeMap& free_map, U64 block_count) {
        for (U64 word = 0; word < free_map.full.length; word++) {
            if (~free_map.full[word] != 0) {
                return min(word * PAGES_PER_ENTRY + bit_count_trailing_zeros(~free_map.full[word]), block_count);
            }
        }
        return min(free_map.full.length * PAGES_PER_ENTRY, block_count);
    }

    static void mark_full(FreeMap& free_map, U64 block) {
        U64 word = block / PAGES_PER_ENTRY;
        if (word >= free_map.full.length) {
            resize(free_map.full, word + 1);
        }
        free_map.full[word] |= 1_u64 << (block % PAGES_PER_ENTRY);
    }

    static void mark_open(FreeMap& free_map, U64 block) {
        U64 word = block / PAGES_PER_ENTRY;
        if (word < free_map.full.length) {
            free_map.full[word] &= ~(1_u64 << (block % PAGES_PER_ENTRY));
        }
    }

    void reopen_written_blocks(WriteState& writer, const PageVersions& versions) {
        const U64 STRIDE = block_stride(versions);
        for (const auto& pair : writer.pages) {
            if (pair.first >= FIRST_BITSET_PAGE && (pair.first - FIRST_BITSET_PAGE) % STRIDE == 0 && pair.second.dirty) {
                mark_open(writer.free_map, (pair.first - FIRST_BITSET_PAGE) / STRIDE);
            }
        }
    }

    static coroutine::Task<U64*> rwbitset(WriteState& writer, PageVersions& versions, Storage& storage, U64 idx) {
        co_return reinterpret_cast<U64*>(co_await writer_page(writer, versions, storage, idx, true));
    }

    static coroutine::Task<> set_extent(WriteState& writer, PageVersions& versions, Storage& storage, U64 page_count) {
        writer.extent = page_count;
        Extent extent = make_extent(page_count);
        os::memory_copy(co_await writer_page(writer, versions, storage, EXTENT_PAGE, true), &extent, sizeof(extent));
    }

    coroutine::Task<U64> allocate_page(WriteState& writer, PageVersions& versions, Storage& storage) {
        ZoneScopedN("pager::new_page");
        const U64 ENTRIES     = entries_per_bitset(versions);
        const U64 STRIDE      = block_stride(versions);
        U64       extent      = writer.extent;
        U64       block_count = ceil_div(extent - FIRST_BITSET_PAGE, STRIDE);

        U64 block;
        while ((block = first_open_block(writer.free_map, block_count)) < block_count) {
            U64        bitset_page = FIRST_BITSET_PAGE + block * STRIDE;
            const U64* bitset      = reinterpret_cast<const U64*>(co_await writer_page(writer, versions, storage, bitset_page, false));

            U64 entry_idx = 0;
            while (entry_idx < ENTRIES && bitset[entry_idx] == MAX_U64) {
                entry_idx++;
            }
            if (entry_idx == ENTRIES) {
                mark_full(writer.free_map, block);
                continue;
            }

            U64 bit_idx = bit_count_trailing_zeros(~bitset[entry_idx]);
            (co_await rwbitset(writer, versions, storage, bitset_page))[entry_idx] |= 1_u64 << bit_idx;

            U64 free_page = bitset_page + 1 + PAGES_PER_ENTRY * entry_idx + bit_idx;
            if (free_page >= extent) {
                co_await set_extent(writer, versions, storage, free_page + 1);
            }
            private_page_zeroed(writer, versions, free_page);
            co_return free_page;
        }

        assert_true((extent - FIRST_BITSET_PAGE) % STRIDE == 0, "bitset correctly aligned");

        U64 bitset_page = extent;
        U64 free_page   = extent + 1;
        co_await set_extent(writer, versions, storage, extent + 2);

        private_page_zeroed(writer, versions, bitset_page);
        U64* bitset = co_await rwbitset(writer, versions, storage, bitset_page);
        bitset[0] |= 1_u64;

        private_page_zeroed(writer, versions, free_page);
        co_return free_page;
    }

    coroutine::Task<> free_page(WriteState& writer, PageVersions& versions, Storage& storage, U64 idx) {
        ZoneScopedN("pager::delete_page");
        assert_true(idx < writer.extent && idx > FIRST_BITSET_PAGE, "page out of range");
        const U64 ENTRIES = entries_per_bitset(versions);
        const U64 STRIDE  = block_stride(versions);

        U64 bitset_page = ((idx - FIRST_BITSET_PAGE) / STRIDE) * STRIDE + FIRST_BITSET_PAGE;
        assert_true(idx != bitset_page, "invalid delete page");
        U64* bitset = co_await rwbitset(writer, versions, storage, bitset_page);

        U64 bitset_idx = idx - bitset_page - 1;
        U64 entry_idx  = bitset_idx / PAGES_PER_ENTRY;
        U64 bit_idx    = bitset_idx % PAGES_PER_ENTRY;
        assert_true(bitset[entry_idx] & 1_u64 << bit_idx, "trying to delete page marked as deleted");
        bitset[entry_idx] &= ~(1_u64 << bit_idx);
        mark_open(writer.free_map, (bitset_page - FIRST_BITSET_PAGE) / STRIDE);

        // @invariant a free page is zeroed, in the WAL too, so new_page() always returns zeroes
        // @note goes through writer_page so the pre-delete version stays cached for older snapshots
        os::memory_zero(co_await writer_page(writer, versions, storage, idx, true), versions.page_size);

        if (idx != writer.extent - 1) {
            co_return;
        }

        // trim the extent past the last page in use; the file shrinks at the next checkpoint
        const U64* bitset_r = bitset;
        U64        extent   = writer.extent;
        while (true) {
            for (;; entry_idx--) {
                if (bitset_r[entry_idx] != 0) {
                    U64 occupied_count = PAGES_PER_ENTRY - bit_count_leading_zeros(bitset_r[entry_idx]);
                    extent             = bitset_page + 1 + entry_idx * PAGES_PER_ENTRY + occupied_count;
                    break;
                }
                if (entry_idx == 0) {
                    extent = bitset_page;
                    break;
                }
            }

            if (extent != bitset_page || bitset_page == FIRST_BITSET_PAGE) {
                break;
            }
            bitset_page -= STRIDE;
            bitset_r  = reinterpret_cast<const U64*>(co_await writer_page(writer, versions, storage, bitset_page, false));
            entry_idx = ENTRIES - 1;
        }
        assert_true(extent < writer.extent, "trimming actually trimmed");
        co_await set_extent(writer, versions, storage, extent);
    }
}
