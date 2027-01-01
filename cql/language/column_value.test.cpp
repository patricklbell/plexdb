#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;

import cql.language.column_value;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

// @note sets and maps iterate in the order their elements were added, which equality and hash
// must not depend on
TEST_CASE("NestedColumnValue set equality and hash are independent of insertion order", "[cql.language.column_value]") {
    DynamicTaggedSet<NestedColumnValue> a{};
    insert(a, NestedColumnValue{ColumnValue{S64(1)}});
    insert(a, NestedColumnValue{ColumnValue{S64(2)}});
    insert(a, NestedColumnValue{ColumnValue{S64(3)}});

    DynamicTaggedSet<NestedColumnValue> b{};
    insert(b, NestedColumnValue{ColumnValue{S64(3)}});
    insert(b, NestedColumnValue{ColumnValue{S64(1)}});
    insert(b, NestedColumnValue{ColumnValue{S64(2)}});

    NestedColumnValue va{ColumnValue{move(a)}};
    NestedColumnValue vb{ColumnValue{move(b)}};

    REQUIRE(va == vb);
    REQUIRE(hash(va) == hash(vb));
}

TEST_CASE("NestedColumnValue map equality and hash are independent of insertion order", "[cql.language.column_value]") {
    DynamicTaggedMap<NestedColumnValue, NestedColumnValue> a{};
    insert(a, NestedColumnValue{ColumnValue{AutoString8("k1")}}, NestedColumnValue{ColumnValue{S64(1)}});
    insert(a, NestedColumnValue{ColumnValue{AutoString8("k2")}}, NestedColumnValue{ColumnValue{S64(2)}});

    DynamicTaggedMap<NestedColumnValue, NestedColumnValue> b{};
    insert(b, NestedColumnValue{ColumnValue{AutoString8("k2")}}, NestedColumnValue{ColumnValue{S64(2)}});
    insert(b, NestedColumnValue{ColumnValue{AutoString8("k1")}}, NestedColumnValue{ColumnValue{S64(1)}});

    NestedColumnValue va{ColumnValue{move(a)}};
    NestedColumnValue vb{ColumnValue{move(b)}};

    REQUIRE(va == vb);
    REQUIRE(hash(va) == hash(vb));
}

TEST_CASE("NestedColumnValue set inequality still detected across insertion orders", "[cql.language.column_value]") {
    DynamicTaggedSet<NestedColumnValue> a{};
    insert(a, NestedColumnValue{ColumnValue{S64(1)}});
    insert(a, NestedColumnValue{ColumnValue{S64(2)}});

    DynamicTaggedSet<NestedColumnValue> b{};
    insert(b, NestedColumnValue{ColumnValue{S64(3)}});
    insert(b, NestedColumnValue{ColumnValue{S64(1)}});

    NestedColumnValue va{ColumnValue{move(a)}};
    NestedColumnValue vb{ColumnValue{move(b)}};

    REQUIRE_FALSE(va == vb);
}

TEST_CASE("NestedColumnValue float hash agrees with equality for signed zero", "[cql.language.column_value]") {
    NestedColumnValue pos_zero{ColumnValue{F64(0.0)}};
    NestedColumnValue neg_zero{ColumnValue{F64(-0.0)}};

    REQUIRE(pos_zero == neg_zero);
    REQUIRE(hash(pos_zero) == hash(neg_zero));

    NestedColumnValue pos_zero_f32{ColumnValue{F32(0.0f)}};
    NestedColumnValue neg_zero_f32{ColumnValue{F32(-0.0f)}};

    REQUIRE(pos_zero_f32 == neg_zero_f32);
    REQUIRE(hash(pos_zero_f32) == hash(neg_zero_f32));
}
