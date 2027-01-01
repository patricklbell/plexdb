module plexdb.dynamic.containers;

import plexdb.base;

namespace plexdb::detail {
    static constexpr U64 INITIAL_CELLS = 16;

    DynamicArray<TaggedCell> cells_for(U64 entry_count) {
        TaggedIndex index{.cells = nullptr, .cell_count = INITIAL_CELLS};
        while (capacity(index) < entry_count) {
            index.cell_count *= 2;
        }
        return DynamicArray<TaggedCell>(index.cell_count);
    }

    // @note clearing is linear in cell count
    bool is_oversized(U64 cell_count, U64 entry_count) {
        return cell_count > 4 * INITIAL_CELLS && entry_count * 16 < cell_count;
    }
}
