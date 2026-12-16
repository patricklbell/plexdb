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
    AutoString8 failure_of(Database& d, String8 cql) {
        engine::ExecutionResult result = run(d, cql, discard_rows());
        REQUIRE(type_matches_tag<engine::Failure>(result));
        return AutoString8(get<engine::Failure>(result).message);
    }

    bool starts_with(const AutoString8& text, String8 prefix) {
        return text.length >= prefix.length && String8(text.c_str, prefix.length) == prefix;
    }

    AutoString8 text_of_length(U64 length, char fill) {
        AutoString8 out{""};
        for (U64 i = 0; i < length; i++) {
            out = out + String8(&fill, 1);
        }
        return out;
    }

    AutoString8 statement(String8 format_before, const AutoString8& a, String8 between, const AutoString8& b, String8 after) {
        return AutoString8(format_before) + a + between + b + after;
    }
}

TEST_CASE("A key longer than the storage holds is rejected instead of stored", "[cql][engine][key_size]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
    exec(d, "CREATE TABLE ks.t (a text, b text, v text, PRIMARY KEY (a, b));");

    AutoString8 small = text_of_length(100, 'x');
    AutoString8 large = text_of_length(5000, 'y');

    SECTION("partition and clustering keys") {
        CHECK(starts_with(failure_of(d, statement("INSERT INTO ks.t (a, b) VALUES ('", large, "', '", small, "');")), "Key length of "));
        CHECK(starts_with(failure_of(d, statement("INSERT INTO ks.t (a, b) VALUES ('", small, "', '", large, "');")), "Key length of "));
        CHECK(starts_with(failure_of(d, statement("UPDATE ks.t SET v = 'v' WHERE a = '", small, "' AND b = '", large, "';")), "Key length of "));
        exec(d, statement("INSERT INTO ks.t (a, b) VALUES ('", small, "', '", small, "');"));
        CHECK(select(d, "SELECT a FROM ks.t;").rows.length == 1);
    }

    SECTION("index entries, written or backfilled") {
        AutoString8 medium = text_of_length(300, 'z');
        exec(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", small, "', '", small, "', 'short');"));
        exec(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", small, "', 'c', '", medium, "');"));
        CHECK(starts_with(failure_of(d, "CREATE INDEX ON ks.t (v);"), "Cannot index value of size"));
        CHECK(select(d, "SELECT a FROM ks.t;").rows.length == 2);

        exec(d, statement("DELETE FROM ks.t WHERE a = '", small, "' AND b = '", AutoString8("c"), "';"));
        exec(d, "CREATE INDEX ON ks.t (v);");
        CHECK(starts_with(failure_of(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", small, "', 'c', '", medium, "');")), "Cannot index value of size"));
        CHECK(select(d, "SELECT a FROM ks.t WHERE v = 'short';").rows.length == 1);
    }
}
