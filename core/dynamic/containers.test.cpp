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
