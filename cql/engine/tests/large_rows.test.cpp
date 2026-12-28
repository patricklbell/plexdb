#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

TEST_CASE("rows smaller and larger than a page read back whole", "[cql.engine][large_rows]") {
    Database    d;
    U64         size = GENERATE(U64(10), U64(1000), U64(4000), U64(4100), U64(30000));
    AutoString8 text = AutoString8('x', size);
    CAPTURE(size);
    create_keyspace(d);

    SECTION("a table without clustering keys") {
        exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, a text, b int, m map<int, text>);");
        exec(d, AutoString8("INSERT INTO ks.t (k, a, b, m) VALUES (1, '") + text + "', 7, {1: '" + text + "', 2: 'y'});");
        CHECK(select_text(d, "SELECT k, b, a, m[2] FROM ks.t;") == AutoString8("1, 7, ") + text + ", y");
        CHECK(select_text(d, "SELECT COUNT(*) FROM ks.t;") == "1");

        exec(d, "UPDATE ks.t SET a = 's', m = {3: 'z'} WHERE k = 1;");
        CHECK(select_text(d, "SELECT k, b, a, m[3] FROM ks.t;") == "1, 7, s, z");
    }

    SECTION("a clustered table with a static column") {
        exec(d, "CREATE TABLE ks.t (k int, c int, s text STATIC, a text, b int, PRIMARY KEY (k, c));");
        exec(d, AutoString8("INSERT INTO ks.t (k, s) VALUES (1, '") + text + "');");
        CHECK(select_text(d, "SELECT k, c, s, b FROM ks.t;") == AutoString8("1, null, ") + text + ", null");
        exec(d, AutoString8("INSERT INTO ks.t (k, c, a, b) VALUES (1, 2, '") + text + "', 7);");
        CHECK(select_text(d, "SELECT k, c, s, a, b FROM ks.t;") == AutoString8("1, 2, ") + text + ", " + text + ", 7");
        CHECK(select_text(d, "SELECT COUNT(*) FROM ks.t;") == "1");
    }
}

TEST_CASE("a column added after a row was written reads as null", "[cql.engine][large_rows]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, a int);");
    exec(d, "INSERT INTO ks.t (k, a) VALUES (1, 2);");
    exec(d, "ALTER TABLE ks.t ADD b int;");
    CHECK(select_text(d, "SELECT k, a, b FROM ks.t;") == "1, 2, null");
    exec(d, "UPDATE ks.t SET b = 3 WHERE k = 1;");
    CHECK(select_text(d, "SELECT k, a, b FROM ks.t;") == "1, 2, 3");
}
