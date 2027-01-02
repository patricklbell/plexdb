module;
#include <coroutine>

export module cql.engine.storage.partition;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.column_types;
import cql.engine.storage.partition_tree;
import cql.engine.schema;
import cql.engine.storage.cells;

using namespace plexdb;
using namespace cql::column_types;

// Writes to a partition as last-write-wins merges. A partition's live rows sit in the partition
// and clustering trees, which reads walk; its deletions, and the rows that hold nothing but
// deletions, sit in the table's deletions tree, which only writes consult. Every write merges into
// the stored state, so a deletion removes the data it shadows when it is written and keeps
// shadowing older writes that arrive later.
export namespace cql::engine {
    struct RowWrite {
        DynamicArray<U8> ck;  // encoded clustering key, empty for a table without one
        cells::Row       row; // its regular slots
    };

    // What one statement writes to one partition, resolved to cells and deletions.
    struct PartitionWrite {
        DynamicArray<U8>          pk;
        cells::PartitionDeletions deletions;
        Optional<cells::Row>      static_row; // its static slots
        DynamicArray<RowWrite>    rows;
    };

    // why a key of `length` bytes cannot be used, when it is over `limit`
    // @note names Cassandra's limit when the key exceeds it, and `limit` otherwise
    Optional<AutoString8> key_length_error(U64 length, U64 limit = MAX_STORED_KEY_BYTES);

    // why `write` cannot be stored: a partition, clustering or index key longer than
    // MAX_STORED_KEY_BYTES
    Optional<AutoString8> oversized_key_error(const schema::Table* tbl, const PartitionWrite& write);

    // Merges `write` into the stored partition and maintains the table's secondary indexes.
    coroutine::Task<void> apply_partition_write(pager::WriteHandle tx, schema::Table* tbl, const PartitionWrite& write, S64 now_ms);

    // Reads the pages in which apply_partition_write() will look for the partition and, when `ck` is
    // not empty, for that row.
    // @note leaves out the pages of a row in a blob, and those of the secondary indexes
    coroutine::Task<void> preload_partition(pager::ReadHandle tx, const schema::Table* tbl, TArrayView<const U8, U16> pk, TArrayView<const U8, U16> ck);

    // The values of a row and its partition's static row live at `now_ms`, every slot filled; cells
    // hold their write metadata. An absent row reads as an empty one.
    coroutine::Task<cells::Row> read_live_row(pager::ReadHandle tx, const schema::Table* tbl, TArrayView<const U8, U16> pk, TArrayView<const U8, U16> ck, S64 now_ms);

    struct LiveRow {
        DynamicArray<U8> ck;
        cells::Row       row;
    };

    // the partition's first clustering row live at `now_ms`, read as read_live_row reads it
    coroutine::Task<Optional<LiveRow>> read_first_live_row(
        pager::ReadHandle tx, const schema::Table* tbl, TArrayView<const U8, U16> pk, S64 now_ms
    );

    // Rewrites every partition of `tbl` without the cells its dropped columns shadow.
    coroutine::Task<void> purge_dropped_cells(pager::WriteHandle tx, schema::Table* tbl, S64 now_ms);
}
