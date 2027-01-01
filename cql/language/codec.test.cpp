#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.bytes;
import plexdb.tagged_union;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;
import plexdb.test.throwing_asserts;

import cql.language.codec;
import cql.language.column_value;
import cql.language.types;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

namespace {
    DynamicArray<U8> bytes(std::initializer_list<U8> list) {
        DynamicArray<U8> out;
        for (U8 b : list) {
            push_back(out, b);
        }
        return out;
    }

    VarInt varint(bool negative, std::initializer_list<U8> magnitude) {
        return VarInt{.negative = negative, .magnitude = bytes(magnitude)};
    }

    Inet inet_v4(U8 a, U8 b, U8 c, U8 d) {
        Inet v{};
        v.v4[0] = a;
        v.v4[1] = b;
        v.v4[2] = c;
        v.v4[3] = d;
        return v;
    }

    Inet inet_v6(U8 fill) {
        Inet v{};
        v.is_v6 = true;
        for (U64 i = 0; i < 16; i++) {
            v.v6[i] = fill;
        }
        return v;
    }

    UUID uuid(U8 fill, U8 version) {
        UUID v{};
        for (U64 i = 0; i < UUID::length; i++) {
            v.value[i] = fill;
        }
        v.value[6] = U8((version << 4) | (fill & 0x0F));
        return v;
    }

    Blob blob(std::initializer_list<U8> list) {
        return Blob{.value = bytes(list)};
    }

    // values of each basic type, in ascending order where the type has one
    DynamicArray<ColumnValue> samples(type::Basic b) {
        DynamicArray<ColumnValue> out;
        auto                      add = [&](ColumnValue v) {
            push_back(out, move(v));
        };
        switch (b) {
            case type::Basic::boolean:
                add(ColumnValue{U8(0)});
                add(ColumnValue{U8(1)});
                break;
            case type::Basic::tinyint:
                add(ColumnValue{U8(S8(-128))});
                add(ColumnValue{U8(S8(-1))});
                add(ColumnValue{U8(0)});
                add(ColumnValue{U8(127)});
                break;
            case type::Basic::smallint:
                add(ColumnValue{S16(-30000)});
                add(ColumnValue{S16(0)});
                add(ColumnValue{S16(0x0102)});
                break;
            case type::Basic::int_:
                add(ColumnValue{S32(MIN_S32)});
                add(ColumnValue{S32(-1)});
                add(ColumnValue{S32(1)});
                add(ColumnValue{S32(MAX_S32)});
                break;
            case type::Basic::date:
                // a date is days since the epoch plus 2^31, ordered unsigned
                add(ColumnValue{S32(0)});
                add(ColumnValue{S32(1)});
                add(ColumnValue{S32(MAX_S32)});
                add(ColumnValue{S32(MIN_S32)});
                add(ColumnValue{S32(-1)});
                break;
            case type::Basic::bigint:
            case type::Basic::timestamp:
            case type::Basic::counter:
            case type::Basic::time:
                add(ColumnValue{S64(-2)});
                add(ColumnValue{S64(0)});
                add(ColumnValue{S64(1) << 40});
                break;
            case type::Basic::float_:
                add(ColumnValue{F32(-1.5f)});
                add(ColumnValue{F32(0.0f)});
                add(ColumnValue{F32(1.0f)});
                break;
            case type::Basic::double_:
                add(ColumnValue{F64(-1e300)});
                add(ColumnValue{F64(1.0)});
                add(ColumnValue{F64(2.5)});
                break;
            case type::Basic::ascii:
            case type::Basic::text:
            case type::Basic::varchar:
                add(ColumnValue{AutoString8("")});
                add(ColumnValue{AutoString8("a")});
                add(ColumnValue{AutoString8("ab")});
                add(ColumnValue{AutoString8("b")});
                break;
            case type::Basic::blob:
            case type::Basic::hex:
                add(ColumnValue{blob({})});
                add(ColumnValue{blob({0x00, 0xFF})});
                add(ColumnValue{blob({0x01})});
                break;
            case type::Basic::uuid:
                add(ColumnValue{uuid(0x11, 4)});
                add(ColumnValue{uuid(0x22, 4)});
                break;
            case type::Basic::timeuuid:
                add(ColumnValue{uuid(0x11, 1)});
                add(ColumnValue{uuid(0x22, 1)});
                break;
            case type::Basic::inet:
                add(ColumnValue{inet_v4(10, 0, 0, 1)});
                add(ColumnValue{inet_v4(127, 0, 0, 1)});
                add(ColumnValue{inet_v6(0xFE)});
                break;
            case type::Basic::varint:
                add(ColumnValue{varint(true, {0x01, 0x00})});
                add(ColumnValue{varint(true, {0x01})});
                add(ColumnValue{varint(false, {0x80})});
                add(ColumnValue{varint(false, {0x01, 0x00})});
                break;
            case type::Basic::decimal:
                add(ColumnValue{
                    Decimal{.scale = 2, .unscaled = varint(true, {0x80})}
                });
                add(ColumnValue{
                    Decimal{.scale = 3, .unscaled = varint(false, {0x27, 0x0F})}
                });
                add(ColumnValue{
                    Decimal{.scale = 0, .unscaled = varint(false, {0x7B})}
                });
                break;
            case type::Basic::duration:
                add(ColumnValue{
                    Duration{.months = 1, .days = 2, .nanoseconds = 3}
                });
                add(ColumnValue{
                    Duration{.months = -1, .days = 0, .nanoseconds = -3600000000000}
                });
                break;
            case type::Basic::COUNT:
                break;
        }
        return out;
    }

    DynamicArray<U8> stored(const ColumnValue& v, const type::Type& t) {
        DynamicArray<U8> out;
        codec::append_stored(out, v, t);
        return out;
    }

    DynamicArray<U8> body(const ColumnValue& v, const type::Type& t) {
        DynamicArray<U8> out;
        codec::append_body(out, v, t);
        return out;
    }

    void require_bytes(const DynamicArray<U8>& got, const DynamicArray<U8>& want) {
        REQUIRE(got.length == want.length);
        for (U64 i = 0; i < got.length; i++) {
            INFO("byte " << i);
            CHECK(got[i] == want[i]);
        }
    }

    void require_round_trip(const ColumnValue& v, const type::Type& t) {
        DynamicArray<U8> s = stored(v, t);
        REQUIRE(codec::stored_size(s.ptr, t) == s.length);
        REQUIRE(NestedColumnValue{codec::decode_stored(s.ptr, s.length, t)} == NestedColumnValue{v});
    }
}

TEST_CASE("every basic type round-trips through its stored form", "[cql.codec]") {
    for (U8 i = 0; i < U8(type::Basic::COUNT); i++) {
        type::Basic b = type::Basic(i);
        INFO("basic type " << int(i));
        DynamicArray<ColumnValue> values = samples(b);
        REQUIRE(values.length >= 2);
        for (const ColumnValue& v : values) {
            REQUIRE(codec::holds(v, b));
            require_round_trip(v, type::Type{b});
            DynamicArray<U8> s     = stored(v, type::Type{b});
            U64              width = codec::fixed_width(b);
            REQUIRE(s.length == (width != 0 ? width : codec::LENGTH_PREFIX_BYTES + body(v, type::Type{b}).length));
        }
    }
}

TEST_CASE("the body of a stored value is its native value", "[cql.codec]") {
    auto check = [](const ColumnValue& value, const type::Type& type) {
        CAPTURE(to_str(type), to_str(value, type));
        DynamicArray<U8> stored, native, from_body;
        codec::append_stored(stored, value, type);
        codec::append_value(native, value, type);
        codec::append_value(from_body, codec::stored_body({stored.ptr, stored.length}, type));
        CHECK(from_body == native);
    };
    for (U64 b = 0; b < U64(type::Basic::COUNT); b++) {
        for (const ColumnValue& value : samples(type::Basic(b))) {
            check(value, type::create_basic(type::Basic(b)));
        }
    }
    DynamicArray<NestedColumnValue> list;
    push_back(list, NestedColumnValue{ColumnValue{S32(1)}});
    check(ColumnValue{list}, type::create_list(type::Basic::int_, true));
    check(ColumnValue{list}, type::create_vector(type::Basic::int_, 1));
    check(ColumnValue{DynamicArray<NestedColumnValue>{}}, type::create_list(type::Basic::int_, true));
}

TEST_CASE("compare_stored orders like compare_column_value", "[cql.codec]") {
    for (U8 i = 0; i < U8(type::Basic::COUNT); i++) {
        type::Basic b = type::Basic(i);
        if (b == type::Basic::duration) {
            continue;
        }
        INFO("basic type " << int(i));
        DynamicArray<ColumnValue> values = samples(b);
        for (U64 x = 0; x < values.length; x++) {
            for (U64 y = 0; y < values.length; y++) {
                DynamicArray<U8> sx = stored(values[x], type::Type{b});
                DynamicArray<U8> sy = stored(values[y], type::Type{b});
                S32              c  = codec::compare_stored(sx.ptr, sx.length, sy.ptr, sy.length, b);
                CHECK(c == compare_column_value(values[x], values[y], b));
                CHECK(c == (x < y ? -1 : (x > y ? 1 : 0)));
            }
        }
    }
}

TEST_CASE("bodies are the native protocol serialization", "[cql.codec]") {
    using B = type::Basic;
    require_bytes(body(ColumnValue{U8(1)}, type::Type{B::boolean}), bytes({0x01}));
    require_bytes(body(ColumnValue{U8(S8(-1))}, type::Type{B::tinyint}), bytes({0xFF}));
    require_bytes(body(ColumnValue{S16(0x0102)}, type::Type{B::smallint}), bytes({0x01, 0x02}));
    require_bytes(body(ColumnValue{S32(1)}, type::Type{B::int_}), bytes({0x00, 0x00, 0x00, 0x01}));
    require_bytes(body(ColumnValue{S64(-2)}, type::Type{B::bigint}), bytes({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFE}));
    require_bytes(body(ColumnValue{F32(1.0f)}, type::Type{B::float_}), bytes({0x3F, 0x80, 0x00, 0x00}));
    require_bytes(body(ColumnValue{F64(1.0)}, type::Type{B::double_}), bytes({0x3F, 0xF0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}));
    require_bytes(body(ColumnValue{AutoString8("ab")}, type::Type{B::text}), bytes({0x61, 0x62}));
    require_bytes(body(ColumnValue{inet_v4(127, 0, 0, 1)}, type::Type{B::inet}), bytes({0x7F, 0x00, 0x00, 0x01}));
    require_bytes(body(ColumnValue{varint(false, {0x80})}, type::Type{B::varint}), bytes({0x00, 0x80}));
    require_bytes(body(ColumnValue{varint(true, {0x01})}, type::Type{B::varint}), bytes({0xFF}));
    require_bytes(body(ColumnValue{
                           Decimal{.scale = 2, .unscaled = varint(false, {0x80})}
    },
                       type::Type{B::decimal}),
                  bytes({0x00, 0x00, 0x00, 0x02, 0x00, 0x80}));
    // zigzag: 1 -> 2, 2 -> 4, -3 -> 5
    require_bytes(body(ColumnValue{
                           Duration{.months = 1, .days = 2, .nanoseconds = -3}
    },
                       type::Type{B::duration}),
                  bytes({0x02, 0x04, 0x05}));

    SECTION("a variable-width stored value is a native [bytes] value") {
        require_bytes(stored(ColumnValue{AutoString8("ab")}, type::Type{B::text}), bytes({0x00, 0x00, 0x00, 0x02, 0x61, 0x62}));
        DynamicArray<U8> value;
        codec::append_value(value, ColumnValue{AutoString8("ab")}, type::Type{B::text});
        require_bytes(value, stored(ColumnValue{AutoString8("ab")}, type::Type{B::text}));
    }

    SECTION("a fixed-width stored value has no length") {
        require_bytes(stored(ColumnValue{S32(1)}, type::Type{B::int_}), bytes({0x00, 0x00, 0x00, 0x01}));
    }

    SECTION("null is a -1 length") {
        DynamicArray<U8> value;
        codec::append_value(value, ColumnValue{Null{}}, type::Type{B::int_});
        require_bytes(value, bytes({0xFF, 0xFF, 0xFF, 0xFF}));
    }
}

TEST_CASE("collections use the native protocol layout", "[cql.codec]") {
    using B = type::Basic;

    SECTION("set elements are written in key order") {
        DynamicTaggedSet<NestedColumnValue> set{};
        insert(set, NestedColumnValue{ColumnValue{S32(3)}});
        insert(set, NestedColumnValue{ColumnValue{S32(1)}});
        insert(set, NestedColumnValue{ColumnValue{S32(2)}});
        ColumnValue v{move(set)};
        type::Type  t = type::create_set(B::int_);
        require_bytes(body(v, t), bytes({0, 0, 0, 3, 0, 0, 0, 4, 0, 0, 0, 1, 0, 0, 0, 4, 0, 0, 0, 2, 0, 0, 0, 4, 0, 0, 0, 3}));
        require_round_trip(v, t);
    }

    SECTION("list and map") {
        DynamicArray<NestedColumnValue> list{};
        push_back(list, NestedColumnValue{ColumnValue{AutoString8("x")}});
        push_back(list, NestedColumnValue{ColumnValue{AutoString8("")}});
        require_round_trip(ColumnValue{move(list)}, type::create_list(B::text));

        DynamicTaggedMap<NestedColumnValue, NestedColumnValue> map{};
        insert(map, NestedColumnValue{ColumnValue{AutoString8("k2")}}, NestedColumnValue{ColumnValue{S64(-1)}});
        insert(map, NestedColumnValue{ColumnValue{AutoString8("k1")}}, NestedColumnValue{ColumnValue{S64(42)}});
        require_round_trip(ColumnValue{move(map)}, type::create_map(B::text, B::bigint));
    }

    SECTION("vectors concatenate fixed-width elements and vint-prefix the rest") {
        DynamicArray<NestedColumnValue> floats{};
        push_back(floats, NestedColumnValue{ColumnValue{F32(1.0f)}});
        push_back(floats, NestedColumnValue{ColumnValue{F32(1.0f)}});
        ColumnValue fv{move(floats)};
        type::Type  ft = type::create_vector(B::float_, 2);
        require_bytes(body(fv, ft), bytes({0x3F, 0x80, 0, 0, 0x3F, 0x80, 0, 0}));
        require_round_trip(fv, ft);

        DynamicArray<NestedColumnValue> texts{};
        push_back(texts, NestedColumnValue{ColumnValue{AutoString8("ab")}});
        push_back(texts, NestedColumnValue{ColumnValue{AutoString8("")}});
        ColumnValue tv{move(texts)};
        type::Type  tt = type::create_vector(B::text, 2);
        require_bytes(body(tv, tt), bytes({0x02, 0x61, 0x62, 0x00}));
        require_round_trip(tv, tt);
    }

    SECTION("vector elements are prefixed unless Cassandra fixes their length") {
        // smallint, tinyint, date and time are fixed-width when stored, but not in a vector
        DynamicArray<NestedColumnValue> shorts{};
        push_back(shorts, NestedColumnValue{ColumnValue{S16(1)}});
        push_back(shorts, NestedColumnValue{ColumnValue{S16(-1)}});
        ColumnValue sv{move(shorts)};
        type::Type  st = type::create_vector(B::smallint, 2);
        require_bytes(body(sv, st), bytes({0x02, 0x00, 0x01, 0x02, 0xFF, 0xFF}));
        require_round_trip(sv, st);

        DynamicArray<NestedColumnValue> dates{};
        push_back(dates, NestedColumnValue{ColumnValue{S32(0x7FFFFFFF)}});
        ColumnValue dv{move(dates)};
        type::Type  dt = type::create_vector(B::date, 1);
        require_bytes(body(dv, dt), bytes({0x04, 0x7F, 0xFF, 0xFF, 0xFF}));
        require_round_trip(dv, dt);

        DynamicArray<NestedColumnValue> tiny{};
        push_back(tiny, NestedColumnValue{ColumnValue{U8(7)}});
        ColumnValue yv{move(tiny)};
        type::Type  yt = type::create_vector(B::tinyint, 1);
        require_bytes(body(yv, yt), bytes({0x01, 0x07}));
        require_round_trip(yv, yt);

        DynamicArray<NestedColumnValue> times{};
        push_back(times, NestedColumnValue{ColumnValue{S64(5)}});
        ColumnValue mv{move(times)};
        type::Type  mt = type::create_vector(B::time, 1);
        require_bytes(body(mv, mt), bytes({0x08, 0, 0, 0, 0, 0, 0, 0, 5}));
        require_round_trip(mv, mt);
    }

    SECTION("a vector of fixed-length vectors concatenates them, of variable ones prefixes them") {
        auto ints = [](S32 a, S32 b) {
            DynamicArray<NestedColumnValue> inner{};
            push_back(inner, NestedColumnValue{ColumnValue{a}});
            push_back(inner, NestedColumnValue{ColumnValue{b}});
            return NestedColumnValue{ColumnValue{move(inner)}};
        };
        DynamicArray<NestedColumnValue> outer{};
        push_back(outer, ints(1, 2));
        push_back(outer, ints(3, 4));
        ColumnValue v{move(outer)};
        type::Type  t = type::create_vector(type::create_vector(B::int_, 2), 2);
        require_bytes(body(v, t), bytes({0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 4}));
        require_round_trip(v, t);

        DynamicArray<NestedColumnValue> inner{};
        push_back(inner, NestedColumnValue{ColumnValue{AutoString8("a")}});
        DynamicArray<NestedColumnValue> texts{};
        push_back(texts, NestedColumnValue{ColumnValue{move(inner)}});
        ColumnValue tv{move(texts)};
        type::Type  tt = type::create_vector(type::create_vector(B::text, 1), 1);
        require_bytes(body(tv, tt), bytes({0x02, 0x01, 0x61}));
        require_round_trip(tv, tt);
    }

    SECTION("tuple fields may be null") {
        DynamicArray<type::Type> elements{};
        push_back(elements, type::create_basic(B::int_));
        push_back(elements, type::create_basic(B::text));
        type::Type                      t = type::create_tuple(move(elements));
        DynamicArray<NestedColumnValue> fields{};
        push_back(fields, NestedColumnValue{ColumnValue{Null{}}});
        push_back(fields, NestedColumnValue{ColumnValue{AutoString8("z")}});
        ColumnValue v{move(fields)};
        require_bytes(body(v, t), bytes({0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 1, 0x7A}));
        require_round_trip(v, t);
    }

    SECTION("a UDT value with fewer fields than its type reads the rest as null") {
        type::UDT udt{};
        push_back(udt.field_names, String8("a"));
        push_back(udt.field_names, String8("b"));
        push_back(udt.field_types, type::create_basic(B::int_));
        push_back(udt.field_types, type::create_basic(B::text));
        type::Type t = type::create_udt(&udt);

        DynamicArray<NestedColumnValue> written{};
        push_back(written, NestedColumnValue{ColumnValue{S32(7)}});
        DynamicArray<U8> s = stored(ColumnValue{move(written)}, t);

        ColumnValue out = codec::decode_stored(s.ptr, s.length, t);
        auto&       got = get<DynamicArray<NestedColumnValue>>(out);
        REQUIRE(got.length == 2);
        REQUIRE(get<S32>(got[0].value) == 7);
        REQUIRE(type_matches_tag<Null>(got[1].value));
    }
}

TEST_CASE("a damaged body never decodes past its end", "[cql.codec]") {
    using B = type::Basic;

    DynamicArray<NestedColumnValue> texts{};
    push_back(texts, NestedColumnValue{ColumnValue{AutoString8("ab")}});
    push_back(texts, NestedColumnValue{ColumnValue{AutoString8("c")}});
    DynamicTaggedSet<NestedColumnValue> set{};
    insert(set, NestedColumnValue{ColumnValue{S32(1)}});
    DynamicTaggedMap<NestedColumnValue, NestedColumnValue> map{};
    insert(map, NestedColumnValue{ColumnValue{inet_v4(1, 2, 3, 4)}}, NestedColumnValue{ColumnValue{Decimal{.scale = 2, .unscaled = varint(false, {5})}}});
    DynamicArray<type::Type> fields{};
    push_back(fields, type::create_basic(B::text));
    push_back(fields, type::create_basic(B::text));

    struct Case {
        ColumnValue value;
        type::Type  type;
    };
    const Case cases[]{
        {ColumnValue{texts}, type::create_list(B::text)},
        {ColumnValue{texts}, type::create_vector(B::text, 2)},
        {ColumnValue{texts}, type::create_tuple(move(fields))},
        {ColumnValue{move(set)}, type::create_set(B::int_)},
        {ColumnValue{move(map)}, type::create_map(B::inet, B::decimal)},
    };
    for (const Case& c : cases) {
        DynamicArray<U8> whole = body(c.value, c.type);
        for (U64 at = 0; at < whole.length; at++) {
            for (U8 flip : {0x00, 0x01, 0x7F, 0x80, 0xFF}) {
                // @note a copy of its own, so that a sanitizer sees reads past the end
                DynamicArray<U8> damaged;
                put_bytes(damaged, whole.ptr, flip == 0 ? at : whole.length);
                if (flip != 0) {
                    damaged[at] ^= flip;
                }
                ThrowingAsserts throwing;
                try {
                    codec::decode_body(damaged.ptr, damaged.length, c.type);
                } catch (const AssertFailed&) {
                }
            }
        }
    }
    SUCCEED();
}
