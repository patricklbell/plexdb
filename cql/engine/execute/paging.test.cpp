#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine.execute.paging;

using namespace plexdb;
using namespace cql::engine;

namespace {
    DynamicArray<U8> bytes_of(String8 s) {
        DynamicArray<U8> out;
        for (U64 i = 0; i < s.length; i++) {
            push_back(out, U8(s.data[i]));
        }
        return out;
    }

    bool same(const DynamicArray<U8>& a, const DynamicArray<U8>& b) {
        if (a.length != b.length) {
            return false;
        }
        for (U64 i = 0; i < a.length; i++) {
            if (a[i] != b[i]) {
                return false;
            }
        }
        return true;
    }
}

TEST_CASE("A paging state decodes to what was encoded", "[cql][engine][paging]") {
    PagingState state{
        .returned          = 1234567890123,
        .partition_count   = 3,
        .counted_partition = bytes_of("pk"),
        .cursor            = {.source = PageCursor::Source::Index, .inclusive = true, .partition = bytes_of("partition"), .clustering = bytes_of(""), .index_key = bytes_of("index key"), .in_position = 9},
    };
    DynamicArray<U8>      bytes   = encode_paging_state(state);
    Optional<PagingState> decoded = decode_paging_state({bytes.ptr, bytes.length});
    REQUIRE(decoded);
    CHECK(decoded->returned == state.returned);
    CHECK(decoded->partition_count == 3);
    CHECK(same(decoded->counted_partition, state.counted_partition));
    CHECK(decoded->cursor.source == PageCursor::Source::Index);
    CHECK(decoded->cursor.inclusive);
    CHECK(same(decoded->cursor.partition, state.cursor.partition));
    CHECK(decoded->cursor.clustering.length == 0);
    CHECK(same(decoded->cursor.index_key, state.cursor.index_key));
    CHECK(decoded->cursor.in_position == 9);

    SECTION("every truncation, an extension or a corrupt field is rejected") {
        for (U64 n = 0; n < bytes.length; n++) {
            CHECK_FALSE(decode_paging_state({bytes.ptr, n}));
        }
        DynamicArray<U8> longer = bytes;
        push_back(longer, U8(0));
        CHECK_FALSE(decode_paging_state({longer.ptr, longer.length}));
        DynamicArray<U8> version = bytes;
        version[0]               = 99;
        CHECK_FALSE(decode_paging_state({version.ptr, version.length}));
        // a byte string's length beyond the end of the state
        DynamicArray<U8> huge = bytes;
        huge[17]              = 0xff;
        CHECK_FALSE(decode_paging_state({huge.ptr, huge.length}));
    }
}
