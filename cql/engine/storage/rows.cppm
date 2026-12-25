module;
#include <coroutine>

export module cql.engine.storage.rows;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.column_types;
import cql.engine.storage.io;
import cql.engine.storage.column_iterator;
import cql.engine.storage.locator;
import cql.engine.schema;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    inline const TArrayView<const U8, U16> NO_CK_BYTES{nullptr, 0};

    // Drains `col_it` into values/present (and out_cells, out_elements when non-null), one slot per table column.
    // Every slot is written, so the arrays can be reused from row to row.
    coroutine::Task<void> drain_columns(
        const schema::Table* tbl, ColumnIterator& col_it, DynamicArray<ColumnValue>& values, DynamicArray<bool>& present,
        DynamicArray<cells::CellHeader>* out_cells = nullptr, DynamicArray<cells::Elements>* out_elements = nullptr
    );

    // Pass empty ck_bytes for a static-only read or a table without clustering keys.
    coroutine::Task<void> read_row_into(
        pager::ReadHandle tx, const schema::Table* tbl, U64 page_idx, U64 static_page_idx,
        DynamicArray<ColumnValue>& values, DynamicArray<bool>& present,
        io::RowHeader* out_header = nullptr, DynamicArray<cells::CellHeader>* out_cells = nullptr,
        TArrayView<const U8, U16> ck_bytes = NO_CK_BYTES, DynamicArray<cells::Elements>* out_elements = nullptr
    );

    // A stored row with its partition's static cells, every slot filled: key slots hold the key's
    // values, static slots the static row's cells. 0 for a page reads nothing from it.
    coroutine::Task<cells::Row> read_row_cells(pager::ReadHandle tx, const schema::Table* tbl, U64 page_idx, U64 static_page_idx, TArrayView<const U8, U16> ck_bytes = NO_CK_BYTES);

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
