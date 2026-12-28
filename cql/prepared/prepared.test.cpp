#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine;
import cql.language.statements;
import cql.prepared;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;
using namespace cql::test;

namespace {
    Term int_term(S64 value) {
        return Term{.value = Literal{value}};
    }

    DynamicArray<Term> terms(auto... values) {
        DynamicArray<Term> out;
        (push_back(out, Term(values)), ...);
        return out;
    }

    const Term UNSET{.value = Literal{Unset{}}};
    const Term NULL_TERM{.value = Literal{Null{}}};

    prepared::PreparedHandle prepare(Database& d, prepared::PreparedCache& cache, String8 cql) {
        INFO(cql);
        prepared::PrepareResult result = prepared::prepare(cache, d.database, cql, "");
        REQUIRE(type_matches_tag<prepared::PreparedHandle>(result));
        return get<prepared::PreparedHandle>(result);
    }

    AutoString8 prepare_error(Database& d, prepared::PreparedCache& cache, String8 cql) {
        INFO(cql);
        prepared::PrepareResult result = prepared::prepare(cache, d.database, cql, "");
        REQUIRE(type_matches_tag<engine::Failure>(result));
        return get<engine::Failure>(result).message;
    }

    void exec_prepared(Database& d, const prepared::PreparedStatement& prepared, const DynamicArray<Term>& values) {
        engine::ExecutionResult result = run_prepared(d, prepared, values, discard_rows());
        INFO(prepared.query);
        if (type_matches_tag<engine::Failure>(result)) {
            FAIL(get<engine::Failure>(result).message);
        }
    }

    AutoString8 select_prepared(Database& d, const prepared::PreparedStatement& prepared, const DynamicArray<Term>& values) {
        CollectedRows           rows;
        engine::ExecutionResult result = run_prepared(d, prepared, values, collect_rows(rows));
        INFO(prepared.query);
        if (type_matches_tag<engine::Failure>(result)) {
            FAIL(get<engine::Failure>(result).message);
        }
        return join(rows.rows, " | ");
    }

    AutoString8 error_of(Database& d, const prepared::PreparedStatement& prepared, const DynamicArray<Term>& values) {
        engine::ExecutionResult result = run_prepared(d, prepared, values, discard_rows());
        INFO(prepared.query);
        REQUIRE(type_matches_tag<engine::Failure>(result));
        return get<engine::Failure>(result).message;
    }

    void create_table(Database& d) {
        create_keyspace(d);
        exec(d, "CREATE TABLE ks.t (k int, c int, v int, m map<text, int>, l list<int>, PRIMARY KEY (k, c));");
    }
}

TEST_CASE("one plan runs with the values of each request", "[cql.prepared]") {
    Database                d;
    prepared::PreparedCache cache;
    create_table(d);

    auto insert = prepare(d, cache, "INSERT INTO ks.t (k, c, v, l) VALUES (?, ?, 7, [?, 9]);");
    for (S64 c = 0; c < 4; c++) {
        exec_prepared(d, *insert, terms(int_term(1), int_term(c), int_term(c * 10)));
    }
    auto read = prepare(d, cache, "SELECT c, l FROM ks.t WHERE k = ? AND c >= ? LIMIT ?;");
    CHECK(select_prepared(d, *read, terms(int_term(1), int_term(2), int_term(5))) == "2, [20, 9] | 3, [30, 9]");
    CHECK(select_prepared(d, *read, terms(int_term(1), int_term(0), int_term(1))) == "0, [0, 9]");
    CHECK(select_prepared(d, *read, terms(int_term(1), int_term(0), UNSET)) == "0, [0, 9] | 1, [10, 9] | 2, [20, 9] | 3, [30, 9]");
    CHECK(select_prepared(d, *read, terms(int_term(2), int_term(0), int_term(5))) == "");

    // a selection with a marker has its columns only once it is bound
    auto shifted = prepare(d, cache, "SELECT c + (int)? FROM ks.t WHERE k = 1 AND c = 1;");
    CHECK(!shifted->result);
    CHECK(select_prepared(d, *shifted, terms(int_term(5))) == "6");
    CHECK(select_prepared(d, *shifted, terms(int_term(6))) == "7");

    auto update = prepare(d, cache, "UPDATE ks.t SET m[?] = ?, v = ? WHERE k = 1 AND c = 1 IF v = ?;");
    Term key    = Term{.value = Literal{AutoString8("a")}};
    exec_prepared(d, *update, terms(key, int_term(1), int_term(2), int_term(8)));
    CHECK(select_text(d, "SELECT m, v FROM ks.t WHERE k = 1 AND c = 1;") == "null, 7");
    exec_prepared(d, *update, terms(key, int_term(1), int_term(2), int_term(7)));
    CHECK(select_text(d, "SELECT v FROM ks.t WHERE k = 1 AND c = 1;") == "2");
}

TEST_CASE("PREPARE reports what fails whatever the values", "[cql.prepared][validation]") {
    Database                d;
    prepared::PreparedCache cache;
    create_table(d);
    CHECK(contains(prepare_error(d, cache, "SELECT * FROM ks.t WHERE v = ?;"), "ALLOW FILTERING"));
    CHECK(contains(prepare_error(d, cache, "SELECT * FROM ks.t WHERE k = 'x' AND c = ?;"), "STRING constant (x)"));
    CHECK(contains(prepare_error(d, cache, "UPDATE ks.t SET v = ? WHERE k = ?;"), "Some clustering keys are missing: c"));
    CHECK(contains(prepare_error(d, cache, "UPDATE ks.t SET v = 'x' WHERE k = ? AND c = ?;"), "STRING constant (x)"));
    CHECK(contains(prepare_error(d, cache, "INSERT INTO ks.t (k, v) VALUES (?, ?);"), "Missing mandatory PRIMARY KEY part c"));
    CHECK(contains(prepare_error(d, cache, "BEGIN BATCH UPDATE ks.t SET v = ? WHERE k = ?; APPLY BATCH;"), "Some clustering keys are missing: c"));
    CHECK(contains(prepare_error(d, cache, "SELECT * FROM ks.missing;"), "missing"));
    CHECK(cache.entries.length == 0);
}

TEST_CASE("null and unset values", "[cql.prepared]") {
    Database                d;
    prepared::PreparedCache cache;
    create_table(d);
    exec(d, "INSERT INTO ks.t (k, c, v, l) VALUES (1, 1, 5, [1, 2]);");

    SECTION("an unset value leaves the column, a null clears it") {
        auto update = prepare(d, cache, "UPDATE ks.t SET v = ?, l = l + ? WHERE k = 1 AND c = 1;");
        exec_prepared(d, *update, terms(UNSET, UNSET));
        CHECK(select_text(d, "SELECT v, l FROM ks.t;") == "5, [1, 2]");
        exec_prepared(d, *update, terms(NULL_TERM, NULL_TERM));
        CHECK(select_text(d, "SELECT v, l FROM ks.t;") == "null, [1, 2]");
    }
    SECTION("an unset timestamp is the server's") {
        auto update = prepare(d, cache, "UPDATE ks.t USING TIMESTAMP ? SET v = 6 WHERE k = 1 AND c = 1;");
        exec_prepared(d, *update, terms(UNSET));
        CHECK(select_text(d, "SELECT v FROM ks.t;") == "6");
        CHECK(contains(error_of(d, *update, terms(NULL_TERM)), "[timestamp]"));
    }
    SECTION("neither names a row") {
        auto by_key = prepare(d, cache, "SELECT v FROM ks.t WHERE k = ? AND c = 1;");
        CHECK(contains(error_of(d, *by_key, terms(UNSET)), "unset value"));
        CHECK(contains(error_of(d, *by_key, terms(NULL_TERM)), "null value"));
        auto in_list = prepare(d, cache, "SELECT v FROM ks.t WHERE k = 1 AND c IN ?;");
        CHECK(contains(error_of(d, *in_list, terms(UNSET)), "unset value"));
        CHECK(select_prepared(d, *in_list, terms(NULL_TERM)) == "");
        ListOrVectorLiteral list;
        push_back(list.elements, NULL_TERM);
        push_back(list.elements, int_term(1));
        CHECK(select_prepared(d, *in_list, terms(Term{.value = list})) == "5");
    }
    SECTION("an indexed column holds no null to look up") {
        exec(d, "CREATE INDEX ON ks.t (v);");
        CHECK(contains(error_of(d, *prepare(d, cache, "SELECT k FROM ks.t WHERE v = ?;"), terms(NULL_TERM)), "ALLOW FILTERING"));
        CHECK(select_prepared(d, *prepare(d, cache, "SELECT k FROM ks.t WHERE v = ? ALLOW FILTERING;"), terms(NULL_TERM)) == "");
        CHECK(select_prepared(d, *prepare(d, cache, "SELECT k FROM ks.t WHERE v = ?;"), terms(int_term(5))) == "1");
    }
}

TEST_CASE("a prepared statement outlives a schema change", "[cql.prepared][schema]") {
    Database                d;
    prepared::PreparedCache cache;
    create_table(d);
    exec(d, "CREATE INDEX by_v ON ks.t (v);");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 2, 3);");

    auto by_index = prepare(d, cache, "SELECT c FROM ks.t WHERE v = ?;");
    auto by_key   = prepare(d, cache, "SELECT v FROM ks.t WHERE k = ?;");
    auto all      = prepare(d, cache, "SELECT * FROM ks.t WHERE k = ?;");
    auto update   = prepare(d, cache, "UPDATE ks.t SET v = ? WHERE k = 1 AND c = 2;");

    // the handles hold plans for the schema before these changes, as requests in progress do
    exec(d, "ALTER TABLE ks.t ADD a int;");
    CHECK(select_prepared(d, *by_index, terms(int_term(3))) == "2");
    CHECK(select_prepared(d, *by_key, terms(int_term(1))) == "3");
    exec_prepared(d, *update, terms(int_term(4)));
    CHECK(select_prepared(d, *by_index, terms(int_term(4))) == "2");

    // the cache plans again, unless the client must learn new metadata
    auto refreshed = prepared::find(cache, d.database, by_key->id);
    REQUIRE(refreshed);
    CHECK(refreshed->plan.schema_version > by_key->plan.schema_version);
    CHECK(&*prepared::find(cache, d.database, by_key->id) == &*refreshed);
    CHECK(!prepared::find(cache, d.database, all->id));
    CHECK(prepare(d, cache, "SELECT * FROM ks.t WHERE k = ?;")->id == all->id);

    exec(d, "DROP INDEX ks.by_v;");
    CHECK(contains(error_of(d, *by_index, terms(int_term(4))), "ALLOW FILTERING"));
    CHECK(!prepared::find(cache, d.database, by_index->id));

    exec(d, "DROP TABLE ks.t;");
    CHECK(contains(error_of(d, *update, terms(int_term(4))), "t"));
    CHECK(!prepared::find(cache, d.database, by_key->id));
}

TEST_CASE("the cache evicts the least recently used statement", "[cql.prepared]") {
    Database                d;
    prepared::PreparedCache cache;
    create_table(d);
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 2, 3);");

    auto statement = [&](U64 i) {
        return prepare(d, cache, "SELECT v FROM ks.t WHERE k = ? LIMIT "_as + to_str(i + 1) + ";");
    };
    auto oldest = statement(0);
    auto kept   = statement(1);
    for (U64 i = 2; i < prepared::MAX_LIVE_PREPARED_STATEMENTS; i++) {
        statement(i);
    }
    CHECK(prepared::find(cache, d.database, oldest->id));
    CHECK(prepared::find(cache, d.database, kept->id));
    auto next = statement(2);
    statement(prepared::MAX_LIVE_PREPARED_STATEMENTS);
    CHECK(cache.entries.length == prepared::MAX_LIVE_PREPARED_STATEMENTS);
    CHECK(prepared::find(cache, d.database, oldest->id));
    CHECK(prepared::find(cache, d.database, next->id));

    // a request holds the statement it runs, whatever the cache drops
    for (U64 i = 0; i < prepared::MAX_LIVE_PREPARED_STATEMENTS; i++) {
        statement(2000 + i);
    }
    CHECK(!prepared::find(cache, d.database, oldest->id));
    CHECK(select_prepared(d, *oldest, terms(int_term(1))) == "3");
}
