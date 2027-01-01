#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.test.random;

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
TEST_CASE("any columns of a row of any length read back", "[cql.engine][large_rows]") {
    constexpr U64 PAGE_DATA = 4096 - 2 * sizeof(U64);
    constexpr U64 COLUMNS   = 7;
    const char*   names[COLUMNS]{"k", "c", "s", "t", "a", "m", "z"};

    U64 seed = GENERATE(1_u64, 2_u64, 3_u64, 4_u64, 5_u64, 6_u64);
    CAPTURE(seed);
    SimRng   rng = rng_of(seed);
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k text, c int, s text STATIC, t int STATIC, a text, m map<int, text>, z text, PRIMARY KEY (k, c));");

    auto text_of = [&](U64 length) {
        AutoString8 text('a', length);
        for (U64 i = 0; i < length; i += 1 + below(rng, 50)) {
            text.c_str[i] = char('a' + below(rng, 26));
        }
        return text;
    };
    auto any_length = [&]() {
        U64 around_pages = PAGE_DATA * (1 + below(rng, 3)) + below(rng, 200) - 100;
        return below(rng, 2) == 0 ? 1 + below(rng, 60) : around_pages;
    };
    for (U64 row = 0; row < 12; row++) {
        // a key that ends near the end of the static row's first page, where its cells begin
        U64         key_length = row % 3 == 0 ? PAGE_DATA - sizeof(U32) - row / 3 * below(rng, 15) : any_length();
        AutoString8 key        = text_of(key_length);
        AutoString8 element    = text_of(any_length());
        AutoString8 shown[COLUMNS]{key, to_str(row), text_of(any_length()), "7"_as, text_of(any_length()), "{1: "_as + element + "}", text_of(any_length())};
        exec(d, "INSERT INTO ks.t (k, c, s, t, a, m, z) VALUES ('"_as + key + "', " + shown[1] + ", '" + shown[2] + "', 7, '" + shown[4] + "', {1: '" + element + "'}, '" + shown[6] + "');");
        for (U64 trial = 0; trial < 12; trial++) {
            AutoString8 columns, expected;
            for (U64 i = 0; i < COLUMNS; i++) {
                if (below(rng, 3) == 0 || (i + 1 == COLUMNS && columns.length == 0)) {
                    columns  = columns + (columns.length > 0 ? ", " : "") + names[i];
                    expected = expected + (expected.length > 0 ? ", " : "") + shown[i];
                }
            }
            CAPTURE(row, trial, columns, key_length);
            REQUIRE(select_text(d, "SELECT "_as + columns + " FROM ks.t WHERE k = '" + key + "';") == expected);
        }
    }
}

TEST_CASE("a select loads only the pages of a long row that it uses", "[cql.engine][large_rows]") {
    constexpr U64 VALUE_PAGES = 64;

    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, a int, b text, c int, d text);");
    AutoString8 text('x', VALUE_PAGES * 4096);
    exec(d, "INSERT INTO ks.t (k, a, b, c, d) VALUES (1, 2, '"_as + text + "', 3, '" + text + "');");

    auto pages_loaded = [&](String8 cql, String8 expected) {
        reopen(d);
        U64 before = length(d.pager.versions.pages);
        CHECK(select_text(d, cql) == expected);
        return length(d.pager.versions.pages) - before;
    };
    CHECK(pages_loaded("SELECT a FROM ks.t WHERE k = 1;", "2") < 10);
    CHECK(pages_loaded("SELECT c FROM ks.t WHERE k = 1;", "3") < 10);
    U64 one = pages_loaded("SELECT b FROM ks.t WHERE k = 1;", text);
    CHECK(one >= VALUE_PAGES);
    CHECK(one < VALUE_PAGES + 10);
}
