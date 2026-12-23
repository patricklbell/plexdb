#include <coroutine>

#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.engine;
import cql.test.engine_helpers;
import plexdb.test.pager_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

namespace {
    AutoString8 joined(const DynamicArray<AutoString8>& rows) {
        AutoString8 out{""};
        for (const auto& row : rows) {
            out = out + row + " | ";
        }
        return out;
    }

    // Reading `cql` a page at a time returns the rows of one unpaged read, in the same order.
    void check_pages_match(Database& d, String8 cql) {
        INFO(cql);
        AutoString8 whole = joined(select(d, cql).rows);
        for (U64 page_size : {1, 2, 3, 7, 1000}) {
            INFO("page size " << page_size);
            PagedRows paged = select_pages(d, cql, page_size);
            CHECK(String8(joined(paged.rows)) == String8(whole));
        }
    }

    // One page; returns its paging state, empty after the last page.
    DynamicArray<U8> one_page(Database& d, String8 cql, U64 page_size, const DynamicArray<U8>& state, CollectedRows& rows) {
        INFO(cql);
        auto result = run_page(d, cql, {
                                           .size = page_size, .state = {state.ptr, state.length}
        },
                               collect_rows(rows));
        REQUIRE(type_matches_tag<engine::Rows>(result));
        return move(get<engine::Rows>(result).paging_state);
    }

    engine::ExecutionResult page_with_state(Database& d, String8 cql, const DynamicArray<U8>& state) {
        return run_page(d, cql, {
                                    .size = 2, .state = {state.ptr, state.length}
        },
                        discard_rows());
    }

    bool invalid(const engine::ExecutionResult& result) {
        return type_matches_tag<engine::Failure>(result) && get<engine::Failure>(result).kind == engine::FailureKind::Invalid;
    }
}

TEST_CASE("Paging a table without clustering keys returns every row once", "[cql][engine][paging]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks;");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v text);");
    for (int i = 0; i < 40; i++) {
        exec(d, AutoString8(fmt("INSERT INTO ks.t (k, v) VALUES (%d, 'v%d');", i, i)));
    }
    check_pages_match(d, "SELECT * FROM ks.t;");
    check_pages_match(d, "SELECT k FROM ks.t WHERE token(k) > 0;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE v > 'v2' ALLOW FILTERING;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k IN (5, 1, 9, 33);");
    check_pages_match(d, "SELECT JSON k, v FROM ks.t;");

    PagedRows paged = select_pages(d, "SELECT * FROM ks.t;", 15);
    CHECK(paged.rows.length == 40);
    REQUIRE(paged.page_lengths.length == 3);
    CHECK(paged.page_lengths[0] == 15);
    CHECK(paged.page_lengths[2] == 10);
}

TEST_CASE("Paging rows of clustered partitions", "[cql][engine][paging]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks;");
    exec(d, "CREATE TABLE ks.t (k int, c1 int, c2 text, v int, s int static, PRIMARY KEY (k, c1, c2));");
    for (int k = 0; k < 5; k++) {
        for (int c1 = 0; c1 < 4; c1++) {
            for (int c2 = 0; c2 < 3; c2++) {
                exec(d, AutoString8(fmt("INSERT INTO ks.t (k, c1, c2, v) VALUES (%d, %d, 'c%d', %d);", k, c1, c2, k * 100 + c1 * 10 + c2)));
            }
        }
        exec(d, AutoString8(fmt("UPDATE ks.t SET s = %d WHERE k = %d;", k, k)));
    }
    // partitions with a static row and no clustering rows
    exec(d, "INSERT INTO ks.t (k, s) VALUES (10, 10);");
    exec(d, "INSERT INTO ks.t (k, s) VALUES (11, 11);");

    check_pages_match(d, "SELECT * FROM ks.t;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k = 2;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k = 2 ORDER BY c1 DESC, c2 DESC;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k = 2 AND c1 >= 1 AND c1 < 3;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k = 2 AND c1 >= 1 AND c1 < 3 ORDER BY c1 DESC, c2 DESC;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k = 2 AND c1 = 1;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k = 2 AND c1 = 1 ORDER BY c1 DESC, c2 DESC;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k = 2 AND (c1, c2) > (1, 'c1');");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k = 2 AND c1 = 1 AND c2 = 'c2';");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k = 2 AND c1 IN (3, 0);");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k IN (4, 0, 10, 2);");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k IN (4, 0, 10, 2) ORDER BY c1 DESC;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k IN (4, 0, 10, 2) ORDER BY c1, c2;");
    check_pages_match(d, "SELECT DISTINCT k, s FROM ks.t;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE v > 150 ALLOW FILTERING;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE c1 = 2 ALLOW FILTERING;");
}

TEST_CASE("LIMIT and PER PARTITION LIMIT hold across pages", "[cql][engine][paging]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks;");
    exec(d, "CREATE TABLE ks.t (k int, c int, v int, PRIMARY KEY (k, c));");
    for (int k = 0; k < 6; k++) {
        for (int c = 0; c < 5; c++) {
            exec(d, AutoString8(fmt("INSERT INTO ks.t (k, c, v) VALUES (%d, %d, %d);", k, c, c)));
        }
    }
    check_pages_match(d, "SELECT * FROM ks.t LIMIT 13;");
    check_pages_match(d, "SELECT * FROM ks.t PER PARTITION LIMIT 2;");
    check_pages_match(d, "SELECT * FROM ks.t PER PARTITION LIMIT 3 LIMIT 10;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k IN (3, 1) ORDER BY c DESC LIMIT 7;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE k IN (3, 1, 5) PER PARTITION LIMIT 2;");

    PagedRows limited = select_pages(d, "SELECT * FROM ks.t LIMIT 10;", 5);
    CHECK(limited.rows.length == 10);
    // the page that reaches the LIMIT is the last
    CHECK(limited.page_lengths.length == 2);
}

TEST_CASE("Paging grouped results counts groups", "[cql][engine][paging]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks;");
    exec(d, "CREATE TABLE ks.t (k int, c1 int, c2 int, v int, PRIMARY KEY (k, c1, c2));");
    for (int k = 0; k < 3; k++) {
        for (int c1 = 0; c1 < 4; c1++) {
            for (int c2 = 0; c2 < 3; c2++) {
                exec(d, AutoString8(fmt("INSERT INTO ks.t (k, c1, c2, v) VALUES (%d, %d, %d, %d);", k, c1, c2, c2 + 1)));
            }
        }
    }
    check_pages_match(d, "SELECT k, c1, sum(v), count(*) FROM ks.t GROUP BY k, c1;");
    check_pages_match(d, "SELECT k, sum(v) FROM ks.t GROUP BY k;");
    check_pages_match(d, "SELECT k, c1, max(v) FROM ks.t WHERE k = 1 GROUP BY k, c1 ORDER BY c1 DESC;");
    check_pages_match(d, "SELECT k, c1, sum(v) FROM ks.t GROUP BY k, c1 LIMIT 5;");
    check_pages_match(d, "SELECT k, c1, sum(v) FROM ks.t GROUP BY k, c1 PER PARTITION LIMIT 2;");

    PagedRows groups = select_pages(d, "SELECT k, c1, sum(v) FROM ks.t GROUP BY k, c1;", 5);
    CHECK(groups.rows.length == 12);
    CHECK(groups.page_lengths[0] == 5);

    // an aggregate without GROUP BY returns its one row whatever the page size
    PagedRows count = select_pages(d, "SELECT count(*), sum(v) FROM ks.t;", 1);
    REQUIRE(count.rows.length == 1);
    CHECK(count.rows[0] == "36, 72");
    CHECK(count.page_lengths.length == 1);
}

TEST_CASE("Paging secondary index queries", "[cql][engine][paging]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks;");
    exec(d, "CREATE TABLE ks.t (k int, c int, v int, s int static, tags set<int>, PRIMARY KEY (k, c));");
    exec(d, "CREATE INDEX ON ks.t (v);");
    exec(d, "CREATE INDEX ON ks.t (s);");
    exec(d, "CREATE INDEX ON ks.t (tags);");
    for (int k = 0; k < 6; k++) {
        for (int c = 0; c < 4; c++) {
            exec(d, AutoString8(fmt("INSERT INTO ks.t (k, c, v, tags) VALUES (%d, %d, %d, {%d, 100});", k, c, c % 2, c)));
        }
        exec(d, AutoString8(fmt("UPDATE ks.t SET s = %d WHERE k = %d;", k % 2, k)));
    }
    check_pages_match(d, "SELECT * FROM ks.t WHERE v = 1;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE s = 0;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE tags CONTAINS 100;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE v = 0 AND c > 0 ALLOW FILTERING;");
    check_pages_match(d, "SELECT * FROM ks.t WHERE v = 1 LIMIT 5;");
}

TEST_CASE("Paging generated tables", "[cql][engine][paging]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks;");
    exec(d, "CREATE TABLE ks.t (k int, c int, d int, PRIMARY KEY (k, c));");
    check_pages_match(d, "SELECT keyspace_name, table_name, column_name FROM system_schema.columns;");
    check_pages_match(d, "SELECT column_name FROM system_schema.columns WHERE keyspace_name = 'ks' AND table_name = 't';");
}

TEST_CASE("Writes between pages are seen after the cursor and never repeat a row", "[cql][engine][paging]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks;");
    exec(d, "CREATE TABLE ks.t (k int, c int, v int, PRIMARY KEY (k, c));");
    for (int c = 0; c < 10; c++) {
        exec(d, AutoString8(fmt("INSERT INTO ks.t (k, c, v) VALUES (0, %d, 0);", c * 10)));
    }
    String8          query = "SELECT c FROM ks.t WHERE k = 0;";
    CollectedRows    first;
    DynamicArray<U8> state = one_page(d, query, 3, {}, first);
    REQUIRE(state.length > 0);
    CHECK(String8(joined(first.rows)) == "0 | 10 | 20 | ");

    // before the cursor, the cursor's own row, and after it
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (0, 5, 0);");
    exec(d, "DELETE FROM ks.t WHERE k = 0 AND c = 20;");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (0, 25, 0);");
    exec(d, "DELETE FROM ks.t WHERE k = 0 AND c = 30;");

    DynamicArray<AutoString8> rest;
    while (state.length > 0) {
        CollectedRows page;
        state = one_page(d, query, 3, state, page);
        for (auto& row : page.rows) {
            push_back(rest, move(row));
        }
    }
    CHECK(String8(joined(rest)) == "25 | 40 | 50 | 60 | 70 | 80 | 90 | ");

    // a partition deleted under the cursor of a scan across partitions
    exec(d, "CREATE TABLE ks.p (k int PRIMARY KEY);");
    for (int k = 0; k < 6; k++) {
        exec(d, AutoString8(fmt("INSERT INTO ks.p (k) VALUES (%d);", k)));
    }
    CollectedRows    scan_first;
    DynamicArray<U8> scan_state = one_page(d, "SELECT k FROM ks.p;", 2, {}, scan_first);
    REQUIRE(scan_first.rows.length == 2);
    exec(d, AutoString8("DELETE FROM ks.p WHERE k = ") + scan_first.rows[1] + ";");
    U64 total = scan_first.rows.length;
    while (scan_state.length > 0) {
        CollectedRows page;
        scan_state = one_page(d, "SELECT k FROM ks.p;", 2, scan_state, page);
        for (const auto& row : page.rows) {
            CHECK(row != scan_first.rows[0]);
            CHECK(row != scan_first.rows[1]);
        }
        total += page.rows.length;
    }
    CHECK(total == 6);
}

TEST_CASE("A paging state that does not fit the query is rejected", "[cql][engine][paging]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks;");
    exec(d, "CREATE TABLE ks.t (k int, c int, v int, PRIMARY KEY (k, c));");
    exec(d, "CREATE INDEX ON ks.t (v);");
    for (int k = 0; k < 4; k++) {
        for (int c = 0; c < 4; c++) {
            exec(d, AutoString8(fmt("INSERT INTO ks.t (k, c, v) VALUES (%d, %d, 1);", k, c)));
        }
    }
    CollectedRows    rows;
    DynamicArray<U8> scan_state = one_page(d, "SELECT * FROM ks.t;", 2, {}, rows);
    REQUIRE(scan_state.length > 0);

    DynamicArray<U8> garbage;
    push_back(garbage, U8(7));
    push_back(garbage, U8(1));
    CHECK(invalid(page_with_state(d, "SELECT * FROM ks.t;", garbage)));
    DynamicArray<U8> truncated = scan_state;
    resize(truncated, truncated.length - 1);
    CHECK(invalid(page_with_state(d, "SELECT * FROM ks.t;", truncated)));
    // a cursor from a scan, for an index query, or outside the partition a query reads
    CHECK(invalid(page_with_state(d, "SELECT * FROM ks.t WHERE v = 1;", scan_state)));
    CollectedRows    other;
    DynamicArray<U8> partition_state = one_page(d, "SELECT * FROM ks.t WHERE k = 3;", 2, {}, other);
    CHECK(invalid(page_with_state(d, "SELECT * FROM ks.t WHERE k = 1;", partition_state)));
    CHECK(invalid(page_with_state(d, "SELECT * FROM ks.t WHERE k IN (0, 1);", partition_state)));
    // a state whose rows already reach the LIMIT
    CHECK(invalid(page_with_state(d, "SELECT * FROM ks.t LIMIT 2;", scan_state)));
    CHECK(type_matches_tag<engine::Rows>(page_with_state(d, "SELECT * FROM ks.t LIMIT 3;", scan_state)));
}
