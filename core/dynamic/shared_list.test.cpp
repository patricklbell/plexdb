#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.dynamic.shared_list;

using namespace plexdb;

namespace {
    DynamicArray<U64> values(const SharedList<U64>& list) {
        DynamicArray<U64> out;
        for (U64 v : list) {
            push_back(out, v);
        }
        return out;
    }

    bool equals(const DynamicArray<U64>& a, std::initializer_list<U64> b) {
        if (a.length != b.size()) {
            return false;
        }
        U64 i = 0;
        for (U64 v : b) {
            if (a[i++] != v) {
                return false;
            }
        }
        return true;
    }
}

TEST_CASE("a list made from another shares its unchanged tail", "[plexdb.dynamic.shared_list]") {
    SharedList<U64> a;
    for (U64 v : {4_u64, 3_u64, 2_u64, 1_u64}) {
        push_front(a, v);
    }
    REQUIRE(equals(values(a), {1, 2, 3, 4}));

    SharedList<U64> b      = a;
    U64             copies = 0;
    REQUIRE(remove_first(b, [](U64 v) { return v == 3; }, [&](U64 v) { copies++; return v; }));
    CHECK(copies == 2);
    CHECK(equals(values(a), {1, 2, 3, 4}));
    CHECK(equals(values(b), {1, 2, 4}));

    auto last = [](const SharedList<U64>& list) {
        U64* out = nullptr;
        for (U64& v : list) {
            out = &v;
        }
        return out;
    };
    CHECK(last(a) == last(b));
    CHECK_FALSE(remove_first(b, [](U64 v) { return v == 9; }, [](U64 v) { return v; }));
}

TEST_CASE("a long list is released without recursion", "[plexdb.dynamic.shared_list]") {
    SharedList<U64> list;
    for (U64 i = 0; i < 1'000'000; i++) {
        push_front(list, i);
    }
    list = SharedList<U64>{};
    CHECK(list.begin() == list.end());
}
