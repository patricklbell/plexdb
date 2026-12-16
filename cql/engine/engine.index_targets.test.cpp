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

    bool run_failed(Database& d, String8 cql) {
        return type_matches_tag<engine::Failure>(run(d, cql, discard_rows()));
    }

    void create(Database& d) {
        exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
    }
}

TEST_CASE("Indexes on whole values answer equality lookups", "[cql][engine][index]") {
    Database d;
    create(d);

    SECTION("full() of a frozen collection clustering column") {
        exec(d, "CREATE TABLE ks.t (pk int, ck frozen<list<int>>, v int, PRIMARY KEY (pk, ck)) WITH CLUSTERING ORDER BY (ck DESC);");
        exec(d, "CREATE INDEX ON ks.t (full(ck));");
        exec(d, "INSERT INTO ks.t (pk, ck, v) VALUES (1, [1, 2, 3], 4);");
        exec(d, "INSERT INTO ks.t (pk, ck, v) VALUES (2, [1, 2], 5);");
        CHECK(rows_of(d, "SELECT pk, v FROM ks.t WHERE ck = [1, 2, 3];") == "1, 4");
        CHECK(rows_of(d, "SELECT pk FROM ks.t WHERE ck = [9];") == "");
    }

    SECTION("a frozen user type") {
        exec(d, "CREATE TYPE ks.p (x int, y int);");
        exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v frozen<p>);");
        exec(d, "CREATE INDEX ON ks.t (v);");
        exec(d, "INSERT INTO ks.t (k, v) VALUES (0, {x: 1, y: 2});");
        exec(d, "INSERT INTO ks.t (k, v) VALUES (1, {x: 1, y: 2});");
        exec(d, "INSERT INTO ks.t (k, v) VALUES (2, {x: 3, y: 4});");
        CHECK(select(d, "SELECT k FROM ks.t WHERE v = {x: 1, y: 2};").rows.length == 2);
        exec(d, "UPDATE ks.t SET v = {x: 3, y: 4} WHERE k = 0;");
        CHECK(rows_of(d, "SELECT k FROM ks.t WHERE v = {x: 1, y: 2};") == "1");
    }

    SECTION("a clustering column restricted without its preceding columns") {
        exec(d, "CREATE TABLE ks.t (pk int, c1 int, c2 int, v int, PRIMARY KEY (pk, c1, c2));");
        exec(d, "CREATE INDEX ON ks.t (c2);");
        exec(d, "INSERT INTO ks.t (pk, c1, c2, v) VALUES (0, 1, 2, 3);");
        exec(d, "INSERT INTO ks.t (pk, c1, c2, v) VALUES (0, 2, 3, 4);");
        exec(d, "INSERT INTO ks.t (pk, c1, c2, v) VALUES (1, 1, 2, 5);");
        CHECK(select(d, "SELECT v FROM ks.t WHERE c2 = 2;").rows.length == 2);
        CHECK(rows_of(d, "SELECT v FROM ks.t WHERE pk = 0 AND c2 = 3;") == "4");
        CHECK(run_failed(d, "SELECT v FROM ks.t WHERE pk = 0 AND c1 > 0 AND c2 = 3;"));
        CHECK(rows_of(d, "SELECT v FROM ks.t WHERE pk = 0 AND c1 > 1 AND c2 = 3 ALLOW FILTERING;") == "4");
        CHECK(rows_of(d, "SELECT v FROM ks.t WHERE c2 = 2 AND v = 5 ALLOW FILTERING;") == "5");
    }

    SECTION("an element index of a set of frozen user types") {
        exec(d, "CREATE TYPE ks.p (x int);");
        exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, s set<frozen<p>>);");
        exec(d, "CREATE INDEX ON ks.t (values(s));");
        exec(d, "INSERT INTO ks.t (k, s) VALUES (0, {{x: 1}, {x: 2}});");
        exec(d, "INSERT INTO ks.t (k, s) VALUES (1, {{x: 2}});");
        CHECK(select(d, "SELECT k FROM ks.t WHERE s CONTAINS {x: 2};").rows.length == 2);
        CHECK(rows_of(d, "SELECT k FROM ks.t WHERE s CONTAINS {x: 1};") == "0");
    }
}

TEST_CASE("CREATE INDEX follows Cassandra's target rules and names", "[cql][engine][index]") {
    Database d;
    create(d);
    exec(d, "CREATE TYPE ks.p (x int);");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, a int, l list<int>, fl frozen<list<int>>, m map<text, int>, u p, d duration, ld list<duration>);");

    CHECK(failure_of(d, "CREATE INDEX ON ks.t (k);") == String8("Cannot create secondary index on the only partition key column k"));
    CHECK(failure_of(d, "CREATE INDEX ON ks.t (fl);") == String8("Cannot create values() index on frozen column fl. Frozen collections only support full() indexes"));
    CHECK(failure_of(d, "CREATE INDEX ON ks.t (full(l));") == String8("full() indexes can only be created on frozen collections"));
    CHECK(failure_of(d, "CREATE INDEX ON ks.t (keys(l));") == String8("Cannot create index on keys of column l with non-map type"));
    CHECK(failure_of(d, "CREATE INDEX ON ks.t (u);") == String8("Cannot create index on non-frozen UDT column u"));
    CHECK(failure_of(d, "CREATE INDEX ON ks.t (d);") == String8("Secondary indexes are not supported on duration columns"));
    CHECK(failure_of(d, "CREATE INDEX ON ks.t (ld);") == String8("Secondary indexes are not supported on collections containing durations"));
    CHECK(failure_of(d, "CREATE INDEX ON ks.t (keys(a));") == String8("Cannot create keys() index on a. Non-collection columns only support simple indexes"));

    exec(d, "CREATE INDEX ON ks.t (keys(m));");
    exec(d, "CREATE INDEX ON ks.t (m);");
    CHECK(select(d, "SELECT index_name FROM system_schema.indexes WHERE keyspace_name = 'ks' AND table_name = 't';").rows.length == 2);
    CHECK(failure_of(d, "CREATE INDEX other ON ks.t (values(m));") == String8("Index other is a duplicate of existing index t_m_idx_1"));
    exec(d, "CREATE INDEX IF NOT EXISTS other ON ks.t (values(m));");
    CHECK(failure_of(d, "CREATE INDEX t_m_idx ON ks.t (a);") == String8("Index 't_m_idx' already exists"));
    CHECK(failure_of(d, "DROP INDEX ks.nope;") == String8("Index 'nope' could not be found in any of the tables of keyspace 'ks'"));
}

TEST_CASE("WHERE rejects relations Cassandra does not run", "[cql][engine][index]") {
    Database d;
    create(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, a int, m map<text, int>, fm frozen<map<text, int>>);");

    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a IS NOT NULL ALLOW FILTERING;") == String8("a IS NOT NULL is only supported in materialized view creation"));
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a LIKE 'x' ALLOW FILTERING;") == String8("LIKE restriction is only supported on properly indexed columns. a LIKE ? is not valid."));
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a CONTAINS KEY 1 ALLOW FILTERING;") == String8("Cannot use CONTAINS KEY on non-map column a"));
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a CONTAINS 1 ALLOW FILTERING;") == String8("Cannot use CONTAINS on non-collection column a"));
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE fm['a'] = 1 ALLOW FILTERING;") == String8("Map-entry equality predicates on frozen map column fm are not supported"));
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE m[1] = 1 ALLOW FILTERING;") == String8("Invalid INTEGER constant (1) for \"key(m)\" of type text"));
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE m['a'] = 'b' ALLOW FILTERING;") == String8("Invalid STRING constant (b) for \"value(m)\" of type int"));
}

TEST_CASE("ALTER TYPE rejects a field that makes the type contain itself", "[cql][engine][udt]") {
    Database d;
    create(d);
    exec(d, "CREATE TYPE ks.a (foo int);");
    exec(d, "CREATE TYPE ks.b (bar frozen<list<frozen<a>>>);");
    CHECK(failure_of(d, "ALTER TYPE ks.a ADD bad frozen<b>;") == String8("Cannot add new field bad of type frozen<b> to user type ks.a as it would create a circular reference"));
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v frozen<a>);");
    exec(d, "ALTER TYPE ks.a ADD ok int;");
}
