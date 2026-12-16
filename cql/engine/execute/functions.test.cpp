#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.column_types;
import cql.language.statements;
import cql.language.types;
import cql.engine.execute.functions;
import cql.engine.execute.literal_widen;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

namespace {
    functions::Argument typed(type::Basic t) {
        return functions::Argument{.type = type::create_basic(t), .literal = nullptr, .text = {}};
    }

    functions::Argument constant(const Literal& lit) {
        return functions::Argument{.type = {}, .literal = &lit, .text = {}};
    }

    functions::Resolved resolve(String8 name, DynamicArray<functions::Argument> args) {
        return functions::resolve(name, {args.ptr, args.length}, nullptr);
    }

    Decimal decimal(S64 unscaled, S32 scale) {
        return Decimal{.scale = scale, .unscaled = varint_from_s64(unscaled)};
    }
}

TEST_CASE("functions: a call resolves to the signature its arguments match", "[cql.engine.execute.functions]") {
    SECTION("legacy, snake_case and system-qualified names name one function") {
        const String8 names[] = {"tounixtimestamp", "to_unix_timestamp", "system.toUnixTimestamp"};
        for (String8 name : names) {
            functions::Resolved r = resolve(name, {typed(type::Basic::timeuuid)});
            REQUIRE(r.resolution.has_value());
            CHECK(r.resolution->return_type == type::create_basic(type::Basic::bigint));
        }
    }

    SECTION("an argument's type picks the overload") {
        functions::Resolved from_date = resolve("totimestamp", {typed(type::Basic::date)});
        REQUIRE(from_date.resolution.has_value());
        CHECK(from_date.resolution->parameters[0] == type::create_basic(type::Basic::date));
        functions::Resolved sum = resolve("sum", {typed(type::Basic::smallint)});
        REQUIRE(sum.resolution.has_value());
        CHECK(sum.resolution->aggregate == functions::Aggregate::Sum);
        CHECK(sum.resolution->return_type == type::create_basic(type::Basic::smallint));
    }

    SECTION("a constant takes the parameter it can be assigned to") {
        Literal             text{.value = AutoString8("2011-02-03 04:05:00+0000")};
        functions::Resolved r = resolve("max_timeuuid", {constant(text)});
        REQUIRE(r.resolution.has_value());
        CHECK(r.resolution->parameters[0] == type::create_basic(type::Basic::timestamp));
        Literal             integer{.value = S64(3)};
        functions::Resolved max = resolve("max", {constant(integer)});
        REQUIRE(max.resolution.has_value());
        CHECK(max.resolution->return_type == type::create_basic(type::Basic::int_));
    }

    SECTION("a mismatch, an unknown name and a wrong arity are errors") {
        CHECK(resolve("blobasint", {typed(type::Basic::int_)}).error == String8("Type error: int cannot be passed as argument 0 of function system.blobasint of type blob"));
        CHECK(resolve("nosuchfunction", {}).error == String8("Unknown function nosuchfunction"));
        CHECK(resolve("now", {typed(type::Basic::int_)}).error == String8("Invalid number of arguments in call to function system.now: 0 required but 1 provided"));
        CHECK(!resolve("sum", {typed(type::Basic::text)}).resolution.has_value());
    }
}

TEST_CASE("functions: casts and text forms follow Cassandra's", "[cql.engine.execute.functions]") {
    CHECK(functions::value_text(ColumnValue{F32(5.2f)}, type::Basic::float_) == String8("5.2"));
    CHECK(functions::value_text(ColumnValue{F64(6.0)}, type::Basic::double_) == String8("6.0"));
    CHECK(functions::value_text(ColumnValue{F64(1e7)}, type::Basic::double_) == String8("1.0E7"));
    CHECK(functions::value_text(ColumnValue{F64(0.001)}, type::Basic::double_) == String8("0.001"));
    CHECK(functions::value_text(ColumnValue{decimal(63, 1)}, type::Basic::decimal) == String8("6.3"));
    CHECK(functions::value_text(ColumnValue{decimal(-5, 3)}, type::Basic::decimal) == String8("-0.005"));
    CHECK(functions::value_text(ColumnValue{decimal(1, 9)}, type::Basic::decimal) == String8("1E-9"));
    CHECK(functions::value_text(ColumnValue{S64(1432206182000)}, type::Basic::timestamp) == String8("2015-05-21T11:03:02.000Z"));
    CHECK(functions::value_text(ColumnValue{S64(39782000000000)}, type::Basic::time) == String8("11:03:02.000000000"));
    CHECK(functions::value_text(ColumnValue{S64(-7)}, type::Basic::bigint) == String8("-7"));

    CHECK(functions::can_cast(type::Basic::double_, type::Basic::tinyint));
    CHECK(functions::can_cast(type::Basic::timeuuid, type::Basic::date));
    CHECK(!functions::can_cast(type::Basic::int_, type::Basic::boolean));
    CHECK(get<U8>(functions::cast_value(ColumnValue{F64(6.3)}, type::Basic::double_, type::Basic::tinyint)) == 6);
    CHECK(get<F64>(functions::cast_value(ColumnValue{F32(5.2f)}, type::Basic::float_, type::Basic::double_)) == F64(5.2f));
    CHECK(get<Decimal>(functions::cast_value(ColumnValue{F32(5.2f)}, type::Basic::float_, type::Basic::decimal)) == decimal(52, 1));
    CHECK(get<S32>(functions::cast_value(ColumnValue{S64(86400000)}, type::Basic::timestamp, type::Basic::date)) == date_from_days(1));
}

TEST_CASE("functions: aggregates skip nulls and keep their argument's type", "[cql.engine.execute.functions]") {
    type::Type                int_type = type::create_basic(type::Basic::int_);
    functions::AggregateState sum{};
    functions::AggregateState avg{};
    functions::AggregateState max{};
    const S32                 values[] = {1, 2, 4};
    for (S32 v : values) {
        functions::aggregate_add(functions::Aggregate::Sum, int_type, sum, ColumnValue{v});
        functions::aggregate_add(functions::Aggregate::Avg, int_type, avg, ColumnValue{v});
        functions::aggregate_add(functions::Aggregate::Max, int_type, max, ColumnValue{v});
    }
    functions::aggregate_add(functions::Aggregate::Sum, int_type, sum, ColumnValue{Null{}});
    CHECK(get<S32>(functions::aggregate_result(functions::Aggregate::Sum, int_type, sum)) == 7);
    CHECK(get<S32>(functions::aggregate_result(functions::Aggregate::Avg, int_type, avg)) == 2);
    CHECK(get<S32>(functions::aggregate_result(functions::Aggregate::Max, int_type, max)) == 4);

    type::Type                decimal_type = type::create_basic(type::Basic::decimal);
    functions::AggregateState decimals{};
    functions::aggregate_add(functions::Aggregate::Avg, decimal_type, decimals, ColumnValue{decimal(115, 1)});
    functions::aggregate_add(functions::Aggregate::Avg, decimal_type, decimals, ColumnValue{decimal(15, 1)});
    functions::aggregate_add(functions::Aggregate::Avg, decimal_type, decimals, ColumnValue{decimal(2, 0)});
    CHECK(get<Decimal>(functions::aggregate_result(functions::Aggregate::Avg, decimal_type, decimals)) == decimal(50, 1));

    functions::AggregateState empty{};
    CHECK(type_matches_tag<Null>(functions::aggregate_result(functions::Aggregate::Max, int_type, empty)));
    CHECK(get<S32>(functions::aggregate_result(functions::Aggregate::Avg, int_type, empty)) == 0);
}

TEST_CASE("functions: a receiver takes a call's result of the same serialization", "[cql.engine.execute.functions]") {
    auto basic = [](type::Basic b) {
        return type::create_basic(b);
    };
    CHECK(functions::value_compatible(basic(type::Basic::blob), basic(type::Basic::timeuuid)));
    CHECK(functions::value_compatible(basic(type::Basic::bigint), basic(type::Basic::timestamp)));
    CHECK(functions::value_compatible(basic(type::Basic::varint), basic(type::Basic::timestamp)));
    CHECK(functions::value_compatible(basic(type::Basic::uuid), basic(type::Basic::timeuuid)));
    CHECK(!functions::value_compatible(basic(type::Basic::bigint), basic(type::Basic::date)));
    CHECK(!functions::value_compatible(basic(type::Basic::timeuuid), basic(type::Basic::uuid)));
}
