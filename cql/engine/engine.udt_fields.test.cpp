#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.engine;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

namespace {
    AutoString8 rows_of(Database& d, String8 cql) {
        CollectedRows rows = select(d, cql);
        AutoString8   out{""};
        String8       separator = "";
        for (const auto& row : rows.rows) {
            out       = out + separator + row;
            separator = " | ";
        }
        return out;
    }

    AutoString8 failure_of(Database& d, String8 cql) {
        engine::ExecutionResult result = run(d, cql, discard_rows());
        REQUIRE(type_matches_tag<engine::Failure>(result));
        return AutoString8(get<engine::Failure>(result).message);
    }

    void create(Database& d) {
        exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
        exec(d, "CREATE TYPE ks.p (a int, b text);");
    }
}

TEST_CASE("Fields of a non-frozen user type are updated and deleted one at a time", "[cql][engine][udt]") {
    Database d;
    create(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v p, f frozen<p>, i int);");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (0, {a: 1, b: 'x'});");

    exec(d, "UPDATE ks.t SET v.a = 2 WHERE k = 0;");
    CHECK(rows_of(d, "SELECT v.a, v.b FROM ks.t;") == "2, x");
    exec(d, "UPDATE ks.t SET v.a = 3, v.b = 'y' WHERE k = 0;");
    CHECK(rows_of(d, "SELECT v.a, v.b FROM ks.t;") == "3, y");
    exec(d, "DELETE v.b FROM ks.t WHERE k = 0;");
    CHECK(rows_of(d, "SELECT v.a, v.b FROM ks.t;") == "3, null");

    SECTION("the value is null once every field is") {
        exec(d, "UPDATE ks.t SET v.a = null WHERE k = 0;");
        CHECK(rows_of(d, "SELECT v FROM ks.t;") == "null");
    }

    SECTION("a field of a missing value is written") {
        exec(d, "UPDATE ks.t SET v.b = 'z' WHERE k = 1;");
        CHECK(rows_of(d, "SELECT v.a, v.b FROM ks.t WHERE k = 1;") == "null, z");
    }

    SECTION("a frozen, non-UDT or unknown field target is rejected") {
        CHECK(failure_of(d, "UPDATE ks.t SET f.a = 0 WHERE k = 0;") == String8("Invalid operation (f.a = 0) for frozen UDT column f"));
        CHECK(failure_of(d, "UPDATE ks.t SET i.a = 0 WHERE k = 0;") == String8("Invalid operation (i.a = 0) for non-UDT column i"));
        CHECK(failure_of(d, "UPDATE ks.t SET v.zz = 0 WHERE k = 0;") == String8("UDT column v does not have a field named zz"));
        CHECK(failure_of(d, "DELETE f.a FROM ks.t WHERE k = 0;") == String8("Frozen UDT column f does not support field deletion"));
        CHECK(failure_of(d, "DELETE i.a FROM ks.t WHERE k = 0;") == String8("Invalid field deletion operation for non-UDT column i"));
        CHECK(failure_of(d, "UPDATE ks.t SET v.a = 'x' WHERE k = 0;") == String8("Invalid STRING constant (x) for \"a\" of type int"));
    }
}

TEST_CASE("A field added to a user type in a primary key keeps existing keys equal", "[cql][engine][udt]") {
    Database d;
    create(d);
    exec(d, "CREATE TABLE ks.t (pk int, ck frozen<p>, v int, PRIMARY KEY (pk, ck));");
    exec(d, "INSERT INTO ks.t (pk, ck, v) VALUES (0, {a: 1}, 0);");
    exec(d, "ALTER TYPE ks.p ADD c int;");
    exec(d, "INSERT INTO ks.t (pk, ck, v) VALUES (0, {a: 1, c: null}, 1);");
    CHECK(rows_of(d, "SELECT v FROM ks.t WHERE pk = 0;") == "1");
    CHECK(rows_of(d, "SELECT v FROM ks.t WHERE pk = 0 AND ck = {a: 1};") == "1");
}

TEST_CASE("User type definitions Cassandra rejects", "[cql][engine][udt]") {
    Database d;
    create(d);
    CHECK(failure_of(d, "CREATE TYPE ks.c (n counter);") == String8("A user type cannot contain counters"));
    CHECK(failure_of(d, "ALTER TYPE ks.p ADD n counter;") == String8("A user type cannot contain counters"));
    CHECK(failure_of(d, "CREATE TABLE ks.l (k int PRIMARY KEY, l list<p>);") == String8("Non-frozen UDTs are not allowed inside collections: list<ks.p>"));

    exec(d, "CREATE TYPE ks.s (ids set<int>);");
    CHECK(failure_of(d, "CREATE TABLE ks.u (k int PRIMARY KEY, s s);") == String8("Non-frozen UDTs with nested non-frozen collections are not supported for column s"));
    exec(d, "CREATE TABLE ks.u (k int PRIMARY KEY);");
    CHECK(failure_of(d, "ALTER TABLE ks.u ADD s s;") == String8("Non-frozen UDTs with nested non-frozen collections are not supported for column s"));

    exec(d, "CREATE TABLE ks.v (k int PRIMARY KEY, f frozen<p>);");
    CHECK(failure_of(d, "INSERT INTO ks.v (k, f) VALUES (0, {a: 0, zz: 0});") == String8("Unknown field 'zz' in value of user defined type p"));
}

TEST_CASE("A user type whose fields are all null is null only when it is not frozen", "[cql][engine][udt]") {
    Database d;
    create(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v p, f frozen<p>);");
    exec(d, "INSERT INTO ks.t (k, v, f) VALUES (0, {a: null, b: null}, {a: null, b: null});");
    CHECK(rows_of(d, "SELECT v FROM ks.t;") == "null");
    CHECK(rows_of(d, "SELECT f FROM ks.t;") != "null");
    CHECK(rows_of(d, "SELECT f.a, f.b FROM ks.t;") == "null, null");
    exec(d, "CREATE TABLE ks.keyed (k frozen<p> PRIMARY KEY, v int);");
    exec(d, "INSERT INTO ks.keyed (k, v) VALUES ({a: null, b: null}, 1);");
    exec(d, "INSERT INTO ks.keyed (k, v) VALUES ({a: null}, 2);");
    CHECK(rows_of(d, "SELECT v FROM ks.keyed;") == "2");
}
