#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;

import cql.column_types;
import cql.engine.execute.literal_widen;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

TEST_CASE("varint_from_s64/s64_from_varint_truncating round-trip", "[literal_widen]") {
    S64 values[] = {0, 1, -1, 127, 128, -128, -129, 255, 256, 12345, -12345, MAX_S64, S64(MIN_S64 + 1)};
    for (S64 v : values) {
        CHECK(s64_from_varint_truncating(varint_from_s64(v)) == v);
    }
}

TEST_CASE("try_s64_from_varint narrows when possible, empty when not", "[literal_widen]") {
    CHECK(try_s64_from_varint(varint_from_s64(42)).has_value());
    CHECK(*try_s64_from_varint(varint_from_s64(42)) == 42);

    VarInt too_big{};
    too_big.negative = false;
    for (U8 b : {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}) {
        push_back(too_big.magnitude, b);
    }
    CHECK_FALSE(try_s64_from_varint(too_big).has_value());
}

TEST_CASE("decimal_from_f64 produces the shortest exact decimal, not binary noise", "[literal_widen]") {
    Optional<Decimal> d = decimal_from_f64(19.99);
    REQUIRE(d.has_value());
    CHECK(d->scale == 2);
    CHECK(s64_from_varint_truncating(d->unscaled) == 1999);
    CHECK_FALSE(decimal_from_f64(__builtin_inf()).has_value());
    CHECK_FALSE(decimal_from_f64(__builtin_nan("")).has_value());
}

TEST_CASE("decimal_from_string keeps the scale and every digit", "[literal_widen]") {
    struct Case {
        String8 text;
        S64     unscaled;
        S32     scale;
    };
    const Case cases[] = {
        {   "1.10", 110,    2},
        {   "-0.0",   0,    1},
        {   "1E+3",   1,   -3},
        {"-1.5e-3", -15,    4},
        {  "1e400",   1, -400},
    };
    for (const Case& c : cases) {
        Optional<Decimal> d = decimal_from_string(c.text);
        REQUIRE(d.has_value());
        CHECK(d->scale == c.scale);
        CHECK(s64_from_varint_truncating(d->unscaled) == c.unscaled);
    }
    CHECK_FALSE(decimal_from_string("1e99999999999").has_value());
}

TEST_CASE("inet_from_string parses IPv4 and IPv6", "[literal_widen]") {
    auto v4 = inet_from_string("127.0.0.1");
    REQUIRE(v4.has_value());
    CHECK_FALSE(v4->is_v6);
    CHECK(v4->v4[0] == 127);
    CHECK(v4->v4[3] == 1);

    auto v6 = inet_from_string("2001:db8::1");
    REQUIRE(v6.has_value());
    CHECK(v6->is_v6);
    CHECK(v6->v6[0] == 0x20);
    CHECK(v6->v6[1] == 0x01);
    CHECK(v6->v6[14] == 0x00);
    CHECK(v6->v6[15] == 0x01);

    auto mapped = inet_from_string("::ffff:1.2.3.4");
    REQUIRE(mapped.has_value());
    CHECK(mapped->v6[10] == 0xff);
    CHECK(mapped->v6[12] == 1);
    CHECK(mapped->v6[15] == 4);
    CHECK_FALSE(inet_from_string("::ffff:1.2.3").has_value());
    CHECK_FALSE(inet_from_string("1:2:3:4:5:6:7:1.2.3.4").has_value());

    CHECK_FALSE(inet_from_string("not-an-address").has_value());
    CHECK_FALSE(inet_from_string("256.0.0.1").has_value());
}

TEST_CASE("date, time and timestamp strings convert to their stored forms", "[literal_widen]") {
    REQUIRE(date_from_string("1970-01-01").has_value());
    CHECK(days_from_date(*date_from_string("1970-01-01")) == 0);
    CHECK(days_from_date(*date_from_string("2000-03-01")) == 11017);
    CHECK(days_from_date(*date_from_string("1969-12-31")) == -1);
    CHECK(*date_from_string("2147483648") == date_from_days(0));
    CHECK_FALSE(date_from_string("2000-13-01").has_value());
    CHECK(date_from_string("2020-02-29").has_value());
    CHECK_FALSE(date_from_string("2021-02-29").has_value());
    CHECK_FALSE(date_from_string("2020-04-31").has_value());
    CHECK_FALSE(date_from_string("not a date").has_value());

    CHECK(*time_from_string("00:00:01") == 1000000000);
    CHECK(*time_from_string("01:02:03.5") == 3723500000000);
    CHECK(*time_from_string("42") == 42);
    CHECK_FALSE(time_from_string("24:00:00").has_value());

    CHECK(*timestamp_from_string("1970-01-01") == 0);
    CHECK(*timestamp_from_string("1970-01-01 00:00:01.250") == 1250);
    CHECK(*timestamp_from_string("1970-01-01T01:00:00+0100") == 0);
    CHECK(*timestamp_from_string("1970-01-01 00:00:00Z") == 0);
    CHECK(*timestamp_from_string("1970-01-01 00:00 UTC") == 0);
    CHECK_FALSE(timestamp_from_string("12020-02-03").has_value());
    CHECK(*timestamp_from_string("-1000") == -1000);
    CHECK_FALSE(timestamp_from_string("1970-01-01 25:00").has_value());
}
