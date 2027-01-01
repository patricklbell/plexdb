module;
#include <plexdb/macros/macros.h>

module plexdb.base.containers;

namespace plexdb {
    U64 capacity(const TaggedIndex& index) {
        return index.cell_count / 4 * 3;
    }

    TaggedCell* insert(TaggedIndex& index, U64 hash, U64 position) {
        assert_true_always(position < min(capacity(index), U64(TaggedCell::NONE)), "tagged index is full");
        U32 tag = detail::tag_of(hash);
        U64 i   = detail::home_of(tag, index.cell_count);
        while (index.cells[i].position != TaggedCell::NONE) {
            i = (i + 1) & (index.cell_count - 1);
        }
        index.cells[i] = TaggedCell{.tag = tag, .position = U32(position)};
        return &index.cells[i];
    }

    void remove(TaggedIndex& index, TaggedCell* cell) {
        assert_true(cell >= index.cells && cell < index.cells + index.cell_count, "cell of another index");
        assert_true(cell->position != TaggedCell::NONE, "removing an empty cell");
        U64 mask = index.cell_count - 1;
        U64 hole = U64(cell - index.cells);
        // shifts later cells back, so probes never skip holes
        for (U64 i = (hole + 1) & mask; index.cells[i].position != TaggedCell::NONE; i = (i + 1) & mask) {
            U64 distance = (i - detail::home_of(index.cells[i].tag, index.cell_count)) & mask;
            if (distance >= ((i - hole) & mask)) {
                index.cells[hole] = index.cells[i];
                hole              = i;
            }
        }
        index.cells[hole] = TaggedCell{};
    }

    void clear(TaggedIndex& index) {
        for (U64 i = 0; i < index.cell_count; i++) {
            index.cells[i] = TaggedCell{};
        }
    }
}
