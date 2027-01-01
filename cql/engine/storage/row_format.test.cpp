#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.bytes;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.schema;
import cql.engine.storage.row_format;
import cql.language.types;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;
using namespace cql::engine;

namespace {
    bool every_regular_slot(const schema::Table* tbl, U64 slot) {
        return tbl->cols[slot].key_kind == schema::KeyKind::None;
    }

    // PRIMARY KEY ((a, b)), and a value
    schema::Table make_table() {
        schema::Table tbl{};
        for (const char* name : {"a", "b", "v"}) {
            schema::Column col{};
            col.name = AutoString8(name);
            col.type = type::create_basic(type::Basic::text);
            push_back(tbl.cols, move(col));
        }
        for (U64 slot : {0, 1}) {
            tbl.cols[slot].key_kind = schema::KeyKind::PartitionKey;
            push_back(tbl.partition_key_col_indices, slot);
        }
        return tbl;
    }
}

TEST_CASE("a stored row splits into its parts only once its cells begin", "[cql.engine.storage.row_format]") {
    schema::Table tbl = make_table();
    cells::Row    row = cells::empty_row(3);
    row.marker        = {.ts_us = 5, .expiry_ms = 900};
    row.deletion      = {.ts_us = 4, .deleted_at_ms = 40};
    row.values[0]     = ColumnValue{AutoString8("key")};
    row.values[1]     = ColumnValue{AutoString8("")};
    row.values[2]     = ColumnValue{AutoString8("value")};
    row.cells[2]      = cells::live_cell(7, 800);

    DynamicArray<U8> stored;
    put_partition_key(stored, &tbl, row.values);
    U64 key_length = stored.length;
    put_row(stored, &tbl, row, io::make_row_header(row, {.live = true, .expiry_ms = 900}), every_regular_slot);

    Optional<RowParts> whole = split_row(reader_of({stored.ptr, stored.length}), &tbl, RowPlace::RowBlob);
    REQUIRE(whole.has_value());
    U64 cells_at = U64(whole->cells.ptr - stored.ptr);
    CHECK(remaining(whole->key) == key_length);
    CHECK(whole->header.expiry_ms == 900);
    CHECK(whole->header.marker.ts_us == 5);
    CHECK(whole->header.deletion.deleted_at_ms == 40);

    for (U64 length = 0; length < stored.length; length++) {
        CAPTURE(length);
        // @note a copy of its own, so that a sanitizer sees reads past the cut
        DynamicArray<U8> cut;
        put_bytes(cut, stored.ptr, length);
        CHECK(split_row(reader_of({cut.ptr, cut.length}), &tbl, RowPlace::RowBlob).has_value() == (length >= cells_at));
    }

    SECTION("a static blob may end after its key") {
        CHECK(split_row(reader_of({stored.ptr, key_length}), &tbl, RowPlace::StaticBlob).has_value());
        CHECK_FALSE(split_row(reader_of({stored.ptr, key_length}), &tbl, RowPlace::RowBlob).has_value());
    }

    SECTION("slots that are not wanted stay unwritten, and the rest still read") {
        U8        wanted[3] = {0, SLOT_VALUE, SLOT_VALUE};
        SlotReads reads{
            .uses = {wanted, 3}
        };
        cells::Row read = cells::empty_row(3);
        take_key_columns(whole->key, &tbl, tbl.partition_key_col_indices, reads, read);
        take_cells(*whole, &tbl, 100, false, reads, read);
        CHECK(type_matches_tag<Null>(read.values[0]));
        CHECK(get<AutoString8>(read.values[1]) == "");
        CHECK(get<AutoString8>(read.values[2]) == "value");
        CHECK(remaining(whole->cells) == 0);
    }
}
