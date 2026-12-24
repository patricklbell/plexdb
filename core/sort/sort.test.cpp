#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.sort;

using namespace plexdb;

namespace {
    // `length` distinct numbers in a scrambled order.
    DynamicArray<U64> scrambled(U64 length) {
        DynamicArray<U64> out;
        for (U64 i = 0; i < length; i++) {
            push_back(out, (i * 7919 + 13) % length);
        }
        return out;
    }

    // Long enough to need a heap allocation, so a moved-from element shows.
    AutoString8 name_of(U64 i) {
        AutoString8 digits = to_str(i + 1000000);
        return AutoString8("a name of more than a few characters ") + digits;
    }

    constexpr U64 LENGTHS[] = {0, 1, 2, 3, 5, 8, 24, 25, 100, 1000};
}

TEST_CASE("every sort orders numbers", "[plexdb.sort]") {
    for (U64 length : LENGTHS) {
        INFO("length " << length);
        DynamicArray<U64> pdq = scrambled(length), tim = scrambled(length), insertion = scrambled(length), descending = scrambled(length);
        sort::sort<U64, U64>(pdq);
        sort::stable_sort<U64, U64>(tim);
        sort::small_sort<U64, U64>(insertion);
        sort::sort<U64, U64>(descending, [](U64 a, U64 b) { return a > b; });
        bool ordered = true;
        for (U64 i = 0; i < length; i++) {
            ordered = ordered && pdq[i] == i && tim[i] == i && insertion[i] == i && descending[i] == length - 1 - i;
        }
        CHECK(ordered);
    }
}

TEST_CASE("every sort orders values that own memory", "[plexdb.sort]") {
    for (U64 length : LENGTHS) {
        INFO("length " << length);
        DynamicArray<AutoString8> pdq;
        for (U64 i : scrambled(length)) {
            push_back(pdq, name_of(i));
        }
        DynamicArray<AutoString8> tim = pdq, insertion = pdq;
        sort::sort<AutoString8, U64>(pdq);
        sort::stable_sort<AutoString8, U64>(tim);
        sort::small_sort<AutoString8, U64>(insertion);
        U64 misplaced = 0;
        for (U64 i = 0; i < length; i++) {
            misplaced += pdq[i] != name_of(i) || tim[i] != name_of(i) || insertion[i] != name_of(i);
        }
        CHECK(misplaced == 0);
    }
}

TEST_CASE("stable_sort keeps equal elements in their order", "[plexdb.sort]") {
    DynamicArray<U64> values = scrambled(200);
    sort::stable_sort<U64, U64>(values, [](U64 a, U64 b) { return a % 10 < b % 10; });
    DynamicArray<U64> expected;
    for (U64 digit = 0; digit < 10; digit++) {
        for (U64 v : scrambled(200)) {
            if (v % 10 == digit) {
                push_back(expected, v);
            }
        }
    }
    CHECK(values == expected);
}
