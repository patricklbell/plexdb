module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.storage.column_iterator;

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.pager;
import plexdb.btree;
import plexdb.btree.types;
import plexdb.blob;
import plexdb.dynamic.containers;

import cql.engine.storage.io;
import cql.language.codec;
import cql.engine.storage.clustering_compare;
import cql.engine.storage.key;
import cql.engine.storage.partition_tree;
import cql.engine.schema;
import cql.language.types;
import cql.language.statements;

using namespace cql::column_types;

namespace cql {
    // ========================================================================
    // column iterator
    // ========================================================================

    // Reads a row header and column mask starting at `base_offset`; returns the offset of the
    // first cell.
    static coroutine::Task<U64> read_blob_header(
        blob::BlobDynamicPaged<pager::ReadHandle>& b,
        io::RowHeader&                             out_header,
        U64& out_col_count, DynamicArray<U64>& out_masks,
        U64 base_offset = 0
    ) {
        U64  off  = base_offset;
        auto r_fn = [&b, &off](U8* dst, U64 size) -> coroutine::Task<void> {
            co_await blob::get(b, dst, size, off);
            off += size;
        };
        out_header    = co_await io::read_row_header(io::to_reader(r_fn));
        out_col_count = 0;
        co_await blob::get(b, reinterpret_cast<U8*>(&out_col_count), io::COLUMN_COUNT_BYTE_COUNT, off);
        off += io::COLUMN_COUNT_BYTE_COUNT;
        U64 mask_words = ceil_div(out_col_count, io::MASK_BIT_COUNT);
        resize(out_masks, mask_words);
        if (mask_words > 0) {
            co_await blob::get(b, reinterpret_cast<U8*>(out_masks.ptr), mask_words * io::MASK_BYTE_COUNT, off);
            off += mask_words * io::MASK_BYTE_COUNT;
        }
        co_return off;
    }

    // the stored value at the cursor, advancing past it; decoded in place when it lies in one
    // page block
    static coroutine::Task<ColumnValue> read_value(blob::BlobCursor& cursor, const type::Type& type) {
        TArrayView<const U8> view = co_await blob::peek(cursor);
        U64                  size = codec::fixed_width(type);
        if (size == 0 && view.length >= codec::LENGTH_PREFIX_BYTES) {
            size = codec::stored_size(view.ptr, type);
        } else if (size == 0) {
            // @note the prefix straddles a block, so the value does too and `view` is not read again
            U8 prefix[codec::LENGTH_PREFIX_BYTES];
            co_await blob::get(cursor.blob, prefix, sizeof(prefix), cursor.offset);
            size = codec::stored_size(prefix, type);
        }
        if (view.length >= size) {
            ColumnValue v = codec::decode_stored(view.ptr, size, type);
            blob::skip(cursor, size);
            co_return v;
        }
        DynamicArray<U8> bytes;
        resize(bytes, size);
        co_await blob::read(cursor, bytes.ptr, size);
        co_return codec::decode_stored(bytes.ptr, size, type);
    }

    static coroutine::Task<void> skip_value(blob::BlobCursor& cursor, const type::Type& type) {
        U64 size = codec::fixed_width(type);
        if (size == 0) {
            U8 prefix[codec::LENGTH_PREFIX_BYTES];
            co_await blob::get(cursor.blob, prefix, sizeof(prefix), cursor.offset);
            size = codec::stored_size(prefix, type);
        }
        blob::skip(cursor, size);
    }

    static coroutine::Task<U64> elements_size(blob::BlobCursor& cursor) {
        U8 size[cells::ELEMENTS_SIZE_BYTES];
        co_await blob::get(cursor.blob, size, sizeof(size), cursor.offset);
        co_return cells::stored_elements_size(size);
    }

    static coroutine::Task<void> skip_cell(blob::BlobCursor& cursor, const type::Type& type) {
        if (type::is_multi_cell(type)) {
            blob::skip(cursor, co_await elements_size(cursor));
            co_return;
        }
        auto r_fn = [&cursor](U8* dst, U64 size) -> coroutine::Task<void> {
            co_await blob::read(cursor, dst, size);
        };
        cells::CellHeader cell = co_await io::read_cell_header(io::to_reader(r_fn));
        if (cells::has_stored_value(cell)) {
            co_await skip_value(cursor, type);
        }
    }

    // The partition-key preamble: one stored value per partition-key column, in key_position
    // order, with no mask since partition-key values are never null.
    static coroutine::Task<void> read_pk_preamble(blob::BlobCursor& cursor, const schema::Table* table, DynamicArray<ColumnValue>& out) {
        for (U64 pk_ci : table->partition_key_col_indices) {
            push_back(out, co_await read_value(cursor, table->cols[pk_ci].type));
        }
    }

    coroutine::Task<> load(ColumnIterator& it, pager::ReadHandle tx, const schema::Table* table, U64 page_idx, U64 static_page_idx, TArrayView<const U8, U16> ck_bytes) {
        it.table = table;
        assert_true(it.table->cols.length != 0, "column cannot be empty, it must at least have a PK");

        // Open cursors and read all mask words. Opens its own short transaction
        // if none is currently active; otherwise uses the caller's transaction.

        it.row_column_count    = table->cols.length;
        it.static_column_count = 0;
        it.header              = {};
        it.static_header       = {};
        it.injected_pk_values  = {};
        // @note a table without a clustering key keeps its partition key at the start of its
        // single row blob, and has no static page
        bool ck_less = !schema::has_clustering_keys(*table);
        if (page_idx != 0) {
            it.row_cursor = co_await blob::create_cursor(tx, page_idx);
            if (ck_less) {
                co_await read_pk_preamble(it.row_cursor, table, it.injected_pk_values);
            }
            U64 data_offset = co_await read_blob_header(
                it.row_cursor.blob, it.header, it.row_column_count, it.masks, it.row_cursor.offset
            );
            it.row_cursor.offset = data_offset;
        }

        if (static_page_idx != 0 && !ck_less) {
            it.static_cursor = co_await blob::create_cursor(tx, static_page_idx);
            // Every live partition's static page starts with a partition-key preamble (one
            // io::write_column_value cell per partition-key column, in key_position order, no
            // mask — pk values are never null). The static-row-header section (RowHeader +
            // masks + static column cells) follows only when the table has static columns.
            co_await read_pk_preamble(it.static_cursor, table, it.injected_pk_values);
            // The static-row-header section is only present when rewrite_static wrote one
            // (i.e. the partition has at least one present static value) — detect that from
            // the blob's actual size rather than the table's schema, since a partition with
            // no static values ever set has a static page holding only the pk preamble.
            if (it.static_cursor.offset < it.static_cursor.blob.size_bytes) {
                U64 static_data_offset = co_await read_blob_header(
                    it.static_cursor.blob, it.static_header, it.static_column_count, it.static_masks, it.static_cursor.offset
                );
                it.static_cursor.offset = static_data_offset;
            }
        }

        // Empty for clustering-less tables (decode_clustering is then a no-op) or when the
        // caller only wants the static/pk-preamble portion, not a specific clustering row.
        it.injected_ck_values     = key::decode_clustering(*table, ck_bytes);
        it.current_column_idx     = 0;
        it.current_value_consumed = false;
    }

    static bool current_is_static(const ColumnIterator& it) {
        return blob::valid(it.static_cursor) && it.table->cols[it.current_column_idx].is_static;
    }

    static bool current_is_null(const ColumnIterator& it) {
        bool                     is_static = current_is_static(it);
        U64                      word      = it.current_column_idx / io::MASK_BIT_COUNT;
        U64                      bit       = it.current_column_idx % io::MASK_BIT_COUNT;
        const DynamicArray<U64>& masks     = is_static ? it.static_masks : it.masks;
        U64                      stored    = is_static ? it.static_column_count : it.row_column_count;
        return it.current_column_idx >= stored || word >= masks.length || !(masks[word] & (1_u64 << bit));
    }

    coroutine::Task<ColumnValue> ColumnIterator::deref() {
        ZoneScopedN("it::column_read");
        assert_true(this->table != nullptr, "cannot dereference an end iterator, this should never happen!");
        this->current_cell = {};
        clear(this->current_elements);

        if (this->current_column_idx >= this->table->cols.length) {
            co_return ColumnValue{Null{}};
        }

        if (current_is_null(*this)) {
            const schema::Column& col = this->table->cols[this->current_column_idx];
            if (col.key_kind == schema::KeyKind::PartitionKey && col.key_position < this->injected_pk_values.length) {
                this->current_value_consumed = true;
                co_return this->injected_pk_values[col.key_position];
            }
            if (col.key_kind == schema::KeyKind::ClusteringKey && col.key_position < this->injected_ck_values.length) {
                this->current_value_consumed = true;
                co_return this->injected_ck_values[col.key_position];
            }
            co_return ColumnValue{Null{}};
        }

        blob::BlobCursor& cursor = current_is_static(*this) ? this->static_cursor : this->row_cursor;
        const type::Type& type   = this->table->cols[this->current_column_idx].type;
        if (type::is_multi_cell(type)) {
            resize(this->current_elements, co_await elements_size(cursor));
            co_await blob::read(cursor, this->current_elements.ptr, this->current_elements.length);
            cells::Assembled assembled   = cells::assemble_stored_elements(this->current_elements.ptr, type, S64(os::unix_ms_now()));
            this->current_cell           = assembled.cell;
            this->current_value_consumed = true;
            co_return move(assembled.value);
        }
        auto r_fn = [&cursor](U8* dst, U64 size) -> coroutine::Task<void> {
            co_await blob::read(cursor, dst, size);
        };
        this->current_cell           = co_await io::read_cell_header(io::to_reader(r_fn));
        this->current_value_consumed = true;
        if (cells::is_tombstone(this->current_cell)) {
            co_return ColumnValue{Null{}};
        }
        ColumnValue result = cells::has_stored_value(this->current_cell) ? co_await read_value(cursor, type) : ColumnValue{Empty{}};
        // @note an expired cell reads as absent
        if (!cells::is_live(this->current_cell, S64(os::unix_ms_now()))) {
            co_return ColumnValue{Null{}};
        }
        co_return result;
    }

    coroutine::Task<void> ColumnIterator::advance() {
        assert_true(this->table != nullptr, "cannot advance end iterator");

        if (this->current_column_idx >= this->table->cols.length) {
            this->table = nullptr;
            co_return;
        }

        if (!current_is_null(*this) && !this->current_value_consumed) {
            co_await skip_cell(current_is_static(*this) ? this->static_cursor : this->row_cursor, this->table->cols[this->current_column_idx].type);
        }
        this->current_value_consumed = false;
        this->current_column_idx++;

        if (this->current_column_idx >= this->table->cols.length) {
            this->table = nullptr;
        }
    }

    // ========================================================================
    // row iterator
    // ========================================================================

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

    coroutine::Task<ColumnRange> RowIterator::deref() {
        auto           partition_entry = engine::partition_tree::entry_of(partition_it);
        ColumnIterator col_it;
        if (schema::has_clustering_keys(*table)) {
            if (static_only_row) {
                co_await load(col_it, this->tx, this->table, 0, partition_entry.static_page);
            } else {
                co_await load(col_it, this->tx, this->table, *clustering_it, partition_entry.static_page, clustering_it.key());
            }
        } else {
            co_await load(col_it, this->tx, this->table, partition_entry.data_page, partition_entry.static_page);
        }
        co_return ColumnRange{
            .start = move(col_it),
            .stop  = ColumnIterator{},
        };
    }

    TArrayView<const U8, U16> clustering_key(const RowIterator& it) {
        if (!schema::has_clustering_keys(*it.table) || it.static_only_row) {
            return {nullptr, 0};
        }
        return it.clustering_it.key();
    }

    static coroutine::Task<void> leave_partition(RowIterator& it) {
        if (it.single_partition) {
            it.partition_it = btree::end<schema::PartitionEntry>(it.partition_btree);
        } else {
            co_await it.partition_it.advance();
        }
    }

    static const engine::KeyBounds& current_range(const RowIterator& it) {
        return it.ranges[it.reverse_clustering ? it.ranges.length - 1 - it.ranges_done : it.ranges_done];
    }

    static void leave_range(RowIterator& it) {
        it.clustering_it     = btree::end<U64>(it.clustering_btree);
        it.clustering_end_it = btree::end<U64>(it.clustering_btree);
    }

    static coroutine::Task<void> enter_range(RowIterator& it) {
        using btree::SearchStrategy;
        const engine::KeyBounds& range = current_range(it);
        ClusteringBTree&         tree  = it.clustering_btree;
        if (range.is_equality) {
            it.clustering_it     = co_await btree::find_it<U64, SearchStrategy::RequireEquality>(tree, range.begin);
            it.clustering_end_it = btree::end<U64>(tree);
            co_return;
        }
        if (it.reverse_clustering) {
            if (!range.has_end) {
                it.clustering_it = co_await btree::rbegin<U64>(tree);
            } else if (range.end_inclusive) {
                it.clustering_it = co_await btree::find_it<U64, SearchStrategy::LastLessEqual>(tree, range.end);
            } else {
                it.clustering_it = co_await btree::find_it<U64, SearchStrategy::LastLess>(tree, range.end);
            }
            if (!range.has_begin) {
                it.clustering_end_it = btree::rend<U64>(tree);
            } else if (range.begin_inclusive) {
                it.clustering_end_it = co_await btree::find_it<U64, SearchStrategy::LastLess>(tree, range.begin);
            } else {
                it.clustering_end_it = co_await btree::find_it<U64, SearchStrategy::LastLessEqual>(tree, range.begin);
            }
            it.clustering_it.reverse     = true;
            it.clustering_end_it.reverse = true;
        } else {
            if (!range.has_begin) {
                it.clustering_it = co_await btree::begin<U64>(tree);
            } else if (range.begin_inclusive) {
                it.clustering_it = co_await btree::find_it<U64, SearchStrategy::FirstGreaterEqual>(tree, range.begin);
            } else {
                it.clustering_it = co_await btree::find_it<U64, SearchStrategy::FirstGreater>(tree, range.begin);
            }
            if (!range.has_end) {
                it.clustering_end_it = btree::end<U64>(tree);
            } else if (range.end_inclusive) {
                it.clustering_end_it = co_await btree::find_it<U64, SearchStrategy::FirstGreater>(tree, range.end);
            } else {
                it.clustering_end_it = co_await btree::find_it<U64, SearchStrategy::FirstGreaterEqual>(tree, range.end);
            }
        }
        // bounds that cross select nothing, though the start then lies past the end
        const clustering_compare::ClusteringKeyComparator compare = schema::make_clustering_key_policy(*it.table).comparator;
        if (it.clustering_it == btree::end<U64>(tree) || !engine::within(range, it.clustering_it.key(), compare)) {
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
            const schema::PartitionEntry entry = engine::partition_tree::entry_of(it.partition_it);
            it.clustering_btree                = ClusteringBTree{
                it.tx, entry.data_page, schema::make_clustering_key_policy(*it.table), btree::FixedValuePolicy<sizeof(U64)>{}
            };
            it.ranges_done     = 0;
            it.static_only_row = false;
            co_await enter_next_range(it);
            if (it.clustering_it != it.clustering_end_it) {
                co_return;
            }
            // @note a static row has no clustering key, so no restriction of the key selects it
            if (it.ranges.length == 1 && !engine::is_bounded(it.ranges[0]) && entry.static_page != 0) {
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
        it.partition_it    = btree::end<schema::PartitionEntry>(it.partition_btree);
        return it;
    }
}
