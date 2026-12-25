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
import cql.engine.storage.locator;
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

        friend coroutine::Task<> load(ColumnIterator& it, pager::ReadHandle tx, const schema::Table* table, U64 page_idx, U64 static_page_idx, TArrayView<const U8, U16> ck_bytes);

        // The row and static headers load() read; check the row's for TTL expiry.
        io::RowHeader header{};
        io::RowHeader static_header{};

        // Set by deref() to the cell it just read: a tombstone or an expired cell reads as Null
        // but keeps its CellHeader here. Empty when the column has no stored cell.
        cells::CellHeader current_cell{};
        // The stored elements deref() read, for a multi-cell column that has any; else empty.
        DynamicArray<U8> current_elements;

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

    // Iterates the rows of a table's partitions that lie within `ranges`, through one transaction.
    // Holds its own copy of the table's partition tree bound to that transaction, which partition_it
    // points at.
    struct RowIterator {
        pager::ReadHandle tx    = {};
        schema::Table*    table = nullptr;

        PartitionBTree                                          partition_btree;
        btree::Iterator<PartitionBTree, schema::PartitionEntry> partition_it;
        bool                                                    single_partition = false; // ends after the partition it starts at

        // disjoint, in stored order, and read backwards when reversed
        // @note must outlive the iterator
        TArrayView<const engine::KeyBounds, U64> ranges{nullptr, 0};
        U64                                      ranges_done        = 0; // of the current partition
        bool                                     reverse_clustering = false;

        ClusteringBTree                       clustering_btree;
        btree::Iterator<ClusteringBTree, U64> clustering_it;
        btree::Iterator<ClusteringBTree, U64> clustering_end_it; // of the current range

        bool static_only_row = false; // @note true when partition has static data but no clustering rows

        RowIterator() = default;

        RowIterator(const RowIterator&)            = delete;
        RowIterator& operator=(const RowIterator&) = delete;

        // @note re-points the iterators at this object's own trees
        RowIterator(RowIterator&& other) noexcept;
        RowIterator& operator=(RowIterator&& other) noexcept;

        coroutine::Task<ColumnRange> deref();
        coroutine::Task<void>        advance(const RowIterator& stop);
        coroutine::Task<void>        advance_partition(const RowIterator& stop);

        bool operator==(const RowIterator& other) const {
            assert_true(table == other.table || table == nullptr || other.table == nullptr, "invalid iterator comparison");
            return partition_it == other.partition_it;
        }
    };

    // past the last partition
    RowIterator create_table_end_it(pager::ReadHandle tx, schema::Table* table);

    // moves from the start of the partition `it` is at to the first row before `stop`
    coroutine::Task<void> find_first_row(RowIterator& it, const RowIterator& stop);

    // The clustering key of the row `it` points at: empty for a static-only row or a table without
    // clustering keys. Valid until `it` moves.
    TArrayView<const U8, U16> clustering_key(const RowIterator& it);

    struct RowRange {
        RowIterator start;
        RowIterator stop;
    };
}
