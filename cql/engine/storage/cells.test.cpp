#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.bytes;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.tagged_union;

import cql.column_types;
import cql.language.types;
import cql.engine.storage.cells;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

namespace {
    constexpr U64 SLOTS  = 4;
    constexpr U64 MAP    = 3; // the slot that holds a map<int, int>
    constexpr S64 NOW_MS = 1000;

    struct Random {
        U64 state;

        U64 next(U64 bound) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            return state % bound;
        }
    };

    // Timestamps and values drawn from small ranges, so that ties are common.
    cells::Row random_row(Random& r) {
        cells::Row row = cells::empty_row(SLOTS);
        if (r.next(3) == 0) {
            row.marker = cells::RowMarker{.ts_us = S64(r.next(5)), .expiry_ms = r.next(4) == 0 ? S64(NOW_MS + 1 - S64(r.next(3))) : 0};
        }
        if (r.next(4) == 0) {
            row.deletion = cells::Deletion{.ts_us = S64(r.next(5)), .deleted_at_ms = S64(r.next(3))};
        }
        if (r.next(4) == 0) {
            row.elements[MAP].deletion = cells::Deletion{.ts_us = S64(r.next(5)), .deleted_at_ms = S64(r.next(3))};
        }
        for (S32 key = 0; key < 3; key++) {
            if (r.next(3) == 0) {
                continue;
            }
            bool        live = r.next(3) != 0;
            ColumnValue value{Null{}};
            if (live) {
                value = S32(r.next(3));
            }
            push_back(row.elements[MAP].cells, cells::ElementCell{
                                                   .path  = cells::key_path(key, type::create_basic(type::Basic::int_)),
                                                   .cell  = live ? cells::live_cell(S64(r.next(5)), r.next(3) == 0 ? NOW_MS + S64(r.next(3)) : 0) : cells::tombstone_cell(S64(r.next(5)), S64(r.next(3))),
                                                   .value = move(value),
                                               });
        }
        for (U64 i = 0; i < MAP; i++) {
            switch (r.next(4)) {
                case 0:
                    break;
                case 1:
                    row.cells[i] = cells::tombstone_cell(S64(r.next(5)), S64(r.next(3)));
                    break;
                default:
                    row.cells[i]  = cells::live_cell(S64(r.next(5)), r.next(3) == 0 ? NOW_MS + S64(r.next(3)) : 0);
                    row.values[i] = S32(r.next(3));
                    break;
            }
        }
        return row;
    }

    bool same_value(const ColumnValue& a, const ColumnValue& b) {
        if (type_matches_tag<Null>(a) || type_matches_tag<Null>(b)) {
            return type_matches_tag<Null>(a) == type_matches_tag<Null>(b);
        }
        return get<S32>(a) == get<S32>(b);
    }

    bool same_header(const cells::CellHeader& a, const cells::CellHeader& b) {
        return a.ts_us == b.ts_us && a.flags == b.flags && a.dead_from_ms == b.dead_from_ms;
    }

    bool same_elements(const cells::Elements& a, const cells::Elements& b) {
        bool eq = a.deletion.ts_us == b.deletion.ts_us && a.deletion.deleted_at_ms == b.deletion.deleted_at_ms && a.cells.length == b.cells.length;
        for (U64 i = 0; eq && i < a.cells.length; i++) {
            eq = a.cells[i].path == b.cells[i].path && same_header(a.cells[i].cell, b.cells[i].cell) && same_value(a.cells[i].value, b.cells[i].value);
        }
        return eq;
    }

    bool same(const cells::Row& a, const cells::Row& b) {
        bool eq = a.marker.ts_us == b.marker.ts_us && a.marker.expiry_ms == b.marker.expiry_ms
               && a.deletion.ts_us == b.deletion.ts_us && a.deletion.deleted_at_ms == b.deletion.deleted_at_ms;
        for (U64 i = 0; i < SLOTS; i++) {
            eq = eq && same_header(a.cells[i], b.cells[i]) && same_elements(a.elements[i], b.elements[i]) && (i == MAP || same_value(a.values[i], b.values[i]));
        }
        return eq;
    }

    struct Reconciler {
        type::Type                      int_type = type::create_basic(type::Basic::int_);
        type::Type                      map_type = type::create_map(type::create_basic(type::Basic::int_), type::create_basic(type::Basic::int_));
        DynamicArray<const type::Type*> types;

        Reconciler() {
            for (U64 i = 0; i < SLOTS; i++) {
                push_back(types, static_cast<const type::Type*>(i == MAP ? &map_type : &int_type));
            }
        }

        cells::SlotTypes slot_types() const {
            return {types.ptr, types.length};
        }

        cells::Row operator()(cells::Row a, cells::Row b) const {
            cells::reconcile_row(a, move(b), slot_types(), NOW_MS);
            return a;
        }
    };
}

TEST_CASE("merging rows is commutative, associative and idempotent", "[cql][cells]") {
    Reconciler reconcile;
    Random     r{.state = 0x9e3779b97f4a7c15ULL};
    for (int i = 0; i < 2000; i++) {
        cells::Row a = random_row(r);
        cells::Row b = random_row(r);
        cells::Row c = random_row(r);
        CHECK(same(reconcile(a, b), reconcile(b, a)));
        CHECK(same(reconcile(reconcile(a, b), c), reconcile(a, reconcile(b, c))));
        cells::Row ab = reconcile(a, b);
        CHECK(same(reconcile(ab, ab), ab));
        CHECK(same(reconcile(ab, b), ab));
    }
}

TEST_CASE("a deletion shadows writes at or before its timestamp", "[cql][cells]") {
    Reconciler reconcile;
    cells::Row row = cells::empty_row(SLOTS);
    row.marker     = cells::RowMarker{.ts_us = 10, .expiry_ms = 0};
    row.cells[0]   = cells::live_cell(10);
    row.values[0]  = S32(1);
    row.cells[1]   = cells::live_cell(30);
    row.values[1]  = S32(2);

    cells::Row deletion = cells::empty_row(SLOTS);
    deletion.deletion   = cells::Deletion{.ts_us = 20, .deleted_at_ms = 0};
    cells::Row merged   = reconcile(row, deletion);
    CHECK(!cells::is_written(merged.marker));
    CHECK(!cells::is_written(merged.cells[0]));
    CHECK(get<S32>(merged.values[1]) == 2);
    CHECK(merged.deletion.ts_us == 20);
}

TEST_CASE("an expired cell becomes a tombstone that still shadows older writes", "[cql][cells]") {
    Reconciler reconcile;
    cells::Row row = cells::empty_row(SLOTS);
    row.cells[0]   = cells::live_cell(20, NOW_MS - 1);
    row.values[0]  = S32(1);
    cells::expire_and_purge(row, reconcile.slot_types(), NOW_MS, 0);
    CHECK(cells::is_tombstone(row.cells[0]));

    cells::Row older = cells::empty_row(SLOTS);
    older.cells[0]   = cells::live_cell(10);
    older.values[0]  = S32(2);
    CHECK(cells::is_tombstone(reconcile(row, older).cells[0]));

    cells::expire_and_purge(row, reconcile.slot_types(), NOW_MS, NOW_MS);
    CHECK(!cells::is_written(row.cells[0]));
}

TEST_CASE("elements survive being stored", "[cql][cells]") {
    Reconciler reconcile;
    Random     r{.state = 0x2545f4914f6cdd1dULL};
    for (int i = 0; i < 200; i++) {
        cells::Elements  elements = random_row(r).elements[MAP];
        DynamicArray<U8> stored;
        cells::append_elements(stored, elements, reconcile.map_type);
        ByteReader r    = reader_of({stored.ptr, stored.length});
        ByteReader body = cells::take_elements(r);
        CHECK(remaining(r) == 0);
        CHECK(same_elements(cells::decode_elements(body, reconcile.map_type), elements));
        cells::Assembled assembled = cells::assemble_stored_elements(body, reconcile.map_type, NOW_MS);
        CHECK(same_header(assembled.cell, cells::assemble_elements(elements, reconcile.map_type, NOW_MS).cell));
    }
}

TEST_CASE("list positions keep the order elements were added in", "[cql][cells]") {
    DynamicArray<U8> first  = cells::appended_path();
    DynamicArray<U8> second = cells::appended_path();
    DynamicArray<U8> before = cells::prepended_path();
    DynamicArray<U8> ahead  = cells::prepended_path();
    CHECK(os::memory_compare(first.ptr, second.ptr, first.length) < 0);
    CHECK(os::memory_compare(before.ptr, first.ptr, first.length) < 0);
    CHECK(os::memory_compare(ahead.ptr, before.ptr, first.length) < 0);
}

TEST_CASE("equal keys of a client's value become one element, the greater value", "[cql][cells]") {
    const type::Type decimal = type::create_basic(type::Basic::decimal);
    const type::Type map     = type::create_map(decimal, type::create_basic(type::Basic::int_));
    // a client may send both, 1.0 and 1.00
    DynamicTaggedMap<NestedColumnValue, NestedColumnValue> sent;
    insert(sent, NestedColumnValue{
                     Decimal{.scale = 1, .unscaled = {.magnitude = {10}}}
    },
           NestedColumnValue{S32(3)});
    insert(sent, NestedColumnValue{
                     Decimal{.scale = 2, .unscaled = {.magnitude = {100}}}
    },
           NestedColumnValue{S32(4)});
    cells::Elements elements = cells::elements_of(ColumnValue{move(sent)}, map, cells::live_cell(1, 0));
    REQUIRE(elements.cells.length == 1);
    CHECK(get<S32>(elements.cells[0].value) == 4);
}

TEST_CASE("timestamp ties go to the greater bytes, not the longer value", "[cql][cells]") {
    const type::Type        text = type::create_basic(type::Basic::text);
    const cells::CellHeader cell = cells::live_cell(1, 0);
    CHECK(cells::cell_wins(cell, "b"_as, cell, "aa"_as, text, NOW_MS));
    CHECK_FALSE(cells::cell_wins(cell, "aa"_as, cell, "b"_as, text, NOW_MS));
    CHECK(cells::cell_wins(cell, "aa"_as, cell, "a"_as, text, NOW_MS));
}
