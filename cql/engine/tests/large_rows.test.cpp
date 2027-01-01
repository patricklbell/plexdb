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

TEST_CASE("a select reads the columns it uses, wherever it uses them", "[cql.engine][large_rows]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c int, s text STATIC, a int, b text, m map<int, text>, PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c, s, a, b, m) VALUES (1, 1, 's', 10, 'x', {1: 'p'});");
    exec(d, "INSERT INTO ks.t (k, c, a, b, m) VALUES (1, 2, 20, 'y', {2: 'q'});");

    CHECK(select_text(d, "SELECT a FROM ks.t WHERE k = 1 AND c = 2;") == "20");
    CHECK(select_text(d, "SELECT m FROM ks.t WHERE k = 1 AND c = 2;") == "{2: q}");
    CHECK(select_text(d, "SELECT s FROM ks.t WHERE k = 1 AND c = 2;") == "s");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE k = 1 AND c = 2;") == "1");
    CHECK(select_text(d, "SELECT c FROM ks.t WHERE k = 1 AND c = 2;") == "2");
    CHECK(select_text(d, "SELECT a FROM ks.t WHERE b = 'y' ALLOW FILTERING;") == "20");
    CHECK(select_text(d, "SELECT a FROM ks.t WHERE m[2] = 'q' ALLOW FILTERING;") == "20");
    CHECK(select_text(d, "SELECT a FROM ks.t WHERE s = 's' AND c = 2 ALLOW FILTERING;") == "20");
    CHECK(select_text(d, "SELECT a FROM ks.t WHERE c = 2 PER PARTITION LIMIT 1 ALLOW FILTERING;") == "20");
    CHECK(select_text(d, "SELECT sum(a) FROM ks.t GROUP BY k;") == "30");
    CHECK(select_text(d, "SELECT count(s) FROM ks.t;") == "2");
    exec(d, "CREATE INDEX ON ks.t (b);");
    CHECK(select_text(d, "SELECT a FROM ks.t WHERE b = 'y';") == "20");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE b = 'y' AND a = 20 ALLOW FILTERING;") == "1");
}

TEST_CASE("a row found by key and by index stays whole as its size changes", "[cql.engine][large_rows]") {
    Database d;
    create_keyspace(d);
    bool clustered = GENERATE(false, true);
    CAPTURE(clustered);
    exec(d, clustered ? "CREATE TABLE ks.t (k int, c int, s text STATIC, a text, b int, PRIMARY KEY (k, c));" : "CREATE TABLE ks.t (k int PRIMARY KEY, c int, s text, a text, b int);");
    exec(d, "CREATE INDEX ON ks.t (b);");

    auto text = [](U64 size) {
        return AutoString8('x', size);
    };
    auto row = [&](int k) {
        return AutoString8(" WHERE k = ") + plexdb::to_str(S64(k)) + (clustered ? " AND c = 1;" : ";");
    };
    constexpr int ROWS = 20;
    for (int k = 0; k < ROWS; k++) {
        exec(d, AutoString8("INSERT INTO ks.t (k, c, a, b) VALUES (") + plexdb::to_str(S64(k)) + ", 1, 'x', 7);");
    }

    // small, just under and over a quarter page, and over a page, in both directions
    for (U64 size : {10, 1200, 30, 900, 1000, 1100, 5000, 9000, 1, 5000}) {
        CAPTURE(size);
        for (int k = 0; k < ROWS; k += 2) {
            exec(d, AutoString8("UPDATE ks.t SET a = '") + text(size) + "'" + row(k));
        }
        for (int k = 0; k < ROWS; k++) {
            AutoString8 expected = AutoString8("7, ") + text(k % 2 == 0 ? size : 1);
            CHECK(select_text(d, AutoString8("SELECT b, a FROM ks.t") + row(k)) == expected);
        }
        CHECK(select(d, "SELECT a FROM ks.t WHERE b = 7;").rows.length == ROWS);
        CHECK(select(d, AutoString8("SELECT k FROM ks.t WHERE b = 7 AND a = '") + text(size) + "' ALLOW FILTERING;").rows.length == (size == 1 ? ROWS : ROWS / 2));
    }

    exec(d, AutoString8("UPDATE ks.t SET b = 8") + row(0));
    CHECK(select_text(d, "SELECT k, a FROM ks.t WHERE b = 8;") == AutoString8("0, ") + text(5000));
    exec(d, AutoString8("DELETE FROM ks.t") + row(0));
    exec(d, AutoString8("DELETE FROM ks.t") + row(1));
    CHECK(select(d, "SELECT k FROM ks.t WHERE b = 8;").rows.length == 0);
    CHECK(select(d, "SELECT k FROM ks.t WHERE b = 7;").rows.length == ROWS - 2);
    CHECK(select(d, "SELECT k FROM ks.t;").rows.length == ROWS - 2);
}
