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

    void create(Database& d, String8 table) {
        exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
        exec(d, table);
    }
}

TEST_CASE("Frozen collections key partitions and order clustering rows", "[cql][engine][frozen]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k frozen<set<int>>, c frozen<list<text>>, v int, PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES ({2, 1}, ['b'], 1);");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES ({1, 2}, ['a', 'z'], 2);");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES ({1, 2}, ['a'], 3);");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES ({3}, [], 4);");

    CHECK(rows_of(d, "SELECT c, v FROM ks.t WHERE k = {1, 2};") == "[a], 3 | [a, z], 2 | [b], 1");
    CHECK(rows_of(d, "SELECT v FROM ks.t WHERE k = {1, 2} AND c = ['a', 'z'];") == "2");
    CHECK(rows_of(d, "SELECT v FROM ks.t WHERE k = {1, 2} AND c > ['a', 'z'];") == "1");
    CHECK(rows_of(d, "SELECT v FROM ks.t WHERE k = {3};") == "4");
    exec(d, "DELETE FROM ks.t WHERE k = {1, 2} AND c = ['a'];");
    CHECK(rows_of(d, "SELECT v FROM ks.t WHERE k = {1, 2};") == "2 | 1");
}

TEST_CASE("Tuples and frozen user types are key columns", "[cql][engine][frozen]") {
    Database d;
    create(d, "CREATE TYPE ks.point (x int, y int);");
    exec(d, "CREATE TABLE ks.t (k tuple<int, text>, c frozen<point>, v int, PRIMARY KEY (k, c)) WITH CLUSTERING ORDER BY (c DESC);");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES ((1, 'a'), {x: 1, y: 2}, 1);");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES ((1, 'a'), {x: 2, y: 0}, 2);");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES ((1, 'b'), {x: 0, y: 0}, 3);");

    CHECK(rows_of(d, "SELECT v FROM ks.t WHERE k = (1, 'a');") == "2 | 1");
    CHECK(rows_of(d, "SELECT v FROM ks.t WHERE k = (1, 'a') AND c = {x: 1, y: 2};") == "1");
}

TEST_CASE("Multi-column relations compare collection-valued clustering columns", "[cql][engine][frozen]") {
    Database d;
    create(d, "CREATE TABLE ks.t (a int, b frozen<set<int>>, c frozen<map<int, text>>, v int, PRIMARY KEY (a, b, c));");
    exec(d, "INSERT INTO ks.t (a, b, c, v) VALUES (0, {1}, {1: 'x'}, 1);");
    exec(d, "INSERT INTO ks.t (a, b, c, v) VALUES (0, {2}, {}, 2);");

    CHECK(rows_of(d, "SELECT v FROM ks.t WHERE a = 0 AND (b, c) = ({1}, {1: 'x'});") == "1");
    CHECK(rows_of(d, "SELECT v FROM ks.t WHERE a = 0 AND (b, c) IN (({2}, {}), ({3}, {}));") == "2");
    CHECK(rows_of(d, "SELECT v FROM ks.t WHERE a = 0 AND (b, c) > ({1}, {1: 'x'});") == "2");
}

TEST_CASE("Frozen collections are written whole", "[cql][engine][frozen]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int PRIMARY KEY, l frozen<list<int>>, s set<frozen<map<int, int>>>);");
    exec(d, "INSERT INTO ks.t (k, l, s) VALUES (0, [1], {{1: 1}});");
    CHECK(rows_of(d, "SELECT l, s FROM ks.t WHERE k = 0;") == "[1], {{1: 1}}");
    CHECK(type_matches_tag<engine::Failure>(run(d, "UPDATE ks.t SET l = l + [2] WHERE k = 0;", discard_rows())));
    CHECK(type_matches_tag<engine::Failure>(run(d, "UPDATE ks.t SET l[0] = 2 WHERE k = 0;", discard_rows())));
}
