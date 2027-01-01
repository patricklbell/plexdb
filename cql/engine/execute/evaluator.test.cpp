#include <catch2/catch_test_macros.hpp>
#include <plexdb/test_macros/test_macros.h>

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.language.column_value;
import cql.engine.execute.evaluator;
import cql.engine.execute.literal_widen;
import cql.engine.storage.io;
import cql.language.codec;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;
using namespace cql::io;

namespace {
    Term constant_s64(S64 value) {
        return Term{Literal{value}};
    }

    Term constant_f64(F64 value) {
        return Term{Literal{value}};
    }

    Term constant_text(const char* value) {
        return Term{Literal{AutoString8(value)}};
    }

    U8 uuid_version(const UUID& uuid) {
        return static_cast<U8>(uuid.value[6] >> 4);
    }

    U8 uuid_variant(const UUID& uuid) {
        return static_cast<U8>(uuid.value[8] >> 6);
    }

    const Literal& as_constant(const Evaluated& evaluated) {
        REQUIRE(type_matches_tag<Literal>(evaluated.value));
        return get<Literal>(evaluated.value);
    }
}

TEST_CASE("evaluator - arithmetic", "[cql.engine.execute.evaluator]") {
    EvalContext ctx{};

    SECTION("integer addition") {
        Term      term{ArithmeticOperation{BinaryArithmeticOperation{constant_s64(1), ArithmeticOperator::plus, constant_s64(2)}}};
        Evaluated out = evaluate(term, ctx);
        REQUIRE(type_matches_tag<Literal>(out.value));
        REQUIRE(type_matches_tag<S64>(as_constant(out).value));
        REQUIRE(get<S64>(as_constant(out).value) == 3);
    }

    SECTION("mixed int and float promotes to float") {
        Term      term{ArithmeticOperation{BinaryArithmeticOperation{constant_s64(2), ArithmeticOperator::times, constant_f64(1.5)}}};
        Evaluated out = evaluate(term, ctx);
        REQUIRE(type_matches_tag<Literal>(out.value));
        REQUIRE(type_matches_tag<F64>(as_constant(out).value));
        REQUIRE(get<F64>(as_constant(out).value) == 3.0);
    }

    SECTION("integer division truncates") {
        Term      term{ArithmeticOperation{BinaryArithmeticOperation{constant_s64(5), ArithmeticOperator::divide, constant_s64(2)}}};
        Evaluated out = evaluate(term, ctx);
        REQUIRE(type_matches_tag<Literal>(out.value));
        REQUIRE(get<S64>(as_constant(out).value) == 2);
    }

    SECTION("modulus works for integers") {
        Term      term{ArithmeticOperation{BinaryArithmeticOperation{constant_s64(17), ArithmeticOperator::mod, constant_s64(5)}}};
        Evaluated out = evaluate(term, ctx);
        REQUIRE(type_matches_tag<Literal>(out.value));
        REQUIRE(get<S64>(as_constant(out).value) == 2);
    }

    SECTION("string concatenation") {
        Term      term{ArithmeticOperation{BinaryArithmeticOperation{constant_text("hel"), ArithmeticOperator::plus, constant_text("lo")}}};
        Evaluated out = evaluate(term, ctx);
        REQUIRE(type_matches_tag<Literal>(out.value));
        REQUIRE(type_matches_tag<AutoString8>(as_constant(out).value));
        REQUIRE(get<AutoString8>(as_constant(out).value) == "hello");
    }

    SECTION("unary minus") {
        Term      term{ArithmeticOperation{UnaryMinusArithmeticOperation{constant_s64(7)}}};
        Evaluated out = evaluate(term, ctx);
        REQUIRE(type_matches_tag<Literal>(out.value));
        REQUIRE(get<S64>(as_constant(out).value) == -7);
    }
}

TEST_CASE("evaluator - bind markers and type hints", "[cql.engine.execute.evaluator]") {
    DynamicArray<Term> values;
    push_back(values, constant_s64(41));
    push_back(values, constant_s64(42));
    push_back(values, Term{Literal{Unset{}}});
    EvalContext ctx{.values = values};

    auto marker = [](U32 index) {
        return Term{
            BindMarker{.identifier = {}, .index = index}
        };
    };

    SECTION("a marker has the value of its index") {
        CHECK(get<S64>(as_constant(evaluate(marker(0), ctx)).value) == 41);
        CHECK(get<S64>(as_constant(evaluate(marker(1), ctx)).value) == 42);
        CHECK(&bound_term(marker(1), ctx) == &values[1]);
    }

    SECTION("a call or an operation on an unset value is unset") {
        FunctionCall call;
        call.identifier = AutoString8("toDate");
        push_back(call.arguments, marker(2));
        CHECK(is_unset(evaluate(Term{move(call)}, ctx)));
        CHECK(is_unset(evaluate(Term{ArithmeticOperation{BinaryArithmeticOperation{marker(0), ArithmeticOperator::plus, marker(2)}}}, ctx)));
        CHECK(is_unset(evaluate(Term{ArithmeticOperation{UnaryMinusArithmeticOperation{marker(2)}}}, ctx)));
    }

    SECTION("a term with a marker or a call in it is not constant") {
        ListOrVectorLiteral list{};
        push_back(list.elements, constant_s64(1));
        CHECK(is_constant(Term{list}));
        push_back(list.elements, marker(0));
        CHECK(!is_constant(Term{list}));
        CHECK(!is_constant(Term{
            FunctionCall{.identifier = AutoString8("now"), .arguments = {}}
        }));
    }

    SECTION("type hint preserves the evaluated value") {
        Term term{
            TypeHint{type::ast::create_basic(type::Basic::int_), constant_s64(123)}
        };
        Evaluated out = evaluate(term, ctx);
        REQUIRE(type_matches_tag<Literal>(out.value));
        REQUIRE(get<S64>(as_constant(out).value) == 123);
    }
}

TEST_CASE("evaluator - builtins", "[cql.engine.execute.evaluator]") {
    EvalContext ctx{};

    SECTION("uuid() returns a version 4 uuid") {
        FunctionCall call;
        call.identifier = AutoString8("uuid");
        Term term{move(call)};

        Evaluated out = evaluate(term, ctx);
        REQUIRE(type_matches_tag<ColumnValue>(out.value));
        REQUIRE(type_matches_tag<UUID>(get<ColumnValue>(out.value)));
        REQUIRE(uuid_version(get<UUID>(get<ColumnValue>(out.value))) == 4);
        REQUIRE(uuid_variant(get<UUID>(get<ColumnValue>(out.value))) == 2);
    }

    SECTION("now() returns a version 1 timeuuid") {
        FunctionCall call;
        call.identifier = AutoString8("now");
        Term term{move(call)};

        Evaluated out = evaluate(term, ctx);
        REQUIRE(type_matches_tag<ColumnValue>(out.value));
        REQUIRE(type_matches_tag<UUID>(get<ColumnValue>(out.value)));
        REQUIRE(uuid_version(get<UUID>(get<ColumnValue>(out.value))) == 1);
        REQUIRE(uuid_variant(get<UUID>(get<ColumnValue>(out.value))) == 2);
    }

    SECTION("toTimestamp(minTimeuuid(x)) round-trips the timestamp") {
        FunctionCall inner_call;
        inner_call.identifier = AutoString8("minTimeuuid");
        push_back(inner_call.arguments, constant_s64(1234567890));

        FunctionCall outer_call;
        outer_call.identifier = AutoString8("toTimestamp");
        push_back(outer_call.arguments, Term{move(inner_call)});

        Term      term{move(outer_call)};
        Evaluated out = evaluate(term, ctx);
        REQUIRE(type_matches_tag<ColumnValue>(out.value));
        REQUIRE(type_matches_tag<S64>(get<ColumnValue>(out.value)));
        REQUIRE(get<S64>(get<ColumnValue>(out.value)) == 1234567890);
    }

    SECTION("toDate(timestamp) returns the date a day after the epoch") {
        FunctionCall call;
        call.identifier = AutoString8("toDate");
        push_back(call.arguments, constant_s64(86400000));
        Term term{move(call)};

        Evaluated out = evaluate(term, ctx);
        REQUIRE(type_matches_tag<ColumnValue>(out.value));
        REQUIRE(get<S32>(get<ColumnValue>(out.value)) == date_from_days(1));
    }
}

TEST_CASE("evaluator - nested expression evaluation in collection writes", "[cql.engine.execute.evaluator]") {
    DynamicArray<Term> values;
    push_back(values, constant_s64(4));
    EvalContext ctx{.values = values};

    ListOrVectorLiteral list{};
    push_back(list.elements, Term{ArithmeticOperation{BinaryArithmeticOperation{constant_s64(1), ArithmeticOperator::plus, constant_s64(2)}}});
    push_back(list.elements, Term{BindMarker{}});

    FunctionCall inner_call;
    inner_call.identifier = AutoString8("minTimeuuid");
    push_back(inner_call.arguments, constant_s64(0));

    FunctionCall outer_call;
    outer_call.identifier = AutoString8("toTimestamp");
    push_back(outer_call.arguments, Term{move(inner_call)});
    push_back(list.elements, Term{move(outer_call)});

    Term      term{move(list)};
    Evaluated evaluated = evaluate(term, ctx);

    type::Type       list_type = type::create_list(type::Basic::bigint);
    DynamicArray<U8> buf;
    write_column_value(buf, *resolve_evaluated(evaluated, list_type, ctx), list_type);

    REQUIRE(codec::stored_size(buf.ptr, list_type) == buf.length);
    auto out = codec::decode_stored(buf.ptr, buf.length, list_type);
    REQUIRE(type_matches_tag<DynamicArray<NestedColumnValue>>(out));
    auto& arr = get<DynamicArray<NestedColumnValue>>(out);
    REQUIRE(arr.length == 3);
    REQUIRE(get<S64>(arr[0].value) == 3);
    REQUIRE(get<S64>(arr[1].value) == 4);
    REQUIRE(get<S64>(arr[2].value) == 0);
}
