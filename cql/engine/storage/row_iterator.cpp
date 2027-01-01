module;
#include <coroutine>

module cql.engine.storage.row_iterator;

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.pager;
import plexdb.btree;
import plexdb.btree.types;
import plexdb.dynamic.containers;

import cql.engine.storage.clustering_compare;
import cql.engine.storage.key;
import cql.engine.storage.partition_tree;
import cql.engine.schema;

namespace cql::engine {
    // @note the page comes first in the record
    coroutine::Task<U64> clustering_page(pager::ReadHandle tx, StoredRecord partition) {
        co_return os::memory_cast<U64>((co_await load_record_head(tx, partition)).ptr);
    }
}

namespace cql {
    // iterators moved along with their trees must point at the destination's copies
    static void fix_btree_ptrs(RowIterator& dst, const RowIterator& src) {
        if (dst.partition_it.btree == &src.partition_btree) {
            dst.partition_it.btree = &dst.partition_btree;
        }
        if (dst.clustering_it.btree == &src.clustering_btree) {
            dst.clustering_it.btree = &dst.clustering_btree;
        }
        if (dst.clustering_end_it.btree == &src.clustering_btree) {
            dst.clustering_end_it.btree = &dst.clustering_btree;
        }
    }

    RowIterator::RowIterator(RowIterator&& other) noexcept
        : tx(other.tx)
        , table(other.table)
        , partition_btree(other.partition_btree)
        , partition_it(move(other.partition_it))
        , single_partition(other.single_partition)
        , ranges(other.ranges)
        , ranges_done(other.ranges_done)
        , reverse_clustering(other.reverse_clustering)
        , clustering_btree(other.clustering_btree)
        , clustering_it(move(other.clustering_it))
        , clustering_end_it(move(other.clustering_end_it))
        , static_only_row(other.static_only_row) {
        fix_btree_ptrs(*this, other);
    }

    RowIterator& RowIterator::operator=(RowIterator&& other) noexcept {
        if (this != &other) {
            tx                 = other.tx;
            table              = other.table;
            partition_btree    = other.partition_btree;
            partition_it       = move(other.partition_it);
            single_partition   = other.single_partition;
            ranges             = other.ranges;
            ranges_done        = other.ranges_done;
            reverse_clustering = other.reverse_clustering;
            clustering_btree   = other.clustering_btree;
            clustering_it      = move(other.clustering_it);
            clustering_end_it  = move(other.clustering_end_it);
            static_only_row    = other.static_only_row;
            fix_btree_ptrs(*this, other);
        }
        return *this;
    }

    TArrayView<const U8, U16> clustering_key(const RowIterator& it) {
        if (!schema::has_clustering_keys(*it.table) || it.static_only_row) {
            return {nullptr, 0};
        }
        return it.clustering_it.key();
    }

    engine::RowSource row_source(const RowIterator& it) {
        namespace partition_tree     = engine::partition_tree;
        engine::KeyView      value   = *it.partition_it;
        engine::KeyView      columns = partition_tree::stored_columns(value);
        engine::StoredRecord record  = partition_tree::stored_record(value);
        if (!schema::has_clustering_keys(*it.table)) {
            return {.partition_columns = columns, .row = record};
        }
        engine::RowSource source{.partition_columns = columns, .partition = record};
        if (!it.static_only_row) {
            source.clustering_key = it.clustering_it.key();
            source.row            = *it.clustering_it;
        }
        return source;
    }

    static coroutine::Task<void> leave_partition(RowIterator& it) {
        if (it.single_partition) {
            it.partition_it = btree::end<engine::KeyView>(it.partition_btree);
        } else {
            co_await it.partition_it.advance();
        }
    }

    static const engine::KeyBounds& current_range(const RowIterator& it) {
        return it.ranges[it.reverse_clustering ? it.ranges.length - 1 - it.ranges_done : it.ranges_done];
    }

    static void leave_range(RowIterator& it) {
        it.clustering_it     = btree::end<engine::StoredRecord>(it.clustering_btree);
        it.clustering_end_it = btree::end<engine::StoredRecord>(it.clustering_btree);
    }

    static coroutine::Task<void> enter_range(RowIterator& it) {
        using btree::SearchStrategy;
        const engine::KeyBounds& range = current_range(it);
        RecordBTree&             tree  = it.clustering_btree;
        if (range.is_equality) {
            it.clustering_it     = co_await btree::find_it<engine::StoredRecord, SearchStrategy::RequireEquality>(tree, range.begin);
            it.clustering_end_it = btree::end<engine::StoredRecord>(tree);
            co_return;
        }
        if (it.reverse_clustering) {
            if (!range.has_end) {
                it.clustering_it = co_await btree::rbegin<engine::StoredRecord>(tree);
            } else if (range.end_inclusive) {
                it.clustering_it = co_await btree::find_it<engine::StoredRecord, SearchStrategy::LastLessEqual>(tree, range.end);
            } else {
                it.clustering_it = co_await btree::find_it<engine::StoredRecord, SearchStrategy::LastLess>(tree, range.end);
            }
            if (!range.has_begin) {
                it.clustering_end_it = btree::rend<engine::StoredRecord>(tree);
            } else if (range.begin_inclusive) {
                it.clustering_end_it = co_await btree::find_it<engine::StoredRecord, SearchStrategy::LastLess>(tree, range.begin);
            } else {
                it.clustering_end_it = co_await btree::find_it<engine::StoredRecord, SearchStrategy::LastLessEqual>(tree, range.begin);
            }
            it.clustering_it.reverse     = true;
            it.clustering_end_it.reverse = true;
        } else {
            if (!range.has_begin) {
                it.clustering_it = co_await btree::begin<engine::StoredRecord>(tree);
            } else if (range.begin_inclusive) {
                it.clustering_it = co_await btree::find_it<engine::StoredRecord, SearchStrategy::FirstGreaterEqual>(tree, range.begin);
            } else {
                it.clustering_it = co_await btree::find_it<engine::StoredRecord, SearchStrategy::FirstGreater>(tree, range.begin);
            }
            if (!range.has_end) {
                it.clustering_end_it = btree::end<engine::StoredRecord>(tree);
            } else if (range.end_inclusive) {
                it.clustering_end_it = co_await btree::find_it<engine::StoredRecord, SearchStrategy::FirstGreater>(tree, range.end);
            } else {
                it.clustering_end_it = co_await btree::find_it<engine::StoredRecord, SearchStrategy::FirstGreaterEqual>(tree, range.end);
            }
        }
        // bounds that cross select nothing, though the start then lies past the end
        const clustering_compare::ClusteringKeyComparator compare = schema::make_clustering_key_policy(*it.table).comparator;
        if (it.clustering_it == btree::end<engine::StoredRecord>(tree) || !engine::within(range, it.clustering_it.key(), compare)) {
            leave_range(it);
        }
    }

    // enters the first of the partition's remaining ranges that has a row
    static coroutine::Task<void> enter_next_range(RowIterator& it) {
        leave_range(it);
        while (it.ranges_done < it.ranges.length && it.clustering_it == it.clustering_end_it) {
            co_await enter_range(it);
            it.ranges_done += U64(it.clustering_it == it.clustering_end_it);
        }
    }

    coroutine::Task<void> find_first_row(RowIterator& it, const RowIterator& stop) {
        if (!schema::has_clustering_keys(*it.table)) {
            co_return;
        }
        while (it != stop) {
            it.clustering_btree = schema::clustering_btree(*it.table, it.tx, co_await engine::clustering_page(it.tx, engine::partition_tree::stored_record(*it.partition_it)));
            it.ranges_done      = 0;
            it.static_only_row  = false;
            co_await enter_next_range(it);
            if (it.clustering_it != it.clustering_end_it) {
                co_return;
            }
            // @note a static row has no clustering key, so no restriction of the key selects it
            if (it.ranges.length == 1 && !engine::is_bounded(it.ranges[0])) {
                it.static_only_row = true;
                co_return;
            }
            co_await leave_partition(it);
        }
    }

    coroutine::Task<void> RowIterator::advance(const RowIterator& stop) {
        if (schema::has_clustering_keys(*table) && !static_only_row) {
            if (current_range(*this).is_equality) {
                leave_range(*this);
            } else {
                co_await clustering_it.advance();
            }
            if (clustering_it != clustering_end_it) {
                co_return;
            }
            ranges_done++;
            co_await enter_next_range(*this);
            if (clustering_it != clustering_end_it) {
                co_return;
            }
        }
        co_await advance_partition(stop);
    }

    coroutine::Task<void> RowIterator::advance_partition(const RowIterator& stop) {
        co_await leave_partition(*this);
        co_await find_first_row(*this, stop);
    }

    RowIterator create_table_end_it(pager::ReadHandle tx, schema::Table* table) {
        RowIterator it;
        it.tx              = tx;
        it.partition_btree = schema::partition_btree(*table, tx);
        it.table           = table;
        it.partition_it    = btree::end<engine::KeyView>(it.partition_btree);
        return it;
    }
}
