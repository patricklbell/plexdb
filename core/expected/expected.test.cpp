#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.expected;

using namespace plexdb;

namespace {
    Expected<U64, AutoString8> parse_digit(char c) {
        if (c < '0' || c > '9') {
            return Unexpected{AutoString8("not a digit")};
        }
        return U64(c - '0');
    }
}

TEST_CASE("Expected holds a value or an error", "[plexdb.expected]") {
    auto digit = parse_digit('7');
    REQUIRE(digit);
    CHECK(*digit == 7);

    auto letter = parse_digit('x');
    REQUIRE_FALSE(letter);
    CHECK(letter.error() == String8("not a digit"));

    letter = move(digit);
    REQUIRE(letter);
    CHECK(*letter == 7);
}
