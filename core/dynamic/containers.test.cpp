#include <catch2/catch_test_macros.hpp>
#include <map>
#include <random>

import plexdb.base;
import plexdb.dynamic.containers;

using namespace plexdb;

TEST_CASE("remove_value keeps the order of the other elements", "[plexdb.dynamic]") {
    DynamicArray<AutoString8> names{AutoString8("a"), AutoString8("b"), AutoString8("a"), AutoString8("c")};
    CHECK(contains(names, String8("a")));
    remove_value(names, String8("a"));
    CHECK(names == DynamicArray<AutoString8>{AutoString8("b"), AutoString8("c")});
    CHECK_FALSE(contains(names, String8("a")));
    remove_value(names, String8("missing"));
    CHECK(names.length == 2);
}

TEST_CASE("DynamicTaggedSet holds each key once until it is removed", "[containers][dynamicset]") {
    DynamicTaggedSet<U64> set;
    CHECK_FALSE(contains(set, 0_u64));
    CHECK_FALSE(try_remove(set, 0_u64));

    for (U64 i = 0; i < 100; i++) {
        CHECK(*try_insert(set, i) == i);
    }
    CHECK(try_insert(set, 7_u64) == nullptr);
    CHECK(*insert(set, 7_u64) == 7);
    CHECK(length(set) == 100);

    for (U64 i = 0; i < 100; i += 2) {
        CHECK(try_remove(set, i));
    }
    CHECK(length(set) == 50);
    for (U64 i = 0; i < 100; i++) {
        CHECK(contains(set, i) == (i % 2 == 1));
    }
}

// @note few distinct hashes, so probes collide and wrap around
struct CollidingKey {
    U64 value = 0;

    bool operator==(const CollidingKey&) const = default;
};
static U64 hash(const CollidingKey& key) {
    return key.value % 7 == 0 ? MAX_U64 : key.value % 3;
}

template<typename K>
static void check_against_model(U64 seed, U64 key_count) {
    INFO("seed " << seed);
    std::mt19937_64          rng{seed};
    std::map<U64, U64>       model;
    DynamicTaggedMap<K, U64> map;
    for (U64 step = 0; step < 20'000; step++) {
        U64 key = rng() % key_count;
        U64 op  = rng() % 100;
        if (op < 50) {
            insert(map, K{key}, U64(step));
            model[key] = step;
        } else if (op < 99) {
            CHECK(try_remove(map, K{key}) == (model.erase(key) == 1));
        } else if (rng() % 20 == 0) {
            clear(map);
            model.clear();
        }
        REQUIRE(length(map) == model.size());
        U64  probe = rng() % key_count;
        U64* found = find(map, K{probe});
        auto want  = model.find(probe);
        REQUIRE((found != nullptr) == (want != model.end()));
        REQUIRE((found == nullptr || *found == want->second));
    }
    U64 seen = 0;
    for (const auto& pair : map) {
        CHECK(find(map, pair.first) == &pair.second);
        seen++;
    }
    CHECK(seen == model.size());
}

TEST_CASE("DynamicTaggedMap agrees with a reference map under random operations", "[core.dynamic.map]") {
    for (U64 seed = 1; seed <= 4; seed++) {
        check_against_model<U64>(seed, 40);
        check_against_model<U64>(seed, 5000);
        check_against_model<CollidingKey>(seed, 60);
    }
}

TEST_CASE("DynamicTaggedMap can be used again after a move or after shrinking on clear", "[core.dynamic.map]") {
    DynamicTaggedMap<U64, U64> map;
    for (U64 i = 0; i < 1000; i++) {
        insert(map, i, i * 2);
    }

    DynamicTaggedMap<U64, U64> moved = move(map);
    CHECK(length(moved) == 1000);
    CHECK(length(map) == 0);
    CHECK(find(map, 1_u64) == nullptr);
    CHECK(*insert(map, 1_u64, 4_u64) == 4);
    CHECK(try_insert(map, 1_u64, 9_u64) == nullptr);
    CHECK(*insert(map, 1_u64, 5_u64) == 5);
    CHECK(*find(map, 1_u64) == 5);
    CHECK(*find(moved, 1_u64) == 2);

    DynamicTaggedMap<U64, U64> copy = moved;
    remove(moved, 7_u64);
    CHECK(*find(copy, 7_u64) == 14);

    clear(moved);
    insert(moved, 3_u64, 4_u64);
    clear(moved);
    CHECK(moved.cells.length == 0);
    CHECK(find(moved, 3_u64) == nullptr);
    insert(moved, 3_u64, 6_u64);
    CHECK(*find(moved, 3_u64) == 6);
}

TEST_CASE("join puts the separator between the parts only", "[containers][string]") {
    CHECK(join(DynamicArray<AutoString8>{}, ", ") == "");
    CHECK(join(DynamicArray<String8>{"a"}, ", ") == "a");
    CHECK(join(DynamicArray<AutoString8>{AutoString8("a"), AutoString8(""), AutoString8("c")}, ", ") == "a, , c");
}

TEST_CASE("a const DynamicDeque iterates in order", "[core.dynamic.deque]") {
    DynamicDeque<S32> deque;
    push_back(deque, 2);
    push_back(deque, 3);
    push_front(deque, 1);

    const DynamicDeque<S32>& view = deque;
    DynamicArray<S32>        seen;
    for (const S32& value : view) {
        push_back(seen, value);
    }
    CHECK(seen == DynamicArray<S32>{1, 2, 3});
}
