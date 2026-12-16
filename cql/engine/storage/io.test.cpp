#include <catch2/catch_test_macros.hpp>

#include <plexdb/test_macros/test_macros.h>

import plexdb.base;
import plexdb.coroutine;
import plexdb.tagged_union;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.language.column_value;
import cql.language.types;
import cql.language.statements;
import cql.engine.execute.evaluator;
import cql.engine.storage.io;
import cql.language.codec;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;
using namespace cql::io;

struct Buffer {
    DynamicArray<U8> data{};
    U64              cursor = 0;

    ColumnValue read(const type::Type& t) {
        U64 size = codec::stored_size(data.ptr + cursor, t);
        REQUIRE(cursor + size <= data.length);
        ColumnValue v = codec::decode_stored(data.ptr + cursor, size, t);
        cursor += size;
        return v;
    }
    ColumnValue read(type::Basic b) {
        return read(type::Type{b});
    }
};

TEST_CASE("io roundtrip - scalar types", "[cql.engine.storage.io]") {
    SECTION("text") {
        Buffer      buf;
        ColumnValue in{AutoString8("hello world")};
        write_column_value(buf.data, in, type::create_basic(type::Basic::text));
        auto out = buf.read(type::Basic::text);
        REQUIRE(type_matches_tag<AutoString8>(out));
        REQUIRE(get<AutoString8>(out) == "hello world");
    }

    SECTION("empty text") {
        Buffer      buf;
        ColumnValue in{AutoString8("")};
        write_column_value(buf.data, in, type::create_basic(type::Basic::text));
        auto out = buf.read(type::Basic::text);
        REQUIRE(type_matches_tag<AutoString8>(out));
        REQUIRE(get<AutoString8>(out).length == 0);
    }

    SECTION("int") {
        Buffer      buf;
        ColumnValue in{S32(-42)};
        write_column_value(buf.data, in, type::create_basic(type::Basic::int_));
        auto out = buf.read(type::Basic::int_);
        REQUIRE(type_matches_tag<S32>(out));
        REQUIRE(get<S32>(out) == -42);
    }

    SECTION("bigint") {
        Buffer      buf;
        ColumnValue in{S64(9999999999LL)};
        write_column_value(buf.data, in, type::create_basic(type::Basic::bigint));
        auto out = buf.read(type::Basic::bigint);
        REQUIRE(type_matches_tag<S64>(out));
        REQUIRE(get<S64>(out) == 9999999999LL);
    }

    SECTION("smallint") {
        Buffer      buf;
        ColumnValue in{S16(-32000)};
        write_column_value(buf.data, in, type::create_basic(type::Basic::smallint));
        auto out = buf.read(type::Basic::smallint);
        REQUIRE(type_matches_tag<S16>(out));
        REQUIRE(get<S16>(out) == -32000);
    }

    SECTION("boolean") {
        Buffer      buf;
        ColumnValue in_t{U8(1)};
        write_column_value(buf.data, in_t, type::create_basic(type::Basic::boolean));
        auto out_t = buf.read(type::Basic::boolean);
        REQUIRE(type_matches_tag<U8>(out_t));
        REQUIRE(get<U8>(out_t) == 1);

        Buffer      buf2;
        ColumnValue in_f{U8(0)};
        write_column_value(buf2.data, in_f, type::create_basic(type::Basic::boolean));
        auto out_f = buf2.read(type::Basic::boolean);
        REQUIRE(get<U8>(out_f) == 0);
    }

    SECTION("float") {
        Buffer      buf;
        ColumnValue in{F32(3.14f)};
        write_column_value(buf.data, in, type::create_basic(type::Basic::float_));
        auto out = buf.read(type::Basic::float_);
        REQUIRE(type_matches_tag<F32>(out));
        REQUIRE(get<F32>(out) == 3.14f);
    }

    SECTION("double") {
        Buffer      buf;
        ColumnValue in{F64(-2.71828)};
        write_column_value(buf.data, in, type::create_basic(type::Basic::double_));
        auto out = buf.read(type::Basic::double_);
        REQUIRE(type_matches_tag<F64>(out));
        REQUIRE(get<F64>(out) == -2.71828);
    }

    SECTION("uuid") {
        Buffer buf;
        UUID   id;
        for (U64 i = 0; i < 16; i++) {
            id.value[i] = static_cast<U8>(i + 1);
        }
        ColumnValue in{id};
        write_column_value(buf.data, in, type::create_basic(type::Basic::uuid));
        auto out = buf.read(type::Basic::uuid);
        REQUIRE(type_matches_tag<UUID>(out));
        REQUIRE(get<UUID>(out) == id);
    }
}

TEST_CASE("io roundtrip - inet", "[cql.engine.storage.io]") {
    SECTION("ipv4") {
        Buffer buf;
        Inet   addr;
        addr.is_v6 = false;
        addr.v4[0] = 192;
        addr.v4[1] = 168;
        addr.v4[2] = 1;
        addr.v4[3] = 42;
        ColumnValue in{addr};
        write_column_value(buf.data, in, type::create_basic(type::Basic::inet));
        auto out = buf.read(type::Basic::inet);
        REQUIRE(type_matches_tag<Inet>(out));
        REQUIRE(get<Inet>(out) == addr);
    }

    SECTION("ipv6") {
        Buffer buf;
        Inet   addr;
        addr.is_v6 = true;
        for (int i = 0; i < 16; i++) {
            addr.v6[i] = static_cast<U8>(i * 0x11);
        }
        ColumnValue in{addr};
        write_column_value(buf.data, in, type::create_basic(type::Basic::inet));
        auto out = buf.read(type::Basic::inet);
        REQUIRE(type_matches_tag<Inet>(out));
        REQUIRE(get<Inet>(out) == addr);
    }
}

TEST_CASE("io roundtrip - varint", "[cql.engine.storage.io]") {
    SECTION("positive") {
        Buffer buf;
        VarInt val;
        val.negative = false;
        push_back(val.magnitude, U8(0x01));
        push_back(val.magnitude, U8(0x00));
        ColumnValue in{val};
        write_column_value(buf.data, in, type::create_basic(type::Basic::varint));
        auto out = buf.read(type::Basic::varint);
        REQUIRE(type_matches_tag<VarInt>(out));
        REQUIRE(get<VarInt>(out) == val);
    }

    SECTION("negative") {
        Buffer buf;
        VarInt val;
        val.negative = true;
        push_back(val.magnitude, U8(0xFF));
        ColumnValue in{val};
        write_column_value(buf.data, in, type::create_basic(type::Basic::varint));
        auto out = buf.read(type::Basic::varint);
        REQUIRE(type_matches_tag<VarInt>(out));
        REQUIRE(get<VarInt>(out) == val);
    }

    SECTION("zero") {
        Buffer buf;
        VarInt val;
        val.negative = false;
        ColumnValue in{val};
        write_column_value(buf.data, in, type::create_basic(type::Basic::varint));
        auto out = buf.read(type::Basic::varint);
        REQUIRE(type_matches_tag<VarInt>(out));
        REQUIRE(get<VarInt>(out).magnitude.length == 0);
    }
}

TEST_CASE("io roundtrip - decimal", "[cql.engine.storage.io]") {
    Buffer  buf;
    Decimal val;
    val.scale             = 3;
    val.unscaled.negative = false;
    push_back(val.unscaled.magnitude, U8(0x27));
    push_back(val.unscaled.magnitude, U8(0x0F));
    ColumnValue in{val};
    write_column_value(buf.data, in, type::create_basic(type::Basic::decimal));
    auto out = buf.read(type::Basic::decimal);
    REQUIRE(type_matches_tag<Decimal>(out));
    REQUIRE(get<Decimal>(out) == val);
}

TEST_CASE("io roundtrip - duration", "[cql.engine.storage.io]") {
    Buffer      buf;
    Duration    val{.months = 1, .days = 15, .nanoseconds = 3600000000000LL};
    ColumnValue in{val};
    write_column_value(buf.data, in, type::create_basic(type::Basic::duration));
    auto out = buf.read(type::Basic::duration);
    REQUIRE(type_matches_tag<Duration>(out));
    REQUIRE(get<Duration>(out) == val);
}

TEST_CASE("io roundtrip - collections", "[cql.engine.storage.io]") {
    SECTION("list<text>") {
        Buffer                          buf;
        type::Type                      t = type::create_list(type::Basic::text);
        DynamicArray<NestedColumnValue> arr{};
        push_back(arr, NestedColumnValue{ColumnValue{AutoString8("alpha")}});
        push_back(arr, NestedColumnValue{ColumnValue{AutoString8("beta")}});
        push_back(arr, NestedColumnValue{ColumnValue{AutoString8("gamma")}});
        ColumnValue in{move(arr)};
        write_column_value(buf.data, in, t);
        auto out = buf.read(t);
        REQUIRE(type_matches_tag<DynamicArray<NestedColumnValue>>(out));
        auto& got = get<DynamicArray<NestedColumnValue>>(out);
        REQUIRE(got.length == 3);
        REQUIRE(get<AutoString8>(got[0].value) == "alpha");
        REQUIRE(get<AutoString8>(got[1].value) == "beta");
        REQUIRE(get<AutoString8>(got[2].value) == "gamma");
    }

    SECTION("list<int>") {
        Buffer                          buf;
        type::Type                      t = type::create_list(type::Basic::int_);
        DynamicArray<NestedColumnValue> arr{};
        push_back(arr, NestedColumnValue{ColumnValue{S32(1)}});
        push_back(arr, NestedColumnValue{ColumnValue{S32(-99)}});
        push_back(arr, NestedColumnValue{ColumnValue{S32(0)}});
        ColumnValue in{move(arr)};
        write_column_value(buf.data, in, t);
        auto out = buf.read(t);
        REQUIRE(type_matches_tag<DynamicArray<NestedColumnValue>>(out));
        auto& got = get<DynamicArray<NestedColumnValue>>(out);
        REQUIRE(got.length == 3);
        REQUIRE(get<S32>(got[0].value) == 1);
        REQUIRE(get<S32>(got[1].value) == -99);
        REQUIRE(get<S32>(got[2].value) == 0);
    }

    SECTION("empty list") {
        Buffer                          buf;
        type::Type                      t = type::create_list(type::Basic::bigint);
        DynamicArray<NestedColumnValue> arr{};
        ColumnValue                     in{move(arr)};
        write_column_value(buf.data, in, t);
        auto out = buf.read(t);
        REQUIRE(type_matches_tag<DynamicArray<NestedColumnValue>>(out));
        REQUIRE(get<DynamicArray<NestedColumnValue>>(out).length == 0);
    }

    SECTION("vector<float>") {
        Buffer                          buf;
        type::Type                      t = type::create_vector(type::Basic::float_, 3);
        DynamicArray<NestedColumnValue> arr{};
        push_back(arr, NestedColumnValue{ColumnValue{F32(1.0f)}});
        push_back(arr, NestedColumnValue{ColumnValue{F32(2.5f)}});
        push_back(arr, NestedColumnValue{ColumnValue{F32(-0.5f)}});
        ColumnValue in{move(arr)};
        write_column_value(buf.data, in, t);
        auto out = buf.read(t);
        REQUIRE(type_matches_tag<DynamicArray<NestedColumnValue>>(out));
        auto& got = get<DynamicArray<NestedColumnValue>>(out);
        REQUIRE(got.length == 3);
        REQUIRE(get<F32>(got[0].value) == 1.0f);
        REQUIRE(get<F32>(got[1].value) == 2.5f);
        REQUIRE(get<F32>(got[2].value) == -0.5f);
    }

    SECTION("set<bigint>") {
        Buffer                        buf;
        type::Type                    t = type::create_set(type::Basic::bigint);
        DynamicSet<NestedColumnValue> s{};
        insert(s, NestedColumnValue{ColumnValue{S64(100LL)}});
        insert(s, NestedColumnValue{ColumnValue{S64(200LL)}});
        insert(s, NestedColumnValue{ColumnValue{S64(300LL)}});
        ColumnValue in{move(s)};
        write_column_value(buf.data, in, t);
        auto out = buf.read(t);
        REQUIRE(type_matches_tag<DynamicSet<NestedColumnValue>>(out));
        REQUIRE(length(get<DynamicSet<NestedColumnValue>>(out)) == 3);
    }

    SECTION("map<text,bigint>") {
        Buffer                                           buf;
        type::Type                                       t = type::create_map(type::Basic::text, type::Basic::bigint);
        DynamicMap<NestedColumnValue, NestedColumnValue> m{};
        insert(m, NestedColumnValue{ColumnValue{AutoString8("key1")}}, NestedColumnValue{ColumnValue{S64(42LL)}});
        insert(m, NestedColumnValue{ColumnValue{AutoString8("key2")}}, NestedColumnValue{ColumnValue{S64(-1LL)}});
        ColumnValue in{move(m)};
        write_column_value(buf.data, in, t);
        auto out = buf.read(t);
        REQUIRE(type_matches_tag<DynamicMap<NestedColumnValue, NestedColumnValue>>(out));
        REQUIRE(length(get<DynamicMap<NestedColumnValue, NestedColumnValue>>(out)) == 2);
    }
}

TEST_CASE("io to_str - scalars", "[cql.engine.storage.io]") {
    REQUIRE(to_str(ColumnValue{AutoString8("hello")}, type::Basic::text) == "hello");
    REQUIRE(to_str(ColumnValue{S32(42)}, type::Basic::int_) == "42");
    REQUIRE(to_str(ColumnValue{S64(-7LL)}, type::Basic::bigint) == "-7");
    REQUIRE(to_str(ColumnValue{S16(0)}, type::Basic::smallint) == "0");
    REQUIRE(to_str(ColumnValue{F64(0.0)}, type::Basic::double_).length > 0);
}

TEST_CASE("io to_str - uuid format", "[cql.engine.storage.io]") {
    UUID id;
    for (U64 i = 0; i < 16; i++) {
        id.value[i] = 0;
    }
    auto s = to_str(ColumnValue{id}, type::Basic::uuid);
    REQUIRE(s.length == 36);
    REQUIRE(s.c_str[8] == '-');
    REQUIRE(s.c_str[13] == '-');
    REQUIRE(s.c_str[18] == '-');
    REQUIRE(s.c_str[23] == '-');
}

TEST_CASE("io to_str - inet ipv4", "[cql.engine.storage.io]") {
    Inet addr;
    addr.is_v6 = false;
    addr.v4[0] = 127;
    addr.v4[1] = 0;
    addr.v4[2] = 0;
    addr.v4[3] = 1;
    REQUIRE(to_str(ColumnValue{addr}, type::Basic::inet) == "127.0.0.1");
}

TEST_CASE("io to_str - duration", "[cql.engine.storage.io]") {
    Duration d{.months = 2, .days = 3, .nanoseconds = 1000000LL};
    REQUIRE(to_str(ColumnValue{d}, type::Basic::duration) == "2mo3d1000000ns");
}

TEST_CASE("Type equality", "[cql.types]") {
    REQUIRE(type::create_basic(type::Basic::text) == type::create_basic(type::Basic::text));
    REQUIRE_FALSE(type::create_basic(type::Basic::text) == type::create_basic(type::Basic::int_));
    REQUIRE(type::create_list(type::Basic::int_) == type::create_list(type::Basic::int_));
    REQUIRE_FALSE(type::create_list(type::Basic::int_) == type::create_list(type::Basic::text));
    REQUIRE(type::create_set(type::Basic::uuid) == type::create_set(type::Basic::uuid));
    REQUIRE(type::create_map(type::Basic::text, type::Basic::bigint) == type::create_map(type::Basic::text, type::Basic::bigint));
    REQUIRE_FALSE(type::create_map(type::Basic::text, type::Basic::bigint) == type::create_map(type::Basic::bigint, type::Basic::text));
    REQUIRE(type::create_vector(type::Basic::float_, 3) == type::create_vector(type::Basic::float_, 3));
    REQUIRE_FALSE(type::create_vector(type::Basic::float_, 3) == type::create_vector(type::Basic::float_, 4));
    REQUIRE_FALSE(type::create_list(type::Basic::int_) == type::create_set(type::Basic::int_));
}

TEST_CASE("resolve_literal_scalar matches cast_write storage bytes", "[cql.engine.storage.io]") {
    auto same_bytes = [](Literal lit, type::Type t) {
        Optional<ColumnValue> rv = resolve_literal_scalar(lit, t);
        REQUIRE(rv.has_value());
        Buffer b1;
        write_column_value(b1.data, *rv, t);
        Buffer b2;
        write_evaluated_as_column_value(b2.data, Evaluated{lit}, t, EvalContext{});
        REQUIRE(b1.data.length == b2.data.length);
        for (U64 i = 0; i < b1.data.length; i++) {
            CHECK(b1.data[i] == b2.data[i]);
        }
    };
    using B = type::Basic;
    same_bytes(Literal{S64{42}}, type::create_basic(B::tinyint));
    same_bytes(Literal{S64{-7}}, type::create_basic(B::tinyint));
    same_bytes(Literal{S64{300}}, type::create_basic(B::smallint));
    same_bytes(Literal{S64{100000}}, type::create_basic(B::int_));
    same_bytes(Literal{S64{100000}}, type::create_basic(B::date));
    same_bytes(Literal{S64{1LL << 40}}, type::create_basic(B::bigint));
    same_bytes(Literal{S64{1LL << 40}}, type::create_basic(B::timestamp));
    same_bytes(Literal{S64{1LL << 40}}, type::create_basic(B::counter));
    same_bytes(Literal{S64{1LL << 40}}, type::create_basic(B::time));
    same_bytes(Literal{true}, type::create_basic(B::boolean));
    same_bytes(Literal{false}, type::create_basic(B::boolean));
    same_bytes(Literal{F64{1.5}}, type::create_basic(B::float_));
    same_bytes(Literal{F64{1.5}}, type::create_basic(B::double_));
    same_bytes(Literal{AutoString8{"hello"}}, type::create_basic(B::text));
    same_bytes(Literal{AutoString8{"hello"}}, type::create_basic(B::ascii));
    same_bytes(Literal{AutoString8{"hello"}}, type::create_basic(B::varchar));
    UUID u{};
    for (U64 i = 0; i < UUID::length; i++) {
        u.value[i] = static_cast<U8>(i);
    }
    same_bytes(Literal{u}, type::create_basic(B::uuid));
    UUID tu     = u;
    tu.value[6] = U8(0x10 | (tu.value[6] & 0x0f)); // a timeuuid is version 1
    same_bytes(Literal{tu}, type::create_basic(B::timeuuid));
    Blob bl{};
    push_back(bl.value, static_cast<U8>(0xde));
    push_back(bl.value, static_cast<U8>(0xad));
    same_bytes(Literal{bl}, type::create_basic(B::blob));
    same_bytes(Literal{bl}, type::create_basic(B::hex));
    Hex hx{};
    push_back(hx.value, static_cast<U8>(0xbe));
    push_back(hx.value, static_cast<U8>(0xef));
    same_bytes(Literal{hx}, type::create_basic(B::hex));
    same_bytes(Literal{
                   Duration{.months = 1, .days = 2, .nanoseconds = 3}
    },
               type::create_basic(B::duration));
}

// @note element types must be checked recursively, not just the outer container tag.
TEST_CASE("can_write_evaluated_as_column_value validates collection literal elements", "[cql.engine.storage.io]") {
    EvalContext ctx{};

    SECTION("list<int> literal with a mismatched element is rejected") {
        ListOrVectorLiteral lit{};
        push_back(lit.elements, Term{Literal{S64(1)}});
        push_back(lit.elements, Term{Literal{AutoString8("two")}});
        push_back(lit.elements, Term{Literal{S64(3)}});
        Evaluated eval = evaluate(Term{move(lit)}, ctx);
        REQUIRE_FALSE(can_write_evaluated_as_column_value(eval, type::create_list(type::Basic::int_), ctx));
    }

    SECTION("well-typed list<int> literal is accepted") {
        ListOrVectorLiteral lit{};
        push_back(lit.elements, Term{Literal{S64(1)}});
        push_back(lit.elements, Term{Literal{S64(2)}});
        Evaluated eval = evaluate(Term{move(lit)}, ctx);
        REQUIRE(can_write_evaluated_as_column_value(eval, type::create_list(type::Basic::int_), ctx));
    }

    SECTION("set<int> literal with a mismatched key is rejected") {
        SetLiteral lit{};
        push_back(lit.keys, Term{Literal{S64(1)}});
        push_back(lit.keys, Term{Literal{true}});
        Evaluated eval = evaluate(Term{move(lit)}, ctx);
        REQUIRE_FALSE(can_write_evaluated_as_column_value(eval, type::create_set(type::Basic::int_), ctx));
    }

    SECTION("map<text,int> literal with a mismatched value is rejected") {
        MapLiteral lit{};
        push_back(lit.key_values, Pair<Term, Term>{Term{Literal{AutoString8("k")}}, Term{Literal{AutoString8("not an int")}}});
        Evaluated eval = evaluate(Term{move(lit)}, ctx);
        REQUIRE_FALSE(can_write_evaluated_as_column_value(eval, type::create_map(type::Basic::text, type::Basic::int_), ctx));
    }

    SECTION("well-typed map<text,int> literal is accepted") {
        MapLiteral lit{};
        push_back(lit.key_values, Pair<Term, Term>{Term{Literal{AutoString8("k")}}, Term{Literal{S64(42)}}});
        Evaluated eval = evaluate(Term{move(lit)}, ctx);
        REQUIRE(can_write_evaluated_as_column_value(eval, type::create_map(type::Basic::text, type::Basic::int_), ctx));
    }
}

TEST_CASE("can_write_evaluated_as_column_value accepts float literal narrowing to a float column", "[cql.engine.storage.io]") {
    EvalContext ctx{};
    Evaluated   eval = evaluate(Term{Literal{F64(1.5)}}, ctx);
    REQUIRE(can_write_evaluated_as_column_value(eval, type::create_basic(type::Basic::float_), ctx));
}
