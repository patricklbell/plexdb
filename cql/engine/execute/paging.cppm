export module cql.engine.execute.paging;

import plexdb.base;
import plexdb.dynamic.containers;

using namespace plexdb;

export namespace cql::engine {
    // Where a paged SELECT resumes: a position in the order its rows are read.
    struct PageCursor {
        enum class Source : U8 {
            Rows,   // partitions and their rows, in the table's order or IN-list order
            Index,  // entries of a secondary index
            Sorted, // rows of an IN query sorted by clustering key
        };
        Source source = Source::Rows;
        // whether the row at the position is still to be read: true when a page ends on a group
        // that the row after it closed
        bool             inclusive = false;
        DynamicArray<U8> partition;       // encoded partition key
        DynamicArray<U8> clustering;      // encoded clustering key or prefix; empty for a static-only row
        DynamicArray<U8> index_key;       // Index: the entry's key
        U64              in_position = 0; // Sorted: the row's partition's position in the IN list
    };

    // The state a page hands to the next: the cursor, and the LIMIT and PER PARTITION LIMIT
    // counts so far.
    struct PagingState {
        U64              returned        = 0; // rows (or groups) returned by earlier pages
        U64              partition_count = 0; // rows returned from `counted_partition`
        DynamicArray<U8> counted_partition;   // encoded partition key
        PageCursor       cursor;
    };

    // What a client asks of a page: at most `size` rows, starting where `state` (empty for the first
    // page) says.
    struct PageRequest {
        U64                  size  = MAX_U64;
        TArrayView<const U8> state = {nullptr, 0};
    };

    // @note the encoding holds a list of cursors, so a SELECT read from several sources at once
    // can resume each; one is written today
    DynamicArray<U8>      encode_paging_state(const PagingState& state);
    Optional<PagingState> decode_paging_state(TArrayView<const U8> bytes);
}
