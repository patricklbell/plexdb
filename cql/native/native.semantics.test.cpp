#include <catch2/catch_test_macros.hpp>

#include <plexdb/macros/macros.h>
#include <plexdb/test_macros/test_macros.h>
#include <cql/test_macros/test_macros.h>

import plexdb.base;
import plexdb.os;
import plexdb.pager;
import plexdb.test.pager_helpers;
import plexdb.aio;
import plexdb.test.server_helpers;

import cql.engine;
import cql.column_types;
import cql.native;
import cql.test_helpers;

using namespace plexdb;
using namespace plexdb::os;
using namespace cql;
using namespace cql::column_types;
using namespace cql::test;

CQL_NATIVE_TEST_CASE("Explicit write timestamps are honoured and non-positive limits are rejected", "[cql.native][semantics]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE sem;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE sem.t (k int PRIMARY KEY, v text);").opcode == op::RESULT);

        for (String8 q : {
                 String8("INSERT INTO sem.t (k, v) VALUES (1, 'a') USING TIMESTAMP 10;"),
                 String8("UPDATE sem.t USING TIMESTAMP 10 SET v = 'a' WHERE k = 1;"),
                 String8("DELETE FROM sem.t USING TIMESTAMP 10 WHERE k = 1;"),
                 String8("BEGIN BATCH USING TIMESTAMP 10 INSERT INTO sem.t (k, v) VALUES (1, 'a'); APPLY BATCH;"),
             }) {
            CHECK(send_query(s, q).opcode == op::RESULT);
        }
        Frame both = send_query(s, "BEGIN BATCH USING TIMESTAMP 10 INSERT INTO sem.t (k, v) VALUES (1, 'a') USING TIMESTAMP 11; APPLY BATCH;");
        CHECK(both.opcode == op::ERROR);
        CHECK(body_contains(both, "Timestamp must be set either on BATCH or individual statements"));
        CHECK(send_query(s, "SELECT * FROM sem.t;").opcode == op::RESULT);

        CHECK(send_query(s, "SELECT * FROM sem.t LIMIT 0;").opcode == op::ERROR);
        CHECK(send_query(s, "SELECT * FROM sem.t LIMIT -1;").opcode == op::ERROR);
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("Filtering compares collection, tuple and UDT columns by value", "[cql.native][semantics]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE fc;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE fc.t (k int PRIMARY KEY, l frozen<list<int>>, st frozen<set<text>>, tp frozen<tuple<int, text>>, d list<duration>);").opcode == op::RESULT);
        CHECK(send_query(s, "INSERT INTO fc.t (k, l, st, tp) VALUES (1, [1, 2], {'x', 'y'}, (1, 'one'));").opcode == op::RESULT);
        CHECK(send_query(s, "INSERT INTO fc.t (k, l, st, tp) VALUES (2, [3], {'z'}, (2, 'two'));").opcode == op::RESULT);

        Frame eq = send_query(s, "SELECT k FROM fc.t WHERE l = [1, 2] ALLOW FILTERING;");
        CHECK(result_kind(eq) == result::ROWS);
        CHECK(body_contains(eq, String8("\x00\x00\x00\x04\x00\x00\x00\x01", 8)));
        CHECK(!body_contains(eq, String8("\x00\x00\x00\x04\x00\x00\x00\x02", 8)));

        Frame gt = send_query(s, "SELECT k FROM fc.t WHERE l > [1, 9] ALLOW FILTERING;");
        CHECK(body_contains(gt, String8("\x00\x00\x00\x04\x00\x00\x00\x02", 8)));
        CHECK(!body_contains(gt, String8("\x00\x00\x00\x04\x00\x00\x00\x01", 8)));

        Frame in = send_query(s, "SELECT k FROM fc.t WHERE st IN ({'z'}, {'q'}) ALLOW FILTERING;");
        CHECK(body_contains(in, String8("\x00\x00\x00\x04\x00\x00\x00\x02", 8)));

        Frame tuple = send_query(s, "SELECT k FROM fc.t WHERE tp = (1, 'one') ALLOW FILTERING;");
        CHECK(body_contains(tuple, String8("\x00\x00\x00\x04\x00\x00\x00\x01", 8)));

        // Durations are unordered, also inside collections.
        CHECK(send_query(s, "SELECT k FROM fc.t WHERE d > [1s] ALLOW FILTERING;").opcode == op::ERROR);
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("Sets and maps are returned in element order", "[cql.native][semantics]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE so;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE so.t (k int PRIMARY KEY, st set<text>, m map<int, text>);").opcode == op::RESULT);
        CHECK(send_query(s, "INSERT INTO so.t (k, st, m) VALUES (1, {'delta', 'alpha', 'charlie', 'bravo'}, {30: 'm30', -5: 'm-5', 7: 'm7'});").opcode == op::RESULT);
        Frame f = send_query(s, "SELECT st, m FROM so.t WHERE k = 1;");
        CHECK(body_index_of(f, "alpha") < body_index_of(f, "bravo"));
        CHECK(body_index_of(f, "bravo") < body_index_of(f, "charlie"));
        CHECK(body_index_of(f, "charlie") < body_index_of(f, "delta"));
        CHECK(body_index_of(f, "m-5") < body_index_of(f, "m7"));
        CHECK(body_index_of(f, "m7") < body_index_of(f, "m30"));
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("Dropping a keyspace drops its user types and the schema still loads", "[cql.native][semantics]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        // every DDL loads the next schema version from storage, so each step below reloads it
        CHECK(send_query(s, "CREATE KEYSPACE ut;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TYPE ut.addr (street text);").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TYPE ut.gone (x int, y frozen<addr>);").opcode == op::RESULT);
        CHECK(send_query(s, "DROP TYPE ut.gone;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE ut.t (k int PRIMARY KEY, a frozen<addr>);").opcode == op::RESULT);
        CHECK(send_query(s, "DROP KEYSPACE ut;").opcode == op::RESULT);

        CHECK(send_query(s, "CREATE KEYSPACE other;").opcode == op::RESULT);

        // a keyspace of the same name starts without the dropped keyspace's types
        CHECK(send_query(s, "CREATE KEYSPACE ut;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE ut.t2 (k int PRIMARY KEY, a frozen<addr>);").opcode == op::ERROR);
        CHECK(send_query(s, "CREATE TYPE ut.addr (zip int);").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE ut.t2 (k int PRIMARY KEY, a frozen<addr>);").opcode == op::RESULT);
        CHECK(send_query(s, "INSERT INTO ut.t2 (k, a) VALUES (1, {zip: 2000});").opcode == op::RESULT);
        CHECK(result_kind(send_query(s, "SELECT * FROM ut.t2;")) == result::ROWS);
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("a traced query can be read from system_traces under the id its response carries", "[cql.native][semantics]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE tr;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE tr.t (k int PRIMARY KEY, v text);").opcode == op::RESULT);

        Frame untraced = send_query(s, "SELECT * FROM tr.t;");
        CHECK((untraced.flags & 0x02) == 0);

        DynamicArray<U8> request = build_query("INSERT INTO tr.t (k, v) VALUES (1, 'traced');");
        request[1] |= 0x02;
        send_frame(s, request);
        Frame traced = recv_frame(s);
        REQUIRE(traced.opcode == op::RESULT);
        CHECK((traced.flags & 0x02) != 0);
        REQUIRE(traced.body.length >= 20);
        const U8* id = traced.body.ptr;
        CHECK(traced.body[16] == 0);
        CHECK(traced.body[17] == 0);
        CHECK(traced.body[18] == 0);
        CHECK(traced.body[19] == U8(result::VOID));

        AutoString8 where   = AutoString8(fmt(" WHERE session_id = %02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x;", id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7], id[8], id[9], id[10], id[11], id[12], id[13], id[14], id[15]));
        Frame       session = send_query(s, AutoString8("SELECT parameters, request, duration FROM system_traces.sessions") + where);
        CHECK(result_kind(session) == result::ROWS);
        CHECK(body_contains(session, "INSERT INTO tr.t (k, v) VALUES (1, 'traced');"));
        CHECK(body_contains(session, "Execute CQL3 query"));

        DynamicArray<U8> role = build_query("CREATE ROLE r WITH PASSWORD = 'secret';");
        role[1] |= 0x02;
        send_frame(s, role);
        CHECK(recv_frame(s).opcode == op::ERROR);
        Frame sessions = send_query(s, "SELECT parameters FROM system_traces.sessions;");
        CHECK(body_contains(sessions, "CREATE ROLE r WITH PASSWORD *******"));
        CHECK_FALSE(body_contains(sessions, "secret"));

        Frame steps = send_query(s, AutoString8("SELECT activity FROM system_traces.events") + where);
        CHECK(result_kind(steps) == result::ROWS);
        CHECK(body_contains(steps, "Executing statement"));
        CHECK(body_contains(steps, "Request complete"));

        CHECK(send_query(s, AutoString8("DELETE FROM system_traces.events") + where).opcode == op::ERROR);
        CHECK(send_query(s, "CREATE TABLE system_traces.mine (k int PRIMARY KEY);").opcode == op::ERROR);
        CHECK(send_query(s, "INSERT INTO system_schema.keyspaces (keyspace_name) VALUES ('x');").opcode == op::ERROR);
        signal_notify_safe(interrupt);
    });
}

namespace {
    DynamicArray<U8> build_paged_query(String8 cql, S32 page_size, const DynamicArray<U8>& paging_state) {
        DynamicArray<U8> b;
        append_cql_long_string(b, cql);
        append_be_u16(b, 0x0001);
        append_be_s32(b, 0x04 | (paging_state.length > 0 ? 0x08 : 0)); // PAGE_SIZE, PAGING_STATE
        append_be_s32(b, page_size);
        if (paging_state.length > 0) {
            append_cql_bytes(b, paging_state.ptr, S32(paging_state.length));
        }
        prepend_frame_header(b, op::QUERY, 0, 5);
        return b;
    }

    S32 read_s32_at(const Frame& f, U64& at) {
        S32 v = S32((U32(f.body[at]) << 24) | (U32(f.body[at + 1]) << 16) | (U32(f.body[at + 2]) << 8) | U32(f.body[at + 3]));
        at += 4;
        return v;
    }

    void skip_string_at(const Frame& f, U64& at) {
        at += 2 + ((U64(f.body[at]) << 8) | U64(f.body[at + 1]));
    }

    // the int values of a one-column ROWS result, and its paging state
    struct IntPage {
        DynamicArray<S32> values;
        DynamicArray<U8>  paging_state;
    };

    IntPage read_int_page(const Frame& f) {
        IntPage page;
        U64     at    = 4;
        S32     flags = read_s32_at(f, at);
        CHECK(read_s32_at(f, at) == 1);
        if (flags & 0x0002) {
            S32 n = read_s32_at(f, at);
            REQUIRE(n > 0);
            for (S32 i = 0; i < n; i++) {
                push_back(page.paging_state, f.body[at + U64(i)]);
            }
            at += U64(n);
        }
        skip_string_at(f, at); // keyspace
        skip_string_at(f, at); // table
        skip_string_at(f, at); // column name
        at += 2;               // [option] int
        S32 rows = read_s32_at(f, at);
        for (S32 i = 0; i < rows; i++) {
            REQUIRE(read_s32_at(f, at) == 4);
            push_back(page.values, read_s32_at(f, at));
        }
        CHECK(at == f.body.length);
        return page;
    }
}

CQL_NATIVE_TEST_CASE("a paged query returns its paging state in the metadata and resumes from it", "[cql.native][semantics]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE pg;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE pg.t (k int, c int, PRIMARY KEY (k, c));").opcode == op::RESULT);
        for (int c = 0; c < 10; c++) {
            CHECK(send_query(s, AutoString8(fmt("INSERT INTO pg.t (k, c) VALUES (0, %d);", c))).opcode == op::RESULT);
        }
        DynamicArray<S32> all;
        DynamicArray<U8>  state;
        U64               pages = 0;
        do {
            send_frame(s, build_paged_query("SELECT c FROM pg.t WHERE k = 0;", 4, state));
            Frame f = recv_frame(s);
            REQUIRE(f.opcode == op::RESULT);
            IntPage page = read_int_page(f);
            CHECK(page.values.length <= 4);
            for (S32 v : page.values) {
                push_back(all, v);
            }
            state = move(page.paging_state);
            pages++;
        } while (state.length > 0 && pages < 10);
        CHECK(pages == 3);
        REQUIRE(all.length == 10);
        for (S32 i = 0; i < 10; i++) {
            CHECK(all[U64(i)] == i);
        }

        DynamicArray<U8> bad;
        push_back(bad, U8(42));
        send_frame(s, build_paged_query("SELECT c FROM pg.t WHERE k = 0;", 4, bad));
        Frame rejected = recv_frame(s);
        CHECK(rejected.opcode == op::ERROR);
        CHECK(body_contains(rejected, "Invalid value for the paging state"));
        signal_notify_safe(interrupt); }, 5);
}
