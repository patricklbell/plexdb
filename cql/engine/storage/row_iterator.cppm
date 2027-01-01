export module cql.engine.storage.row_iterator;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager;
import plexdb.btree;
import plexdb.dynamic.containers;

import cql.engine.storage.locator;
import cql.engine.schema;

using namespace plexdb;

export namespace cql::engine {
    // The pages that hold a row and its partition's static cells; 0 when there is none.
    struct RowLocation {
        U64                       row_page    = 0;
        U64                       static_page = 0;
        TArrayView<const U8, U16> clustering{nullptr, 0}; // its encoded clustering key
    };
}

export namespace cql {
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

    // where the row `it` points at is stored
    engine::RowLocation row_location(const RowIterator& it);

    struct RowRange {
        RowIterator start;
        RowIterator stop;
    };
}
