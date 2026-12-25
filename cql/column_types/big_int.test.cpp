#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;

import cql.column_types;
import cql.column_types.big_int;

using namespace plexdb;
using namespace cql::column_types;

namespace {
    BigInt big(String8 digits) {
        BigInt out{};
        for (U64 i = 0; i < digits.length; i++) {
            if (digits.data[i] != '-') {
                out = big_add(big_scale_up(out, 1), big_from_s128(digits.data[i] - '0'));
            }
        }
        out.negative = digits.data[0] == '-';
        return out;
    }

    AutoString8 text(const BigInt& v) {
        return AutoString8(v.negative ? "-" : "") + big_digits(v);
    }

    Decimal decimal(String8 unscaled, S32 scale) {
        return {.scale = scale, .unscaled = varint_from_big(big(unscaled))};
    }

    // the unscaled value and the scale
    AutoString8 text(const Optional<Decimal>& d) {
        return d ? text(big_from_varint(d->unscaled)) + "e" + to_str(S64(-S64(d->scale))) : "none"_as;
    }
}

TEST_CASE("big integers multiply and divide", "[column_types][big_int]") {
    CHECK(text(big_multiply(big("12345678901234567890"), big("-98765432109876543210"))) == "-1219326311370217952237463801111263526900");
    CHECK(text(big_multiply(big("0"), big("-5"))) == "0");

    // truncates toward zero, and the remainder has the sign of the dividend
    BigQuotient q = big_divide(big("-7"), big("2"));
    CHECK(text(q.quotient) == "-3");
    CHECK(text(q.remainder) == "-1");
}

TEST_CASE("a quotient times its divisor plus the remainder is the dividend", "[column_types][big_int]") {
    // limbs at the ends of their range reach the corrections of the quotient estimate
    constexpr U32 LIMBS[] = {0, 1, 2, 0x7fffffff, 0x80000000, 0x80000001, 0xfffffffe, 0xffffffff};
    U64           state   = 0x9e3779b97f4a7c15ULL;
    auto          random  = [&](U64 length) {
        BigInt out{};
        for (U64 i = 0; i < length; i++) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            push_back(out.limbs, state % 3 == 0 ? U32(state >> 32) : LIMBS[state / 3 % 8]);
        }
        return big_add(out, BigInt{});
    };
    for (U64 i = 0; i < 20000; i++) {
        BigInt a = random(i % 9);
        BigInt b = random(1 + i % 5);
        if (b.limbs.length == 0) {
            continue;
        }
        BigQuotient q = big_divide(a, b);
        REQUIRE(text(big_add(big_multiply(q.quotient, b), q.remainder)) == text(a));
        REQUIRE(big_add(q.remainder, big_multiply(b, big_from_s128(-1))).negative);
    }
}

TEST_CASE("decimal arithmetic keeps the scales Java gives", "[column_types][big_int]") {
    CHECK(text(decimal_multiply(decimal("150", 2), decimal("2", 1))) == "300e-3");
    CHECK(text(decimal_divide(decimal("1050", 2), decimal("7", 0))) == "15e-1");
    CHECK(text(decimal_divide(decimal("1", 0), decimal("3", 0))) == "33333333333333333333333333333333e-32");
    CHECK(text(decimal_divide(decimal("-2", 0), decimal("3", 0))) == "-66666666666666666666666666666667e-32");
    CHECK(text(decimal_divide(decimal("300", 0), decimal("1", 0))) == "3e2");
    CHECK(text(decimal_remainder(decimal("100", 0), decimal("3", 1))) == "1e-1");
    CHECK(text(decimal_remainder(decimal("60", 0), decimal("20", 2))) == "0e0");
    CHECK(text(decimal_remainder(decimal("5", 1), decimal("325", 2))) == "5e-1");
    CHECK(text(decimal_remainder(decimal("-1050", 2), decimal("225", 2))) == "-150e-2");
}

TEST_CASE("decimal arithmetic that would take too many digits gives nothing", "[column_types][big_int]") {
    Decimal huge = decimal("1", -2000000000);
    Decimal one  = decimal("1", 0);
    CHECK(!decimal_sum(huge, one));
    CHECK(!decimal_divide(huge, one));
    CHECK(!decimal_remainder(huge, one));
    CHECK(!decimal_multiply(huge, huge));
}
