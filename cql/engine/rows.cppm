module;
#include <coroutine>

export module cql.engine.rows;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.column_types;
import cql.engine.io;
import cql.engine.it;
import cql.engine.planner;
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

    // ck_bytes is only meaningful for clustering tables reading a specific row; omit it
    // (or pass an empty view) to read just the static/pk-preamble portion, or for
    // clustering-less tables — load()/decode_clustering treat an empty view as a no-op, so
    // there's one read path regardless of whether a clustering key is involved.
    coroutine::Task<void> read_row_into(
        pager::Tx tx, const schema::Table* tbl, U64 page_idx, U64 static_page_idx,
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

    // Writes `data` into `existing_page` in place (resize + overwrite from offset 0) if
    // nonzero, else allocates a fresh page. A blob's first page is stable for its lifetime
    // (plexdb::blob never reallocates it on resize), so reusing existing_page keeps the
    // page number — and therefore every pointer to it (PartitionEntry, IndexEntry) — valid
    // across content changes; only actual row/partition deletion needs blob::remove.
    coroutine::Task<U64> write_blob_in_place(pager::Tx tx, U64 existing_page, const U8* data, U64 length);

    // Writes the partition-key preamble shared by both pk-preamble locations (see
    // rewrite_static / write_row_blob's callers): one io::write_column_value cell per
    // partition-key column, in key_position order, no mask (pk values are never null).
    void write_pk_preamble(io::Writer write, const schema::Table* tbl, const DynamicArray<ColumnValue>& col_values, const DynamicArray<bool>& col_present);

    // Serialise non-key, non-static columns from col_values/col_present into the row blob;
    // returns the page index (existing_page if reused in place, else a freshly allocated
    // one). CK columns are stored in the encoded key bytes, so they are never written here.
    coroutine::Task<U64> write_row_blob(pager::Tx tx, const schema::Table* tbl, const DynamicArray<ColumnValue>& col_values, const DynamicArray<bool>& col_present, const DynamicArray<Optional<io::CellMetadata>>& cell_meta, const io::RowMetadata& metadata = {}, U64 existing_page = 0);

    // Rewrite the static page for a partition entry: a partition-key preamble (always
    // present, one io::write_column_value cell per partition-key column) followed by the
    // static-row-header section (RowMetadata + masks + cells) when the table has static
    // columns with values set. Reuses entry.static_page in place if already allocated, so
    // the page number — and any IndexEntry pointing at it — stays valid.
    // @note precondition: col_values/col_present must already have every partition-key
    // column populated — either injected from an existing partition's preamble (read via
    // read_row_into) or explicitly materialized by the caller for a brand-new partition.
    // Returns whether the table has any present static column value (callers use this,
    // not entry.static_page, to decide whether an otherwise-empty partition should be
    // dropped — the static page itself is now always present).
    coroutine::Task<bool> rewrite_static(pager::Tx tx, schema::PartitionEntry& entry, const schema::Table* tbl, const DynamicArray<ColumnValue>& col_values, const DynamicArray<bool>& col_present, const DynamicArray<Optional<io::CellMetadata>>& cell_meta = {});

    coroutine::Task<RowRange> create_table_range_it(pager::Tx tx, schema::Table* tbl, const planner::RowLocator& locator);

    // Removes a clustering table's partition once it has neither clustering rows nor live
    // static cells.
    coroutine::Task<void> remove_partition_if_empty(pager::Tx tx, schema::Table* tbl, TArrayView<const U8, U16> pk_bytes, const schema::PartitionEntry& entry);
}
