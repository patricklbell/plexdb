module;
#include <plexdb/macros/macros.h>

module plexdb.base.containers;

namespace plexdb {
    static U64 cell_at(TaggedCells cells, U32 tag, U64 position) {
        U64 i = detail::home_of(tag, cells.length);
        while (cells.ptr[i].position != position + 1) {
            assert_true(cells.ptr[i].position != 0, "no such entry in the index");
            i = (i + 1) & (cells.length - 1);
        }
        return i;
    }

    static void place(TaggedCells cells, TaggedCell cell) {
        U64 i = detail::home_of(cell.tag, cells.length);
        while (cells.ptr[i].position != 0) {
            i = (i + 1) & (cells.length - 1);
        }
        cells.ptr[i] = cell;
    }

    void tagged_insert(TaggedCells cells, U64 hash, U64 position) {
        assert_true_always(position < min(tagged_capacity(cells.length), U64(MAX_U32)), "tagged index is full");
        place(cells, TaggedCell{.tag = detail::tag_of(hash), .position = U32(position + 1)});
    }

    void tagged_remove(TaggedCells cells, U64 hash, U64 position) {
        U64 mask = cells.length - 1;
        U64 hole = cell_at(cells, detail::tag_of(hash), position);
        // moves later cells back over the hole, so a probe never has to skip one
        for (U64 i = (hole + 1) & mask; cells.ptr[i].position != 0; i = (i + 1) & mask) {
            U64 distance = (i - detail::home_of(cells.ptr[i].tag, cells.length)) & mask;
            if (distance >= ((i - hole) & mask)) {
                cells.ptr[hole] = cells.ptr[i];
                hole            = i;
            }
        }
        cells.ptr[hole] = TaggedCell{};
    }

    void tagged_move(TaggedCells cells, U64 hash, U64 from, U64 to) {
        cells.ptr[cell_at(cells, detail::tag_of(hash), from)].position = U32(to + 1);
    }

    void tagged_rehash(TArrayView<const TaggedCell, U64> from, TaggedCells to) {
        for (U64 i = 0; i < from.length; i++) {
            if (from.ptr[i].position != 0) {
                place(to, from.ptr[i]);
            }
        }
    }
}
