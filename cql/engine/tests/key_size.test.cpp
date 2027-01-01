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
    AutoString8 statement(String8 format_before, const AutoString8& a, String8 between, const AutoString8& b, String8 after) {
        return AutoString8(format_before) + a + between + b + after;
    }
}

TEST_CASE("keys longer than a page are stored, found and deleted", "[cql.engine][key_size]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (a text, b text, v text, PRIMARY KEY (a, b));");

    AutoString8 small = AutoString8('x', 100);
    for (U64 length : {900, 5000, 65000}) {
        AutoString8 large = AutoString8('y', length);
        exec(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", large, "', '", small, "', 'long partition key');"));
        exec(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", small, "', '", large, "', 'long clustering key');"));
    }
    exec(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", small, "', '", small, "', 'short');"));
    reopen(d);

    AutoString8 large = AutoString8('y', 5000);
    CHECK(select(d, "SELECT a FROM ks.t;").rows.length == 7);
    CHECK(select(d, statement("SELECT v FROM ks.t WHERE a = '", large, "' AND b = '", small, "';")).rows.length == 1);
    CHECK(select(d, statement("SELECT v FROM ks.t WHERE a = '", small, "' AND b = '", large, "';")).rows.length == 1);
    CHECK(select(d, statement("SELECT v FROM ks.t WHERE a = '", small, "' AND b > '", large, "';")).rows.length == 1);
    CHECK(select(d, statement("SELECT v FROM ks.t WHERE a = '", small, "' AND b <= '", large, "';")).rows.length == 3);
    CHECK(select_pages(d, "SELECT a, b FROM ks.t;", 1).rows.length == 7);

    exec(d, statement("DELETE FROM ks.t WHERE a = '", small, "' AND b = '", large, "';"));
    exec(d, AutoString8("DELETE FROM ks.t WHERE a = '") + large + "';");
    CHECK(select(d, "SELECT a FROM ks.t;").rows.length == 5);
}

TEST_CASE("rows behind keys longer than a page are counted", "[cql.engine][key_size]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (a text, b text, v text, PRIMARY KEY ((a, b)));");
    U64 count = 0;
    for (U64 length : {10, 4000, 4050, 4060, 4070, 4076, 4080, 4090, 5000, 30000}) {
        exec(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", AutoString8('y', length), "', '", AutoString8("b"), "', 'v');"));
        count++;
        CAPTURE(length);
        CHECK(select_text(d, "SELECT COUNT(*) FROM ks.t;") == AutoString8(to_str(count)));
    }
}

TEST_CASE("values longer than a page can be indexed", "[cql.engine][key_size]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (a text, b text, v text, PRIMARY KEY (a, b));");
    AutoString8 first  = AutoString8('z', 5000) + "1";
    AutoString8 second = AutoString8('z', 5000) + "2";
    exec(d, AutoString8("INSERT INTO ks.t (a, b, v) VALUES ('a', 'b', '") + first + "');");
    exec(d, "CREATE INDEX ON ks.t (v);");
    exec(d, AutoString8("INSERT INTO ks.t (a, b, v) VALUES ('a', 'c', '") + second + "');");
    CHECK(select(d, AutoString8("SELECT b FROM ks.t WHERE v = '") + first + "';").rows.length == 1);
    CHECK(select(d, AutoString8("SELECT b FROM ks.t WHERE v = '") + second + "';").rows.length == 1);
    exec(d, "UPDATE ks.t SET v = 'short' WHERE a = 'a' AND b = 'b';");
    CHECK(select(d, AutoString8("SELECT b FROM ks.t WHERE v = '") + first + "';").rows.length == 0);
    CHECK(select(d, "SELECT b FROM ks.t WHERE v = 'short';").rows.length == 1);
}

TEST_CASE("a key longer than the storage holds is rejected instead of stored", "[cql.engine][key_size]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (a text, b text, v text, PRIMARY KEY (a, b));");

    AutoString8 small = AutoString8('x', 100);
    AutoString8 large = AutoString8('y', 65530);

    SECTION("partition and clustering keys") {
        CHECK(starts_with(failure_of(d, statement("INSERT INTO ks.t (a, b) VALUES ('", large, "', '", small, "');")).message, "Key length of "));
        CHECK(starts_with(failure_of(d, statement("INSERT INTO ks.t (a, b) VALUES ('", small, "', '", large, "');")).message, "Key length of "));
        CHECK(starts_with(failure_of(d, statement("UPDATE ks.t SET v = 'v' WHERE a = '", small, "' AND b = '", large, "';")).message, "Key length of "));
        exec(d, statement("INSERT INTO ks.t (a, b) VALUES ('", small, "', '", small, "');"));
        CHECK(select(d, "SELECT a FROM ks.t;").rows.length == 1);
    }

    SECTION("index entries, written or backfilled") {
        AutoString8 medium = AutoString8('z', 65500);
        exec(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", small, "', '", small, "', 'short');"));
        exec(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", small, "', 'c', '", medium, "');"));
        CHECK(starts_with(failure_of(d, "CREATE INDEX ON ks.t (v);").message, "Cannot index value of size"));
        CHECK(select(d, "SELECT a FROM ks.t;").rows.length == 2);

        exec(d, statement("DELETE FROM ks.t WHERE a = '", small, "' AND b = '", AutoString8("c"), "';"));
        exec(d, "CREATE INDEX ON ks.t (v);");
        CHECK(starts_with(failure_of(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", small, "', 'c', '", medium, "');")).message, "Cannot index value of size"));
        CHECK(select(d, "SELECT a FROM ks.t WHERE v = 'short';").rows.length == 1);
    }
}
