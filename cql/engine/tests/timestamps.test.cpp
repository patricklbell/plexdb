#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.engine;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

namespace {
    void create(Database& d, String8 table) {
        create_keyspace(d);
        exec(d, table);
    }
}

TEST_CASE("writes reconcile by timestamp, not arrival order", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v text);");

    SECTION("an older write loses to a newer one that arrived first") {
        exec(d, "INSERT INTO ks.t (k, v) VALUES (1, 'new') USING TIMESTAMP 20;");
        exec(d, "INSERT INTO ks.t (k, v) VALUES (1, 'old') USING TIMESTAMP 10;");
        CHECK(select_text(d, "SELECT v, writetime(v) FROM ks.t WHERE k = 1;") == "new, 20");
    }

    SECTION("at equal timestamps the greater value wins, in either order") {
        exec(d, "UPDATE ks.t USING TIMESTAMP 10 SET v = 'b' WHERE k = 1;");
        exec(d, "UPDATE ks.t USING TIMESTAMP 10 SET v = 'a' WHERE k = 1;");
        exec(d, "UPDATE ks.t USING TIMESTAMP 10 SET v = 'c' WHERE k = 2;");
        exec(d, "UPDATE ks.t USING TIMESTAMP 10 SET v = 'd' WHERE k = 2;");
        CHECK(select_text(d, "SELECT v FROM ks.t WHERE k = 1;") == "b");
        CHECK(select_text(d, "SELECT v FROM ks.t WHERE k = 2;") == "d");
    }

    SECTION("server timestamps follow commit order") {
        exec(d, "INSERT INTO ks.t (k, v) VALUES (1, 'z');");
        exec(d, "INSERT INTO ks.t (k, v) VALUES (1, 'a');");
        CHECK(select_text(d, "SELECT v FROM ks.t WHERE k = 1;") == "a");
    }
}

TEST_CASE("a deletion shadows older writes, including later arrivals", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int, c int, v int, s int static, PRIMARY KEY (k, c));");

    SECTION("row deletion") {
        exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 1, 1) USING TIMESTAMP 30;");
        exec(d, "DELETE FROM ks.t USING TIMESTAMP 20 WHERE k = 1 AND c = 1;");
        CHECK(select_text(d, "SELECT c, v FROM ks.t WHERE k = 1;") == "1, 1");

        exec(d, "DELETE FROM ks.t USING TIMESTAMP 40 WHERE k = 1 AND c = 1;");
        exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 1, 2) USING TIMESTAMP 35;");
        CHECK(select_text(d, "SELECT c, v FROM ks.t WHERE k = 1;") == "");
        exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 1, 3) USING TIMESTAMP 45;");
        CHECK(select_text(d, "SELECT c, v FROM ks.t WHERE k = 1;") == "1, 3");
    }

    SECTION("cell deletion") {
        exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 1, 1) USING TIMESTAMP 10;");
        exec(d, "DELETE v FROM ks.t USING TIMESTAMP 20 WHERE k = 1 AND c = 1;");
        exec(d, "UPDATE ks.t USING TIMESTAMP 15 SET v = 2 WHERE k = 1 AND c = 1;");
        CHECK(select_text(d, "SELECT c, v FROM ks.t WHERE k = 1;") == "1, null");
    }

    SECTION("range deletion, reading forwards and backwards") {
        for (int c = 1; c <= 5; c++) {
            exec(d, AutoString8("INSERT INTO ks.t (k, c, v) VALUES (1, ") + plexdb::to_str(S64(c)) + ", 0) USING TIMESTAMP 10;");
        }
        exec(d, "DELETE FROM ks.t USING TIMESTAMP 20 WHERE k = 1 AND c >= 2 AND c <= 4;");
        CHECK(select_text(d, "SELECT c FROM ks.t WHERE k = 1;") == "1 | 5");
        exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 3, 1) USING TIMESTAMP 15;");
        CHECK(select_text(d, "SELECT c FROM ks.t WHERE k = 1 ORDER BY c DESC;") == "5 | 1");
        exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 3, 2) USING TIMESTAMP 25;");
        CHECK(select_text(d, "SELECT c, v FROM ks.t WHERE k = 1 ORDER BY c DESC;") == "5, 0 | 3, 2 | 1, 0");
    }

    SECTION("partition deletion, static cells included") {
        exec(d, "INSERT INTO ks.t (k, c, v, s) VALUES (1, 1, 1, 1) USING TIMESTAMP 10;");
        exec(d, "DELETE FROM ks.t USING TIMESTAMP 20 WHERE k = 1;");
        exec(d, "INSERT INTO ks.t (k, c, v, s) VALUES (1, 2, 2, 2) USING TIMESTAMP 15;");
        CHECK(select_text(d, "SELECT * FROM ks.t WHERE k = 1;") == "");
        exec(d, "UPDATE ks.t USING TIMESTAMP 25 SET s = 3 WHERE k = 1;");
        CHECK(select_text(d, "SELECT k, c, s, v FROM ks.t WHERE k = 1;") == "1, null, 3, null");
    }

    SECTION("deleting a partition's last row keeps its static row") {
        exec(d, "INSERT INTO ks.t (k, c, v, s) VALUES (1, 1, 1, 7);");
        exec(d, "DELETE FROM ks.t WHERE k = 1 AND c = 1;");
        CHECK(select_text(d, "SELECT k, c, s, v FROM ks.t WHERE k = 1;") == "1, null, 7, null");
    }

    SECTION("deletions survive a restart") {
        exec(d, "DELETE FROM ks.t USING TIMESTAMP 20 WHERE k = 1 AND c > 0;");
        reopen(d);
        exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 1, 1) USING TIMESTAMP 10;");
        CHECK(select_text(d, "SELECT c FROM ks.t WHERE k = 1;") == "");
    }
}

TEST_CASE("a row lives through its marker or a live cell", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int, c int, v int, PRIMARY KEY (k, c));");

    exec(d, "INSERT INTO ks.t (k, c) VALUES (1, 1);");
    exec(d, "UPDATE ks.t SET v = 1 WHERE k = 1 AND c = 2;");
    exec(d, "DELETE v FROM ks.t WHERE k = 1 AND c = 1;");
    exec(d, "DELETE v FROM ks.t WHERE k = 1 AND c = 2;");
    CHECK(select_text(d, "SELECT c, v FROM ks.t WHERE k = 1;") == "1, null");
}

TEST_CASE("a batch writes at one timestamp", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");

    exec(d, "BEGIN BATCH INSERT INTO ks.t (k, v) VALUES (1, 1); DELETE FROM ks.t WHERE k = 1; APPLY BATCH;");
    CHECK(select_text(d, "SELECT * FROM ks.t;") == "");

    exec(d, "BEGIN BATCH USING TIMESTAMP 50 INSERT INTO ks.t (k, v) VALUES (2, 1); APPLY BATCH;");
    CHECK(select_text(d, "SELECT writetime(v) FROM ks.t WHERE k = 2;") == "50");
    CHECK(contains(failure_of(d, "BEGIN BATCH USING TIMESTAMP 50 INSERT INTO ks.t (k, v) VALUES (3, 1) USING TIMESTAMP 60; APPLY BATCH;").message, "Timestamp must be set either on BATCH or individual statements"));
}

TEST_CASE("custom timestamps are validated", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.c (k int PRIMARY KEY, n counter);");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    CHECK(contains(failure_of(d, "UPDATE ks.c USING TIMESTAMP 10 SET n = n + 1 WHERE k = 1;").message, "Cannot provide custom timestamp for counter updates"));

    exec(d, "INSERT INTO ks.t (k, v) VALUES (1, 1) USING TIMESTAMP -42;");
    CHECK(select_text(d, "SELECT writetime(v) FROM ks.t WHERE k = 1;") == "-42");
    CHECK(contains(failure_of(d, "INSERT INTO ks.t (k, v) VALUES (2, 2) USING TIMESTAMP -9223372036854775808;").message, "Out of bound timestamp"));
}

TEST_CASE("secondary indexes follow reconciled values", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    exec(d, "CREATE INDEX ON ks.t (v);");

    exec(d, "INSERT INTO ks.t (k, v) VALUES (1, 5) USING TIMESTAMP 20;");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (1, 6) USING TIMESTAMP 10;");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE v = 5;") == "1");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE v = 6;") == "");

    exec(d, "DELETE FROM ks.t USING TIMESTAMP 30 WHERE k = 1;");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE v = 5;") == "");
}

TEST_CASE("a dropped column hides the cells written before the drop", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int, c int, v int, todrop int, PRIMARY KEY (k, c));");
    for (int i = 0; i < 5; i++) {
        AutoString8 n = plexdb::to_str(S64(i));
        exec(d, AutoString8("INSERT INTO ks.t (k, c, v, todrop) VALUES (1, ") + n + ", " + n + ", " + n + ") USING TIMESTAMP " + plexdb::to_str(S64(i * 10000)) + ";");
    }
    exec(d, "ALTER TABLE ks.t DROP todrop USING TIMESTAMP 20000;");
    exec(d, "ALTER TABLE ks.t ADD todrop int;");
    exec(d, "INSERT INTO ks.t (k, c, v, todrop) VALUES (1, 100, 100, 100) USING TIMESTAMP 30000;");
    CHECK(select_text(d, "SELECT c, v, todrop FROM ks.t WHERE k = 1;") == "0, 0, null | 1, 1, null | 2, 2, null | 3, 3, 3 | 4, 4, 4 | 100, 100, 100");

    SECTION("and keeps hiding older writes that arrive after it") {
        exec(d, "UPDATE ks.t USING TIMESTAMP 15000 SET todrop = 9 WHERE k = 1 AND c = 0;");
        CHECK(select_text(d, "SELECT todrop FROM ks.t WHERE k = 1 AND c = 0;") == "null");
        reopen(d);
        CHECK(select_text(d, "SELECT todrop FROM ks.t WHERE k = 1 AND c = 3;") == "3");
    }
}

TEST_CASE("range deletions over a large partition keep the rows they do not cover", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int, t int, v1 text, v2 text, v3 text, PRIMARY KEY (k, t));");
    AutoString8 text{""};
    for (int i = 0; i < 100; i++) {
        text = text + "x";
    }
    constexpr int ROWS   = 1000;
    auto          insert = [&](String8 column, String8 ts) {
        for (int i = 0; i < ROWS; i++) {
            exec(d, AutoString8("INSERT INTO ks.t (k, t, ") + column + ") VALUES (0, " + plexdb::to_str(S64(i)) + ", '" + text + "') USING TIMESTAMP " + ts + ";");
        }
    };
    insert("v1", "1");
    insert("v2", "3");
    exec(d, "DELETE FROM ks.t USING TIMESTAMP 2 WHERE k = 0 AND t >= 100 AND t < 500;");
    exec(d, "DELETE FROM ks.t USING TIMESTAMP 4 WHERE k = 0 AND t >= 400 AND t < 900;");
    insert("v3", "5");

    CHECK(select(d, AutoString8("SELECT t FROM ks.t WHERE k = 0 AND v1 = '") + text + "' ALLOW FILTERING;").rows.length == ROWS - 800);
    CHECK(select(d, AutoString8("SELECT t FROM ks.t WHERE k = 0 AND v2 = '") + text + "' ORDER BY t DESC ALLOW FILTERING;").rows.length == ROWS - 500);
    CHECK(select(d, AutoString8("SELECT t FROM ks.t WHERE k = 0 AND v3 = '") + text + "' ALLOW FILTERING;").rows.length == ROWS);
}

TEST_CASE("a dropped static column keeps its cells written after the drop", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int, c int, v int, todrop int static, PRIMARY KEY (k, c));");
    for (int i = 0; i < 5; i++) {
        AutoString8 n = plexdb::to_str(S64(i));
        exec(d, AutoString8("INSERT INTO ks.t (k, c, v, todrop) VALUES (1, ") + n + ", " + n + ", " + n + ") USING TIMESTAMP " + plexdb::to_str(S64(i * 10000)) + ";");
    }
    exec(d, "ALTER TABLE ks.t DROP todrop USING TIMESTAMP 20000;");
    exec(d, "ALTER TABLE ks.t ADD todrop int static;");
    exec(d, "INSERT INTO ks.t (k, c, v, todrop) VALUES (1, 100, 100, 100) USING TIMESTAMP 30000;");
    CHECK(select_text(d, "SELECT c, v, todrop FROM ks.t WHERE k = 1;") == "0, 0, 4 | 1, 1, 4 | 2, 2, 4 | 3, 3, 4 | 4, 4, 4 | 100, 100, 4");
}

TEST_CASE("an index on a static column finds every row of the partition", "[cql.engine][indexes]") {
    Database d;
    create(d, "CREATE TABLE ks.t (pk int, c int, s int static, v int, PRIMARY KEY (pk, c));");
    exec(d, "CREATE INDEX ON ks.t (s);");
    exec(d, "INSERT INTO ks.t (pk, c, s, v) VALUES (1, 1, 9, 1);");
    exec(d, "INSERT INTO ks.t (pk, c, s, v) VALUES (1, 2, 9, 2);");
    exec(d, "INSERT INTO ks.t (pk, s) VALUES (2, 9);");
    exec(d, "INSERT INTO ks.t (pk, c, s, v) VALUES (3, 1, 9, 1);");
    CHECK(select_text(d, "SELECT * FROM ks.t WHERE s = 9;") == "1, 1, 9, 1 | 1, 2, 9, 2 | 2, null, 9, null | 3, 1, 9, 1");

    exec(d, "UPDATE ks.t SET s = 8 WHERE pk = 1;");
    exec(d, "DELETE s FROM ks.t WHERE pk = 3;");
    CHECK(select_text(d, "SELECT pk, c FROM ks.t WHERE s = 9;") == "2, null");
    CHECK(select_text(d, "SELECT pk, c FROM ks.t WHERE s = 8;") == "1, 1 | 1, 2");

    exec(d, "CREATE INDEX ON ks.t (v);");
    exec(d, "CREATE TABLE ks.u (pk int, c int, s int static, PRIMARY KEY (pk, c));");
    exec(d, "INSERT INTO ks.u (pk, c, s) VALUES (1, 1, 5);");
    exec(d, "INSERT INTO ks.u (pk, c) VALUES (1, 2);");
    exec(d, "CREATE INDEX ON ks.u (s);");
    CHECK(select_text(d, "SELECT pk, c FROM ks.u WHERE s = 5;") == "1, 1 | 1, 2");
}

TEST_CASE("elements of one collection keep their own timestamps", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int PRIMARY KEY, m map<text, int>, s set<int>, l list<int>);");
    exec(d, "UPDATE ks.t USING TIMESTAMP 20 SET m['a'] = 1, s = s + {1}, l = l + [1] WHERE k = 0;");

    SECTION("an older write to another element is kept") {
        exec(d, "UPDATE ks.t USING TIMESTAMP 10 SET m['b'] = 2, s = s + {2}, l = l + [2] WHERE k = 0;");
        CHECK(select_text(d, "SELECT m, s, l FROM ks.t;") == "{a: 1, b: 2}, {1, 2}, [1, 2]");
    }

    SECTION("an older write to the same element is not") {
        exec(d, "UPDATE ks.t USING TIMESTAMP 10 SET m['a'] = 9, s = s - {1} WHERE k = 0;");
        exec(d, "DELETE m['a'] FROM ks.t USING TIMESTAMP 19 WHERE k = 0;");
        CHECK(select_text(d, "SELECT m, s FROM ks.t;") == "{a: 1}, {1}");
    }

    SECTION("a removed element hides older writes that arrive later") {
        exec(d, "UPDATE ks.t USING TIMESTAMP 30 SET m = m - {'a'}, s = s - {1} WHERE k = 0;");
        exec(d, "UPDATE ks.t USING TIMESTAMP 25 SET m['a'] = 5, m['b'] = 2, s = s + {1, 2} WHERE k = 0;");
        CHECK(select_text(d, "SELECT m, s FROM ks.t;") == "{b: 2}, {2}");
    }

    SECTION("assigning the collection hides only older elements") {
        exec(d, "UPDATE ks.t USING TIMESTAMP 15 SET m = {'b': 2} WHERE k = 0;");
        exec(d, "UPDATE ks.t USING TIMESTAMP 14 SET m['c'] = 3 WHERE k = 0;");
        CHECK(select_text(d, "SELECT m FROM ks.t;") == "{a: 1, b: 2}");
        exec(d, "UPDATE ks.t USING TIMESTAMP 21 SET m = {'d': 4} WHERE k = 0;");
        CHECK(select_text(d, "SELECT m FROM ks.t;") == "{d: 4}");
    }

    SECTION("at the elements' timestamp, an assignment merges and a deletion removes") {
        exec(d, "UPDATE ks.t USING TIMESTAMP 20 SET m = {'b': 2} WHERE k = 0;");
        CHECK(select_text(d, "SELECT m FROM ks.t;") == "{a: 1, b: 2}");
        exec(d, "DELETE m FROM ks.t USING TIMESTAMP 20 WHERE k = 0;");
        CHECK(select_text(d, "SELECT m FROM ks.t;") == "null");
    }
}

TEST_CASE("fields of one user type keep their own timestamps", "[cql.engine][timestamps]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TYPE ks.p (a int, b text);");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, u p);");
    exec(d, "UPDATE ks.t USING TIMESTAMP 20 SET u.a = 1 WHERE k = 0;");
    exec(d, "UPDATE ks.t USING TIMESTAMP 10 SET u.b = 'x' WHERE k = 0;");
    CHECK(select_text(d, "SELECT u.a, u.b FROM ks.t;") == "1, x");
    exec(d, "UPDATE ks.t USING TIMESTAMP 15 SET u = {b: 'y'} WHERE k = 0;");
    CHECK(select_text(d, "SELECT u.a, u.b FROM ks.t;") == "1, y");
}

TEST_CASE("an index on a collection finds the elements that older writes added", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int PRIMARY KEY, s set<int>);");
    exec(d, "CREATE INDEX ON ks.t (s);");
    exec(d, "UPDATE ks.t USING TIMESTAMP 20 SET s = s + {1} WHERE k = 0;");
    exec(d, "UPDATE ks.t USING TIMESTAMP 10 SET s = s + {2} WHERE k = 0;");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE s CONTAINS 1;") == "0");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE s CONTAINS 2;") == "0");
    exec(d, "UPDATE ks.t USING TIMESTAMP 21 SET s = {} WHERE k = 0;");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE s CONTAINS 1;") == "");
}

TEST_CASE("a deleted counter does not come back", "[cql.engine][timestamps]") {
    Database d;
    create(d, "CREATE TABLE ks.c (k int, c int, n counter, PRIMARY KEY (k, c));");
    exec(d, "UPDATE ks.c SET n = n + 5 WHERE k = 0 AND c = 0;");
    String8 deletion = GENERATE(as<String8>{}, "DELETE n FROM ks.c WHERE k = 0 AND c = 0;", "DELETE FROM ks.c WHERE k = 0 AND c = 0;", "DELETE FROM ks.c WHERE k = 0 AND c >= 0;", "DELETE FROM ks.c WHERE k = 0;");
    exec(d, deletion);
    exec(d, "UPDATE ks.c SET n = n + 1 WHERE k = 0 AND c = 0;");
    CHECK(select_text(d, "SELECT n FROM ks.c;") == "");
    exec(d, "UPDATE ks.c SET n = n + 1 WHERE k = 1 AND c = 0;");
    CHECK(select_text(d, "SELECT n FROM ks.c;") == "1");
}

TEST_CASE("server timestamps grow across a restart, even with the clock set back", "[cql.engine][timestamps]") {
    constexpr S64 HOUR_US = 3'600'000'000;
    Database      d;
    create(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    d.storage.io.now_us += HOUR_US;

    SECTION("after a write") {
    }
    SECTION("after the write that first needed a new limit failed") {
        failure_of(d, "INSERT INTO ks.missing (k) VALUES (1);");
        failure_of(d, "BEGIN BATCH INSERT INTO ks.t (k, v) VALUES (1, 1); INSERT INTO ks.missing (k) VALUES (2); APPLY BATCH;");
    }
    SECTION("after a write with a client's timestamp") {
        exec(d, "INSERT INTO ks.t (k, v) VALUES (2, 2) USING TIMESTAMP 5;");
    }

    for (S64 v = 1; v <= 3; v++) {
        exec(d, AutoString8("INSERT INTO ks.t (k, v) VALUES (1, ") + plexdb::to_str(v) + ");");
        CHECK(select_text(d, "SELECT v FROM ks.t WHERE k = 1;") == plexdb::to_str(v));
        d.storage.io.now_us -= HOUR_US / 4;
        reopen(d);
    }
    exec(d, "DELETE FROM ks.t WHERE k = 1;");
    CHECK(select_text(d, "SELECT v FROM ks.t WHERE k = 1;") == "");
}
