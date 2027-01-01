#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.test.throwing_asserts;

using namespace plexdb;

// @note in release builds too: writing past the end corrupts whatever follows the container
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
    SECTION("sentinel map") {
        MapFixedSentinel<U64, U64, 2, 0> map;
        auto                             fill = [&] {
            for (U64 key = 1; key <= 3; key++) {
                insert(map, key) = key;
            }
        };
        REQUIRE_THROWS_AS(fill(), AssertFailed);
    }
}
