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
    // row metadata
    // ========================================================================
    void write_row_metadata(Writer w, const RowMetadata& m) {
        w(reinterpret_cast<const U8*>(&m.flags), sizeof(m.flags));
        w(reinterpret_cast<const U8*>(&m.expiry_unix_ms), sizeof(m.expiry_unix_ms));
        if ((m.flags & ROW_FLAG_MARKER_TTL) != 0) {
            w(reinterpret_cast<const U8*>(&m.marker_expiry_unix_ms), sizeof(m.marker_expiry_unix_ms));
        }
    }

    void write_cell_metadata(Writer w, const CellMetadata& m) {
        w(reinterpret_cast<const U8*>(&m.flags), sizeof(m.flags));
        if (cell_has_ttl(m)) {
            w(reinterpret_cast<const U8*>(&m.expiry_unix_ms), sizeof(m.expiry_unix_ms));
        }
        if (cell_has_writetime(m)) {
            w(reinterpret_cast<const U8*>(&m.writetime_us), sizeof(m.writetime_us));
        }
    }

    coroutine::Task<CellMetadata> read_cell_metadata(Reader r) {
        CellMetadata m;
        co_await r(reinterpret_cast<U8*>(&m.flags), sizeof(m.flags));
        if (cell_has_ttl(m)) {
            co_await r(reinterpret_cast<U8*>(&m.expiry_unix_ms), sizeof(m.expiry_unix_ms));
        }
        if (cell_has_writetime(m)) {
            co_await r(reinterpret_cast<U8*>(&m.writetime_us), sizeof(m.writetime_us));
        }
        co_return m;
    }

    coroutine::Task<void> skip_cell_metadata(Reader r, U8 flags) {
        U64 to_skip = 0;
        if ((flags & CELL_FLAG_HAS_TTL) != 0) {
            to_skip += sizeof(S64);
        }
        if ((flags & CELL_FLAG_HAS_WRITETIME) != 0) {
            to_skip += sizeof(S64);
        }
        if (to_skip > 0) {
            co_await r(nullptr, to_skip);
        }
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
            return type_matches_tag<Null>(value) || codec::holds(value, get<type::Basic>(cdtype.value));
        }
        return visit(value, [&cdtype](const auto& v) -> bool {
            using T = Decay<decltype(v)>;
            if constexpr (IsInTypeList<T, ColumnValueBasicTypes>) {
                return false;
            } else if constexpr (SameAs<T, DynamicArray<NestedColumnValue>>) {
                return type_matches_tag<type::List>(cdtype.value) || type_matches_tag<type::Vector>(cdtype.value) || type_matches_tag<type::Tuple>(cdtype.value) || type_matches_tag<type::UdtRef>(cdtype.value);
            } else if constexpr (SameAs<T, DynamicSet<NestedColumnValue>>) {
                return type_matches_tag<type::Set>(cdtype.value);
            } else if constexpr (SameAs<T, DynamicMap<NestedColumnValue, NestedColumnValue>>) {
                return type_matches_tag<type::Map>(cdtype.value);
            } else if constexpr (SameAs<T, Null>) {
                return true;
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
