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

// how a SELECT's first row reached its sink, per column: 'b' for a stored body, 'v' for a value
static AutoString8 first_row_forms(Database& d, String8 cql) {
    AutoString8     forms;
    engine::RowSink sink = discard_rows();
    sink.context         = &forms;
    sink.row             = [](void* context, TArrayView<const engine::ResultValue> values) {
        auto& out = *static_cast<AutoString8*>(context);
        for (U64 i = 0; out.length < values.length && i < values.length; i++) {
            out = out + (values[i].value == nullptr ? "b" : "v");
        }
    };
    CHECK(succeeded(run(d, cql, sink)));
    return forms;
}

TEST_CASE("a column selected by itself is sent as it is stored", "[cql.engine][stored_bodies]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c text, s text STATIC, a int, e int, n int, f frozen<list<int>>, m map<int, int>, PRIMARY KEY (k, c)) WITH CLUSTERING ORDER BY (c DESC);");
    exec(d, "INSERT INTO ks.t (k, c, s, a, e, f, m) VALUES (1, 'x', 's', 5, blobAsInt(0x), [1, 2], {3: 4});");

    String8 every_column = "SELECT k, c, s, a, e, n, f, m FROM ks.t;";
    CHECK(first_row_forms(d, every_column) == "bbbbvvbv");
    CHECK(select_text(d, every_column) == "1, x, s, 5, , null, [1, 2], {3: 4}");

    SECTION("and decoded where something else uses it") {
        String8 both = "SELECT a, a, a + 1 FROM ks.t WHERE a = 5 AND c = 'x' ALLOW FILTERING;";
        CHECK(first_row_forms(d, both) == "bbv");
        CHECK(select_text(d, both) == "5, 5, 6");
        CHECK(select_text(d, "SELECT JSON k, a, c FROM ks.t;") == R"({"k": 1, "a": 5, "c": "x"})");
    }
    SECTION("but not when rows are held back") {
        exec(d, "INSERT INTO ks.t (k, c, a) VALUES (2, 'y', 6);");
        CHECK(select_text(d, "SELECT a, c FROM ks.t WHERE k IN (1, 2) ORDER BY c DESC;") == "6, y | 5, x");
        CHECK(select_text(d, "SELECT a, max(c) FROM ks.t GROUP BY k;") == "5, x | 6, y");
    }
}
