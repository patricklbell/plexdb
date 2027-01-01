export module cql.engine.storage.row_iterator;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager;
import plexdb.btree;
import plexdb.dynamic.containers;

import cql.engine.storage.locator;
import cql.engine.storage.partition_tree;
import cql.engine.storage.records;
import cql.engine.schema;

using namespace plexdb;

export namespace cql::engine {
    // A row as its table's trees hold it. An empty key or record is not there, or not wanted.
    struct RowSource {
        KeyView      partition_columns{nullptr, 0}; // the partition key without its token
        KeyView      clustering_key{nullptr, 0};
        StoredRecord row{nullptr, 0};
        StoredRecord partition{nullptr, 0}; // in a table with clustering keys, for its static cells
    };

    // the page of the clustering tree a partition's record names
    coroutine::Task<U64> clustering_page(pager::ReadHandle tx, StoredRecord partition);
}

export namespace cql {
    using PartitionBTree = schema::PartitionBTree<pager::ReadHandle>;
    using RecordBTree    = schema::RecordBTree<pager::ReadHandle>;
    using RecordIterator = btree::Iterator<RecordBTree, engine::StoredRecord>;

    // Iterates the rows of a table's partitions that lie within `ranges`, through one transaction.
    // Holds its own copy of the table's partition tree bound to that transaction, which partition_it
    // points at.
    struct RowIterator {
        pager::ReadHandle tx    = {};
        schema::Table*    table = nullptr;

        PartitionBTree                                      partition_btree;
        engine::partition_tree::Iterator<pager::ReadHandle> partition_it;
        bool                                                single_partition = false; // ends after the partition it starts at

        // disjoint, in stored order, and read backwards when reversed
        // @note must outlive the iterator
        TArrayView<const engine::KeyBounds, U64> ranges{nullptr, 0};
        U64                                      ranges_done        = 0; // of the current partition
        bool                                     reverse_clustering = false;

        RecordBTree    clustering_btree;
        RecordIterator clustering_it;
        RecordIterator clustering_end_it; // of the current range

        bool static_only_row = false; // @note true when partition has static data but no clustering rows

        RowIterator() = default;

        RowIterator(const RowIterator&)            = delete;
        RowIterator& operator=(const RowIterator&) = delete;

        // @note re-points the iterators at this object's own trees
        RowIterator(RowIterator&& other) noexcept;
        RowIterator& operator=(RowIterator&& other) noexcept;

        coroutine::Task<void> advance(const RowIterator& stop);
        coroutine::Task<void> advance_partition(const RowIterator& stop);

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

    // the row `it` points at, valid until `it` moves
    engine::RowSource row_source(const RowIterator& it);

    struct RowRange {
        RowIterator start;
        RowIterator stop;
    };
}
