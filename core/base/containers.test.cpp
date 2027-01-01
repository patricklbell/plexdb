#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.test.throwing_asserts;

using namespace plexdb;

// @note also asserts in release builds
TEST_CASE("adding to a full fixed-size container asserts", "[plexdb.containers]") {
    ThrowingAsserts throwing;

    SECTION("capped array, push_back") {
        CappedArray<U32, 2> array{1_u32, 2_u32};
        REQUIRE_THROWS_AS(push_back(array, 3_u32), AssertFailed);
        CHECK(array.cap == 2);
    }
    SECTION("capped array, emplace_back") {
        CappedArray<U32, 2> array{1_u32, 2_u32};
        REQUIRE_THROWS_AS(emplace_back(array, 3_u32), AssertFailed);
        CHECK(array.cap == 2);
    }
    SECTION("chained map") {
        MapFixedChained<U64, U64, 2> map;
        insert(map, 1_u64);
        insert(map, 2_u64);
        REQUIRE_THROWS_AS(insert(map, 3_u64), AssertFailed);
    }
    SECTION("tagged index") {
        TaggedCell  cells[4];
        TaggedIndex index{.cells = cells, .cell_count = 4};
        for (U64 i = 0; i < capacity(index); i++) {
            insert(index, i, i);
        }
        REQUIRE_THROWS_AS(insert(index, 3, 3), AssertFailed);
    }
    SECTION("sentinel map") {
        MapFixedSentinel<U64, U64, 2, 0> map;
        auto                             fill = [&] {
            for (U64 key = 1; key <= 3; key++) {
                *insert(map, key) = key;
            }
        };
        REQUIRE_THROWS_AS(fill(), AssertFailed);
    }
}

TEST_CASE("TaggedIndex finds entries with equal hashes, also after others are removed", "[plexdb.containers]") {
    TaggedCell  cells[8];
    TaggedIndex index{.cells = cells, .cell_count = 8};
    auto        find_position = [&](U64 position) {
        return find(index, MAX_U64, [&](U64 other) { return other == position; });
    };
    for (U64 i = 0; i < capacity(index); i++) {
        insert(index, MAX_U64, i);
    }
    remove(index, find_position(0));
    remove(index, find_position(3));
    for (U64 i = 0; i < capacity(index); i++) {
        CHECK((find_position(i) != nullptr) == (i != 0 && i != 3));
    }
    clear(index);
    CHECK(find_position(1) == nullptr);
}

TEST_CASE("OccupancyArray tracks each slot on its own", "[plexdb.containers]") {
    OccupancyArray<U64, 20, U8> slots;
    for (U64 i = 0; i < 20; i++) {
        CHECK_FALSE(is_occupied(slots, i));
        CHECK(*insert(slots, i, i * 2) == i * 2);
    }
    for (U64 i = 0; i < 20; i += 3) {
        remove(slots, i);
    }
    const auto& view = slots;
    for (U64 i = 0; i < 20; i++) {
        REQUIRE(is_occupied(view, i) == (i % 3 != 0));
        CHECK((i % 3 == 0 || get(view, i) == i * 2));
    }
    CHECK(try_insert(slots, 1, 7_u64) == nullptr);
    CHECK(get(slots, 1) == 2);
    CHECK(*try_insert(slots, 0, 7_u64) == 7);
    CHECK(try_remove(slots, 0));
    CHECK_FALSE(try_remove(slots, 0));
}

TEST_CASE("MapFixedChained inserts and removes only when asked to try", "[plexdb.containers]") {
    MapFixedChained<U64, U64, 4> map;
    *insert(map, 1_u64) = 5;
    CHECK(try_insert(map, 1_u64) == nullptr);
    CHECK(*find_or_insert(map, 1_u64) == 5);
    CHECK_FALSE(try_remove(map, 2_u64));
    remove(map, 1_u64);
    CHECK(find(map, 1_u64) == nullptr);
    CHECK(map.length == 0);
}
