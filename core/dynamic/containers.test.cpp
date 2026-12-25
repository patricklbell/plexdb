#include <catch2/catch_test_macros.hpp>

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

TEST_CASE("DynamicSet holds each key once until it is removed", "[containers][dynamicset]") {
    DynamicSet<U64> set;
    CHECK_FALSE(contains(set, 0_u64));
    CHECK_FALSE(remove(set, 0_u64));

    for (U64 i = 0; i < 100; i++) {
        CHECK(insert(set, i));
    }
    CHECK_FALSE(insert(set, 7_u64));
    CHECK(length(set) == 100);

    for (U64 i = 0; i < 100; i += 2) {
        CHECK(remove(set, i));
    }
    CHECK(length(set) == 50);
    for (U64 i = 0; i < 100; i++) {
        CHECK(contains(set, i) == (i % 2 == 1));
    }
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
