module;
#include <coroutine>

export module cql.engine.storage.rows;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.column_types;
import cql.engine.storage.io;
import cql.engine.storage.row_iterator;
import cql.engine.storage.locator;
import cql.engine.schema;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    // Reads the row at `at` and its partition's static cells into `row`, which may be reused from
    // row to row: every slot is written, key slots with the key's values. Cells dead at `now_ms`
    // read as Null and keep their CellHeader. `row.elements` is filled only `with_elements`.
    coroutine::Task<io::RowHeader> read_row(
        pager::ReadHandle tx, const schema::Table* tbl, const RowLocation& at, S64 now_ms, cells::Row& row, bool with_elements = false
    );

    // Only the header of the row at `at`, an empty one when it has no page.
    coroutine::Task<io::RowHeader> read_row_header(pager::ReadHandle tx, const schema::Table* tbl, const RowLocation& at);

    // Decodes what write_row_cells wrote at `p` into the slots of `row` it stored, and moves `p`
    // past it.
    io::RowHeader take_row_cells(const U8*& p, const schema::Table* tbl, S64 now_ms, cells::Row& row, bool with_elements);

    // The slots a clustering row or a static row stores.
    bool is_regular_slot(const schema::Table* tbl, U64 slot);
    bool is_static_slot(const schema::Table* tbl, U64 slot);
    // The slots whose live cells keep a row alive: regular columns that are not dropped.
    DynamicArray<U64> liveness_slots(const schema::Table* tbl);

    // Overwrites the blob at `existing_page`, or allocates one when it is 0.
    // @note a blob keeps its first page for its lifetime, and PartitionEntry and IndexEntry point
    // at it: rewrite rows in place, and blob::remove only a deleted row or partition.
    coroutine::Task<U64>  write_blob_in_place(pager::WriteHandle tx, U64 existing_page, const U8* data, U64 length);
    coroutine::Task<void> remove_blob(pager::WriteHandle tx, U64 page);

    // Writes the partition-key preamble: one io::write_column_value cell per partition-key
    // column, in key_position order, no mask (pk values are never null).
    void write_pk_preamble(DynamicArray<U8>& out, const schema::Table* tbl, const DynamicArray<ColumnValue>& values);

    // Appends a row header, column mask and the cells of `row` in the slots `stored` accepts.
    void write_row_cells(DynamicArray<U8>& out, const schema::Table* tbl, const cells::Row& row, const io::RowHeader& header, bool (*stored)(const schema::Table*, U64));

    // Serialises the regular cells of `row` into the row blob; returns the page index
    // (existing_page if reused in place, else a freshly allocated one). Clustering columns are
    // stored in the encoded key, so they are never written here.
    // @note a table without clustering keys also stores its partition key here, from row.values
    coroutine::Task<U64> write_row_blob(pager::WriteHandle tx, const schema::Table* tbl, const cells::Row& row, const io::RowHeader& header, U64 existing_page = 0);

    // Rewrites the partition's static page in place: the partition key, then the static cells
    // of `row` when it has any. row.values must hold every partition-key column.
    coroutine::Task<void> rewrite_static(pager::WriteHandle tx, schema::PartitionEntry& entry, const schema::Table* tbl, const cells::Row& row);

    // the rows of `partitions` within `ranges`, which must outlive the result
    coroutine::Task<RowRange> create_table_range_it(
        pager::ReadHandle tx, schema::Table* tbl, const KeyBounds& partitions, TArrayView<const KeyBounds, U64> ranges, bool reverse_clustering
    );
}
