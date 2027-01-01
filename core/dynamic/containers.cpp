module plexdb.dynamic.containers;

import plexdb.base;
import plexdb.os.core;

namespace plexdb::detail {
    static constexpr U64 INITIAL_CELLS = 16;

    void reserve_cells(DynamicArray<TaggedCell>& cells, U64 count) {
        U64 cell_count = max(cells.length, INITIAL_CELLS);
        while (tagged_capacity(cell_count) < count) {
            cell_count *= 2;
        }
        if (cell_count != cells.length) {
            DynamicArray<TaggedCell> grown(cell_count);
            tagged_rehash(cells, grown);
            cells = move(grown);
        }
    }

    // @note clearing costs as much as the table is large, so one far too large for its last use is
    // released rather than cleared each time from then on
    bool clear_cells(DynamicArray<TaggedCell>& cells, U64 count) {
        bool oversized = cells.length > 4 * INITIAL_CELLS && count * 16 < cells.length;
        if (oversized) {
            cells = {};
        } else if (count > 0) {
            os::memory_zero(cells.ptr, cells.length * sizeof(TaggedCell));
        }
        return oversized;
    }
}
