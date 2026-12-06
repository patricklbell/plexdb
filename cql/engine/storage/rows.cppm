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
import cql.engine.execute.planner;
import cql.engine.schema;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    inline const TArrayView<const U8, U16> NO_CK_BYTES{nullptr, 0};

    struct RowMarker {
        bool          present        = false;
        Optional<S64> expiry_unix_ms = {};
    };

    // Drains `col_it` into col_values/col_present (and out_cell_meta when non-null), one slot per
    // table column. Every slot is written, so the arrays can be reused from row to row.
    coroutine::Task<void> drain_columns(const schema::Table* tbl, ColumnIterator& col_it, DynamicArray<ColumnValue>& col_values, DynamicArray<bool>& col_present, DynamicArray<Optional<io::CellMetadata>>* out_cell_meta = nullptr);

    // Pass empty ck_bytes for a static-only read or a table without clustering keys.
    coroutine::Task<void> read_row_into(
        pager::ReadHandle tx, const schema::Table* tbl, U64 page_idx, U64 static_page_idx,
        DynamicArray<ColumnValue>& col_values, DynamicArray<bool>& col_present,
        io::RowMetadata* out_metadata = nullptr, DynamicArray<Optional<io::CellMetadata>>* out_cell_meta = nullptr,
        TArrayView<const U8, U16> ck_bytes = NO_CK_BYTES
    );

    RowMarker existing_marker(const io::RowMetadata& m, bool row_exists);

    // A row is live while its marker or any regular cell is live (Cassandra row liveness), so
    // it is dead from the latest expiry among them unless one of them never expires. Returns
    // empty when the row has neither a marker nor a regular cell: it must not be stored.
    Optional<io::RowMetadata> recompute_row_metadata(const schema::Table* tbl, const DynamicArray<bool>& col_present, const DynamicArray<Optional<io::CellMetadata>>& cell_meta, const RowMarker& marker);

    bool any_static_cell(const schema::Table* tbl, const DynamicArray<bool>& col_present);

    // Overwrites the blob at `existing_page`, or allocates one when it is 0.
    // @note a blob keeps its first page for its lifetime, and PartitionEntry and IndexEntry point
    // at it: rewrite rows in place, and blob::remove only a deleted row or partition.
    coroutine::Task<U64> write_blob_in_place(pager::WriteHandle tx, U64 existing_page, const U8* data, U64 length);

    // Writes the partition-key preamble: one io::write_column_value cell per partition-key
    // column, in key_position order, no mask (pk values are never null).
    void write_pk_preamble(DynamicArray<U8>& out, const schema::Table* tbl, const DynamicArray<ColumnValue>& col_values, const DynamicArray<bool>& col_present);

    // Serialise non-key, non-static columns from col_values/col_present into the row blob;
    // returns the page index (existing_page if reused in place, else a freshly allocated
    // one). CK columns are stored in the encoded key bytes, so they are never written here.
    coroutine::Task<U64> write_row_blob(pager::WriteHandle tx, const schema::Table* tbl, const DynamicArray<ColumnValue>& col_values, const DynamicArray<bool>& col_present, const DynamicArray<Optional<io::CellMetadata>>& cell_meta, const io::RowMetadata& metadata = {}, U64 existing_page = 0);

    // Rewrites the partition's static page in place: the partition key, then the static cells
    // when any is set. Returns whether one is set; the page always exists, so this, not
    // entry.static_page, decides whether an otherwise-empty partition is dropped.
    // @note col_values/col_present must hold every partition-key column.
    coroutine::Task<bool> rewrite_static(pager::WriteHandle tx, schema::PartitionEntry& entry, const schema::Table* tbl, const DynamicArray<ColumnValue>& col_values, const DynamicArray<bool>& col_present, const DynamicArray<Optional<io::CellMetadata>>& cell_meta = {});

    coroutine::Task<RowRange> create_table_range_it(pager::ReadHandle tx, schema::Table* tbl, const planner::RowLocator& locator);

    // Removes a clustering table's partition once it has neither clustering rows nor live
    // static cells.
    coroutine::Task<void> remove_partition_if_empty(pager::WriteHandle tx, const schema::Table* tbl, TArrayView<const U8, U16> pk_bytes, const schema::PartitionEntry& entry);
}
