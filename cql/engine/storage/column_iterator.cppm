export module cql.engine.storage.column_iterator;

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.pager;
import plexdb.btree;
import plexdb.blob;
import plexdb.dynamic.containers;

import cql.language.column_value;
import cql.engine.storage.io;
import cql.engine.execute.planner;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql {
    // Streams a row's column values one at a time through the read handle given to load().
    // Skipping a fixed-width column reads nothing.
    struct ColumnIterator {
    public:
        ColumnIterator() = default;

        coroutine::Task<ColumnValue> deref();
        coroutine::Task<void>        advance();

        bool operator==(const ColumnIterator& other) const {
            return (table == nullptr && other.table == nullptr) || (table == other.table && current_column_idx == other.current_column_idx);
        }
        bool operator!=(const ColumnIterator& other) const {
            return !(*this == other);
        }

        friend coroutine::Task<> load(ColumnIterator& it, pager::ReadHandle tx, const schema::Table* table, U64 page_idx, U64 static_page_idx, TArrayView<const U8, U16> ck_bytes);

        // The row and static headers load() read; check the row's for TTL expiry.
        io::RowHeader header{};
        io::RowHeader static_header{};

        // Set by deref() to the cell it just read: a tombstone or an expired cell reads as Null
        // but keeps its CellHeader here. Empty when the column has no stored cell.
        cells::CellHeader current_cell{};

        const schema::Table* table = nullptr;

        blob::BlobCursor row_cursor;
        blob::BlobCursor static_cursor; // not valid when there is no static page

        // @note a record stores only the columns the table had when it was written; later
        // columns read as absent
        U64 row_column_count    = 0;
        U64 static_column_count = 0;
        U64 current_column_idx  = 0;

        // All mask words loaded upfront in load(); safe to hold across transactions.
        DynamicArray<U64> masks;
        DynamicArray<U64> static_masks;

        // @note PK/CK values are not stored in the row blob. load() always reads PK values
        // from the static page's preamble, and decodes CK values from ck_bytes (a no-op
        // when empty). deref() returns them by key_position.
        DynamicArray<ColumnValue> injected_pk_values;
        DynamicArray<ColumnValue> injected_ck_values;

        // Set by deref() when it reads a non-null value, cleared by advance().
        // advance() skips bytes only when this is false (caller skipped deref).
        bool current_value_consumed = false;
    };

    // Reads the row blob and, when static_page_idx != 0, the static page's partition key and
    // static cells. Pass empty ck_bytes for a static-only read or a table without clustering keys.
    coroutine::Task<> load(ColumnIterator& it, pager::ReadHandle tx, const schema::Table* table, U64 page_idx, U64 static_page_idx = 0, TArrayView<const U8, U16> ck_bytes = TArrayView<const U8, U16>(nullptr, 0));

    struct ColumnRange {
        ColumnIterator start;
        ColumnIterator stop;

        ColumnIterator& begin() {
            return start;
        }
        ColumnIterator& end() {
            return stop;
        }
    };

    using PartitionBTree  = schema::PartitionBTree<pager::ReadHandle>;
    using ClusteringBTree = schema::ClusteringBTree<pager::ReadHandle>;

    // Iterates a table's rows through one transaction. Holds its own copy of the table's
    // partition tree bound to that transaction, which partition_it points at.
    struct RowIterator {
        pager::ReadHandle tx    = {};
        schema::Table*    table = nullptr;

        PartitionBTree                                          partition_btree;
        btree::Iterator<PartitionBTree, schema::PartitionEntry> partition_it;

        ClusteringBTree                       clustering_btree;
        btree::Iterator<ClusteringBTree, U64> clustering_it;
        btree::Iterator<ClusteringBTree, U64> clustering_end_it;

        bool static_only_row = false; // @note true when partition has static data but no clustering rows

        // CK iteration bounds; applied per-partition in setup_clustering_for_partition.
        planner::KeyBounds ck;

        // @note when reverse_clustering is true, clustering_end_it is rend
        // (leaf=nullptr) and the lower bound is checked on each advance.
        bool reverse_clustering = false;

        RowIterator() = default;

        RowIterator(const RowIterator&)            = delete;
        RowIterator& operator=(const RowIterator&) = delete;

        // @note re-points the iterators at this object's own trees
        RowIterator(RowIterator&& other) noexcept;
        RowIterator& operator=(RowIterator&& other) noexcept;

        coroutine::Task<ColumnRange> deref();
        coroutine::Task<void>        advance(const RowIterator& stop);
        coroutine::Task<void>        advance_partition();

        bool operator==(const RowIterator& other) const {
            assert_true(table == other.table || table == nullptr || other.table == nullptr, "invalid iterator comparison");
            return partition_it == other.partition_it;
        }
        bool operator!=(const RowIterator& other) const {
            return !(*this == other);
        }
    };

    // @note must be called after assigning it.ck_* bounds and before iteration begins
    coroutine::Task<void> apply_ck_bounds_on_clustering(RowIterator& it);

    // @note skips leading partitions whose CK range contains no rows and no static data
    coroutine::Task<void> advance_past_empty_ck_partitions(RowIterator& it, const RowIterator& stop);

    RowIterator create_table_end_it(pager::ReadHandle tx, schema::Table* table);

    coroutine::Task<RowIterator> create_table_begin_it(pager::ReadHandle tx, schema::Table* table);
    coroutine::Task<RowIterator> create_table_eq_it(pager::ReadHandle tx, schema::Table* table, TArrayView<const U8, U16> pk_key);
    coroutine::Task<RowIterator> create_table_lt_it(pager::ReadHandle tx, schema::Table* table, TArrayView<const U8, U16> pk_key);
    coroutine::Task<RowIterator> create_table_le_it(pager::ReadHandle tx, schema::Table* table, TArrayView<const U8, U16> pk_key);
    coroutine::Task<RowIterator> create_table_gt_it(pager::ReadHandle tx, schema::Table* table, TArrayView<const U8, U16> pk_key);
    coroutine::Task<RowIterator> create_table_ge_it(pager::ReadHandle tx, schema::Table* table, TArrayView<const U8, U16> pk_key);

    // The clustering key of the row `it` points at: empty for a static-only row or a table without
    // clustering keys. Valid until `it` moves.
    TArrayView<const U8, U16> clustering_key(const RowIterator& it);

    struct RowRange {
        RowIterator start;
        RowIterator stop;
    };
}
