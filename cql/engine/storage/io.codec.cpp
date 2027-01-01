module;
#include <coroutine>

module cql.engine.storage.io.codec;
import cql.column_types.io;
import cql.language.codec;

import plexdb.base;
import plexdb.tagged_union;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;
import plexdb.coroutine;

import cql.language.column_value;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

namespace cql::io {
    // ========================================================================
    // row header and cells
    // ========================================================================
    bool row_is_expired(const RowHeader& h, S64 now_ms) {
        return (h.flags & ROW_EXPIRES) != 0 && h.expiry_ms <= now_ms;
    }

    template<typename T>
    static void put(Writer w, const T& v) {
        w(reinterpret_cast<const U8*>(&v), sizeof(v));
    }

    template<typename T>
    static coroutine::Task<T> take(Reader r) {
        T v{};
        co_await r(reinterpret_cast<U8*>(&v), sizeof(v));
        co_return v;
    }

    RowHeader make_row_header(const cells::Row& row, cells::Liveness liveness) {
        RowHeader h{.flags = 0, .expiry_ms = liveness.expiry_ms, .marker = row.marker, .deletion = row.deletion};
        h.flags |= liveness.live && liveness.expiry_ms != 0 ? ROW_EXPIRES : 0;
        h.flags |= cells::is_written(row.marker) ? ROW_HAS_MARKER : 0;
        h.flags |= cells::is_written(row.marker) && row.marker.expiry_ms != 0 ? ROW_MARKER_EXPIRES : 0;
        h.flags |= cells::is_written(row.deletion) ? ROW_HAS_DELETION : 0;
        return h;
    }

    void write_row_header(Writer w, const RowHeader& h) {
        put(w, h.flags);
        if ((h.flags & ROW_EXPIRES) != 0) {
            put(w, h.expiry_ms);
        }
        if ((h.flags & ROW_HAS_MARKER) != 0) {
            put(w, h.marker.ts_us);
        }
        if ((h.flags & ROW_MARKER_EXPIRES) != 0) {
            put(w, h.marker.expiry_ms);
        }
        if ((h.flags & ROW_HAS_DELETION) != 0) {
            put(w, h.deletion.ts_us);
            put(w, h.deletion.deleted_at_ms);
        }
    }

    coroutine::Task<RowHeader> read_row_header(Reader r) {
        RowHeader h{};
        h.flags = co_await take<U8>(r);
        if ((h.flags & ROW_EXPIRES) != 0) {
            h.expiry_ms = co_await take<S64>(r);
        }
        if ((h.flags & ROW_HAS_MARKER) != 0) {
            h.marker.ts_us = co_await take<S64>(r);
        }
        if ((h.flags & ROW_MARKER_EXPIRES) != 0) {
            h.marker.expiry_ms = co_await take<S64>(r);
        }
        if ((h.flags & ROW_HAS_DELETION) != 0) {
            h.deletion.ts_us         = co_await take<S64>(r);
            h.deletion.deleted_at_ms = co_await take<S64>(r);
        }
        co_return h;
    }

    // @note a cell that is neither a tombstone nor expiring stores no deletion time
    void write_cell_header(Writer w, const cells::CellHeader& c) {
        put(w, c.flags);
        put(w, c.ts_us);
        if (c.flags != 0) {
            put(w, c.dead_from_ms);
        }
    }

    coroutine::Task<cells::CellHeader> read_cell_header(Reader r) {
        cells::CellHeader c{};
        c.flags = co_await take<U8>(r);
        c.ts_us = co_await take<S64>(r);
        if (c.flags != 0) {
            c.dead_from_ms = co_await take<S64>(r);
        }
        co_return c;
    }

    void write_mask_bits(Writer w, ColumnActiveChecker is_set, U64 column_count) {
        U64 mask = 0;
        for (U64 idx = 0; idx < column_count; idx++) {
            mask |= (static_cast<U64>(is_set(idx)) << (idx % MASK_BIT_COUNT));
            if (idx % MASK_BIT_COUNT == MASK_BIT_COUNT - 1) {
                w(reinterpret_cast<const U8*>(&mask), sizeof(mask));
                mask = 0;
            }
        }
        if (column_count % MASK_BIT_COUNT != 0) {
            w(reinterpret_cast<const U8*>(&mask), sizeof(mask));
        }
    }

    bool can_write_column_value(const ColumnValue& value, const type::Type& cdtype) {
        if (type_matches_tag<type::Basic>(cdtype.value)) {
            return type_matches_tag<Null>(value) || type_matches_tag<Empty>(value) || codec::holds(value, get<type::Basic>(cdtype.value));
        }
        return visit(value, [&cdtype](const auto& v) -> bool {
            using T = Decay<decltype(v)>;
            if constexpr (IsInTypeList<T, ColumnValueBasicTypes>) {
                return false;
            } else if constexpr (SameAs<T, DynamicArray<NestedColumnValue>>) {
                return type_matches_tag<type::List>(cdtype.value) || type_matches_tag<type::Vector>(cdtype.value) || type_matches_tag<type::Tuple>(cdtype.value) || type_matches_tag<type::UdtRef>(cdtype.value);
            } else if constexpr (SameAs<T, DynamicTaggedSet<NestedColumnValue>>) {
                return type_matches_tag<type::Set>(cdtype.value);
            } else if constexpr (SameAs<T, DynamicTaggedMap<NestedColumnValue, NestedColumnValue>>) {
                return type_matches_tag<type::Map>(cdtype.value);
            } else if constexpr (SameAs<T, Null>) {
                return true;
            } else if constexpr (SameAs<T, Empty>) {
                return false;
            } else {
                static_assert(!SameAs<T, T>, "missing type case");
            }
        });
    }

    void write_column_value(DynamicArray<U8>& out, const ColumnValue& value, const type::Type& cdtype) {
        assert_true(can_write_column_value(value, cdtype), "invalid type to write for cdtype " + to_str(cdtype));
        // @note a null is recorded in the column mask and has no stored bytes
        if (!type_matches_tag<Null>(value)) {
            codec::append_stored(out, value, cdtype);
        }
    }

    void write_column_mask(Writer w, ColumnActiveChecker is_active, U64 column_count) {
        w(reinterpret_cast<const U8*>(&column_count), sizeof(column_count));
        static_assert(sizeof(column_count) == COLUMN_COUNT_BYTE_COUNT);
        write_mask_bits(w, is_active, column_count);
    }

}
