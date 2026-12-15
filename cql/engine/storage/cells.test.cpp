#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.column_types;
import cql.language.types;
import cql.engine.storage.cells;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

namespace {
    constexpr U64 SLOTS  = 3;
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
        for (U64 i = 0; i < SLOTS; i++) {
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

    bool same(const cells::Row& a, const cells::Row& b) {
        bool eq = a.marker.ts_us == b.marker.ts_us && a.marker.expiry_ms == b.marker.expiry_ms
               && a.deletion.ts_us == b.deletion.ts_us && a.deletion.deleted_at_ms == b.deletion.deleted_at_ms;
        for (U64 i = 0; i < SLOTS; i++) {
            eq = eq && a.cells[i].ts_us == b.cells[i].ts_us && a.cells[i].flags == b.cells[i].flags
              && a.cells[i].dead_from_ms == b.cells[i].dead_from_ms && same_value(a.values[i], b.values[i]);
        }
        return eq;
    }

    struct Reconciler {
        type::Type                      int_type = type::create_basic(type::Basic::int_);
        DynamicArray<const type::Type*> types;

        Reconciler() {
            for (U64 i = 0; i < SLOTS; i++) {
                push_back(types, static_cast<const type::Type*>(&int_type));
            }
        }

        cells::Row operator()(cells::Row a, cells::Row b) const {
            cells::reconcile_row(a, move(b), TArrayView<const type::Type* const, U64>(types.ptr, types.length), NOW_MS);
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
    cells::expire_and_purge(row, NOW_MS, 0);
    CHECK(cells::is_tombstone(row.cells[0]));

    cells::Row older = cells::empty_row(SLOTS);
    older.cells[0]   = cells::live_cell(10);
    older.values[0]  = S32(2);
    CHECK(cells::is_tombstone(reconcile(row, older).cells[0]));

    cells::expire_and_purge(row, NOW_MS, NOW_MS);
    CHECK(!cells::is_written(row.cells[0]));
}
