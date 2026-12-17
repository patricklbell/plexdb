#include <catch2/catch_test_macros.hpp>

#include <initializer_list>

#include <plexdb/macros/macros.h>
#include <plexdb/test_macros/test_macros.h>
#include <cql/test_macros/test_macros.h>

import plexdb.base;
import plexdb.os;
import plexdb.pager;
import plexdb.test.pager_helpers;
import plexdb.aio;
import plexdb.test.server_helpers;
import plexdb.dynamic.containers;

import cql.engine;
import cql.column_types;
import cql.native;
import cql.test_helpers;

using namespace plexdb;
using namespace plexdb::os;
using namespace cql;
using namespace cql::column_types;
using namespace cql::test;

namespace {
    constexpr S32 ERR_INVALID = 0x2200;

    DynamicArray<U8> int_value(S32 x) {
        DynamicArray<U8> v;
        append_cql_bind_s32(v, x);
        return v;
    }

    DynamicArray<U8> text_value(String8 s) {
        DynamicArray<U8> v;
        append_cql_bind_str(v, s);
        return v;
    }

    DynamicArray<U8> length_only(S32 n) {
        DynamicArray<U8> v;
        append_be_s32(v, n);
        return v;
    }

    void append_values(DynamicArray<U8>& b, const DynamicArray<DynamicArray<U8>>& values) {
        append_be_u16(b, 0x0001);
        append_u8(b, values.length ? 0x01 : 0x00);
        if (values.length) {
            append_be_u16(b, U16(values.length));
            for (const auto& v : values) {
                append_bytes(b, v.ptr, v.length);
            }
        }
    }

    Frame execute(Socket& s, TArrayView<const U8> id, const DynamicArray<DynamicArray<U8>>& values) {
        DynamicArray<U8> b;
        append_cql_short_bytes(b, id.ptr, U16(id.length));
        append_values(b, values);
        prepend_frame_header(b, op::EXECUTE, 0, 4);
        send_frame(s, b);
        return recv_frame(s);
    }

    Frame query(Socket& s, String8 cql, const DynamicArray<DynamicArray<U8>>& values) {
        DynamicArray<U8> b;
        append_cql_long_string(b, cql);
        append_values(b, values);
        prepend_frame_header(b, op::QUERY, 0, 4);
        send_frame(s, b);
        return recv_frame(s);
    }

    bool appears_in_order(const Frame& f, std::initializer_list<String8> needles) {
        U64 last = 0;
        for (String8 n : needles) {
            U64 at = body_index_of(f, n);
            if (at == MAX_U64 || at < last) {
                return false;
            }
            last = at;
        }
        return true;
    }
}

CQL_NATIVE_TEST_CASE("Bind markers are numbered in query-text order with schema types", "[cql.native][bind]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE b;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE b.t (pkey int PRIMARY KEY, val text, mp map<text, int>, lst list<int>);").opcode == op::RESULT);

        // DELETE binds its column subscripts before USING, which precedes WHERE.
        Frame del = send_prepare(s, "DELETE mp[?] FROM b.t USING TIMESTAMP ? WHERE pkey = ?;");
        REQUIRE(result_kind(del) == result::PREPARED);
        CHECK(appears_in_order(del, {"key(mp)", "[timestamp]", "pkey"}));

        Frame sel = send_prepare(s, "SELECT val FROM b.t WHERE pkey = ? LIMIT ?;");
        REQUIRE(result_kind(sel) == result::PREPARED);
        CHECK(appears_in_order(sel, {"pkey", "[limit]"}));

        Frame named = send_prepare(s, "UPDATE b.t SET val = :newval WHERE pkey = :which;");
        CHECK(appears_in_order(named, {"newval", "which"}));

        // UPDATE: USING, then SET, then WHERE.
        Frame upd = send_prepare(s, "UPDATE b.t USING TTL ? SET val = ? WHERE pkey = ?;");
        REQUIRE(result_kind(upd) == result::PREPARED);
        CHECK(appears_in_order(upd, {"[ttl]", "val", "pkey"}));
        {
            DynamicArray<DynamicArray<U8>> values;
            push_back(values, int_value(3600));
            push_back(values, text_value("ttl-row"));
            push_back(values, int_value(5));
            CHECK(execute(s, read_prepared_id(upd), values).opcode == op::RESULT);
            CHECK(body_contains(send_query(s, "SELECT val FROM b.t WHERE pkey = 5;"), "ttl-row"));
        }

        // Markers nested in collection literals are typed by element.
        Frame ins = send_prepare(s, "INSERT INTO b.t (pkey, lst, mp) VALUES (?, [?, ?], {?: ?});");
        REQUIRE(result_kind(ins) == result::PREPARED);
        {
            DynamicArray<DynamicArray<U8>> values;
            push_back(values, int_value(1));
            push_back(values, int_value(10));
            push_back(values, int_value(20));
            push_back(values, text_value("nested-key"));
            push_back(values, int_value(30));
            CHECK(execute(s, read_prepared_id(ins), values).opcode == op::RESULT);
            CHECK(body_contains(send_query(s, "SELECT mp FROM b.t WHERE pkey = 1;"), "nested-key"));
        }

        // IN (?, ?) binds each element with the column type.
        {
            DynamicArray<DynamicArray<U8>> values;
            push_back(values, int_value(1));
            push_back(values, int_value(5));
            Frame f = query(s, "SELECT val FROM b.t WHERE pkey IN (?, ?);", values);
            CHECK(result_kind(f) == result::ROWS);
            CHECK(body_contains(f, "ttl-row"));
        }

        // Bound LIMIT: UNSET means no limit, null is invalid.
        {
            DynamicArray<DynamicArray<U8>> values;
            push_back(values, int_value(5));
            push_back(values, length_only(-2));
            CHECK(result_kind(execute(s, read_prepared_id(sel), values)) == result::ROWS);

            DynamicArray<DynamicArray<U8>> nulls;
            push_back(nulls, int_value(5));
            push_back(nulls, length_only(-1));
            CHECK(result_kind(execute(s, read_prepared_id(sel), nulls)) == ERR_INVALID);
        }

        // Markers whose type cannot be inferred are rejected instead of guessed.
        Frame unknown_col = send_prepare(s, "SELECT val FROM b.t WHERE nope = ?;");
        CHECK(result_kind(unknown_col) == ERR_INVALID);
        CHECK(body_contains(unknown_col, "nope"));
        // A function argument takes its parameter's type.
        Frame fn_arg = send_prepare(s, "INSERT INTO b.t (pkey, val) VALUES (?, blobAsText(?));");
        CHECK(result_kind(fn_arg) == result::PREPARED);
        Frame unknown_fn = send_prepare(s, "INSERT INTO b.t (pkey, val) VALUES (?, nofunction(?));");
        CHECK(result_kind(unknown_fn) == ERR_INVALID);
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("A malformed bound collection is rejected with the reason", "[cql.native][bind]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE b;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE b.t (pkey int PRIMARY KEY, l list<text>, m map<text, text>);").opcode == op::RESULT);
        Frame list_ins = send_prepare(s, "INSERT INTO b.t (pkey, l) VALUES (?, ?);");
        Frame map_ins  = send_prepare(s, "INSERT INTO b.t (pkey, m) VALUES (?, ?);");
        REQUIRE(result_kind(list_ins) == result::PREPARED);
        REQUIRE(result_kind(map_ins) == result::PREPARED);

        auto bind = [&](const Frame& prepared, DynamicArray<U8> body) {
            DynamicArray<U8> value;
            append_be_s32(value, S32(body.length));
            append_bytes(value, body.ptr, body.length);
            DynamicArray<DynamicArray<U8>> values;
            push_back(values, int_value(1));
            push_back(values, move(value));
            return execute(s, read_prepared_id(prepared), values);
        };

        Frame empty = bind(list_ins, {});
        CHECK(result_kind(empty) == ERR_INVALID);
        CHECK(body_contains(empty, "Not enough bytes to read a list"));

        Frame huge = bind(list_ins, length_only(0x7fffffff));
        CHECK(result_kind(huge) == ERR_INVALID);
        CHECK(body_contains(huge, "Not enough bytes to read a list"));

        Frame negative = bind(map_ins, length_only(-1));
        CHECK(result_kind(negative) == ERR_INVALID);
        CHECK(body_contains(negative, "The data cannot be deserialized as a map"));
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("A tuple literal of the wrong shape names what is wrong", "[cql.native][bind]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE b;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE b.t (k int PRIMARY KEY, t frozen<tuple<int, text>>, n frozen<tuple<int, tuple<int, text>>>);").opcode == op::RESULT);

        Frame long_tuple = send_query(s, "INSERT INTO b.t (k, t) VALUES (0, (1, 'a', 2));");
        CHECK(result_kind(long_tuple) == ERR_INVALID);
        CHECK(body_contains(long_tuple, "Invalid tuple literal for t: too many elements. Type frozen<tuple<int, text>> expects 2 but got 3"));

        Frame long_component = send_query(s, "INSERT INTO b.t (k, n) VALUES (0, (1, (1, 'a', 2)));");
        CHECK(result_kind(long_component) == ERR_INVALID);
        CHECK(body_contains(long_component, "Invalid tuple literal for n: component 1 is not of type frozen<tuple<int, text>>"));

        Frame not_tuple = send_query(s, "SELECT * FROM b.t WHERE k = (1, 2);");
        CHECK(result_kind(not_tuple) == ERR_INVALID);
        CHECK(body_contains(not_tuple, "Invalid tuple type literal for k of type int"));
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("A marker inside a function call is named for its argument", "[cql.native][bind]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE b;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE b.t (k int PRIMARY KEY, v int);").opcode == op::RESULT);
        Frame sel = send_prepare(s, "SELECT * FROM b.t WHERE k = blobAsInt(?);");
        REQUIRE(result_kind(sel) == result::PREPARED);
        CHECK(body_contains(sel, "arg0(system.blobasint)"));
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("A vector of user type values binds", "[cql.native][bind]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE b;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TYPE b.u (y int);").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE b.t (k int PRIMARY KEY, v vector<frozen<u>, 2>);").opcode == op::RESULT);
        Frame ins = send_prepare(s, "INSERT INTO b.t (k, v) VALUES (0, ?);");
        REQUIRE(result_kind(ins) == result::PREPARED);

        // each element is a vint length, then the user type value: one [bytes] field
        DynamicArray<U8> body;
        for (S32 y : {7, 9}) {
            append_u8(body, 8);
            append_cql_bind_s32(body, y);
        }
        DynamicArray<U8> value;
        append_be_s32(value, S32(body.length));
        append_bytes(value, body.ptr, body.length);
        DynamicArray<DynamicArray<U8>> values;
        push_back(values, move(value));
        CHECK(execute(s, read_prepared_id(ins), values).opcode == op::RESULT);
        CHECK(body_contains(send_query(s, "SELECT JSON v FROM b.t;"), "[{\"y\": 7}, {\"y\": 9}]"));
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("A marker in a parenthesized multi-column IN binds one tuple", "[cql.native][bind]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE b;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE b.t (a int, b int, c int, PRIMARY KEY (a, b, c));").opcode == op::RESULT);
        CHECK(send_query(s, "INSERT INTO b.t (a, b, c) VALUES (0, 4, 7);").opcode == op::RESULT);
        Frame sel = send_prepare(s, "SELECT c FROM b.t WHERE a = ? AND (b, c) IN (?);");
        REQUIRE(result_kind(sel) == result::PREPARED);

        DynamicArray<U8> tuple;
        append_cql_bind_s32(tuple, 4);
        append_cql_bind_s32(tuple, 7);
        DynamicArray<U8> value;
        append_be_s32(value, S32(tuple.length));
        append_bytes(value, tuple.ptr, tuple.length);
        DynamicArray<DynamicArray<U8>> values;
        push_back(values, int_value(0));
        push_back(values, move(value));
        Frame rows = execute(s, read_prepared_id(sel), values);
        CHECK(result_kind(rows) == result::ROWS);
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("Statements Cassandra rejects at prepare time are rejected there", "[cql.native][bind]") {
    run_native_server_with_handshake(fixture, [](Socket& s, Notifier& interrupt) {
        CHECK(send_query(s, "CREATE KEYSPACE b;").opcode == op::RESULT);
        CHECK(send_query(s, "CREATE TABLE b.t (k int PRIMARY KEY, v int, s frozen<set<tuple<int, text>>>);").opcode == op::RESULT);

        Frame not_null = send_prepare(s, "SELECT * FROM b.t WHERE v IS NOT NULL;");
        CHECK(result_kind(not_null) == ERR_INVALID);
        CHECK(body_contains(not_null, "v IS NOT NULL is only supported in materialized view creation"));

        Frame long_element = send_prepare(s, "INSERT INTO b.t (k, s) VALUES (0, {(1, 'a', 1.0)});");
        CHECK(result_kind(long_element) == ERR_INVALID);
        CHECK(body_contains(long_element, "Invalid set literal for s: value (1, 'a', 1.0) is not of type frozen<tuple<int, text>>"));
        signal_notify_safe(interrupt);
    });
}
