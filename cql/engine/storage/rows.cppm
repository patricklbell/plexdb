module;
#include <coroutine>

export module cql.engine.storage.rows;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.column_types;
export import cql.engine.storage.row_format;
export import cql.engine.storage.records;
export import cql.engine.storage.row_iterator;
import cql.engine.storage.locator;
import cql.engine.schema;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    // Reads a row and its partition's static cells into `row`, which may be reused from
    // row to row: every slot is written, key slots with the key's values. Cells dead at `now_ms`
    // read as Null and keep their CellHeader. `row.elements` is filled only `with_elements`.
    coroutine::Task<io::RowHeader> read_row(
        pager::ReadHandle tx, const schema::Table* tbl, const RowSource& source, S64 now_ms, cells::Row& row, bool with_elements = false
    );

    // a copy of each record of a row that is longer than a page
    struct RowBuffers {
        DynamicArray<U8> partition;
        DynamicArray<U8> row;
    };

    // The same for the slots `reads` uses. The rest read as unwritten, and no elements are read.
    // @note the bodies point into pages, `source` and `buffers`
    coroutine::Task<io::RowHeader> read_row_slots(
        pager::ReadHandle tx, const schema::Table* tbl, const RowSource& source, S64 now_ms, SlotReads reads, cells::Row& row, RowBuffers& buffers
    );

    // Only the row's header, an empty one when there is no row.
    coroutine::Task<io::RowHeader> read_row_header(pager::ReadHandle tx, const RowSource& source);

    // Looks up a row and its partition; what is not stored is empty in the result.
    // @note valid until `overflow`, which holds the partition when its key is long, or the trees change
    coroutine::Task<RowSource> find_row(pager::ReadHandle tx, const schema::Table& tbl, KeyView partition_key, KeyView clustering_key, UniquePtr<U8>& overflow);

    // The slots a clustering row or a static row stores.
    bool is_regular_slot(const schema::Table* tbl, U64 slot);
    bool is_static_slot(const schema::Table* tbl, U64 slot);
    // The slots whose live cells keep a row alive: regular columns that are not dropped.
    DynamicArray<U64> liveness_slots(const schema::Table* tbl);

    // the record of a row: its regular cells. Its keys are stored only in the trees' keys
    DynamicArray<U8> encode_row(const schema::Table* tbl, const cells::Row& row, const io::RowHeader& header);
    // the record of a partition of a table with clustering keys: the page of its clustering tree,
    // then the static cells of `row` when it has any
    DynamicArray<U8> encode_partition(const schema::Table* tbl, U64 clustering_page, const cells::Row& row);

    // the rows of `partitions` within `ranges`, which must outlive the result
    coroutine::Task<RowRange> create_table_range_it(
        pager::ReadHandle tx, schema::Table* tbl, const KeyBounds& partitions, TArrayView<const KeyBounds, U64> ranges, bool reverse_clustering
    );
}
