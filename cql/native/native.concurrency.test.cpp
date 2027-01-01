#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <coroutine>
#include <string>

#include <plexdb/macros/macros.h>
#include <plexdb/test_macros/test_macros.h>
#include <cql/test_macros/test_macros.h>

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.pager;
import plexdb.test.pager_helpers;
import plexdb.test.server_helpers;
import plexdb.dynamic.containers;

import cql.engine;
import cql.native;
import cql.test_helpers;

using namespace plexdb;
using namespace plexdb::os;
using namespace cql;
using namespace cql::test;

// Requests pipelined on one connection: the client sends them all before reading any
// response, so the server sees them in flight together.
static void send_pipelined(Socket& client, const DynamicArray<DynamicArray<U8>>& frames) {
    DynamicArray<U8> bytes{};
    for (U64 i = 0; i < frames.length; i++) {
        U64 old = bytes.length;
        resize(bytes, old + frames[i].length);
        os::memory_copy(bytes.ptr + old, frames[i].ptr, frames[i].length);
    }
    send_raw(client, bytes);
}

static String8 insert_query(AutoString8& storage, S32 id) {
    storage = AutoString8(String8(fmt("INSERT INTO ks.t (id, v) VALUES (%d, %d);", id, id * 10)));
    return String8(storage);
}

static void create_table(Socket& client) {
    REQUIRE(send_query(client, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};").opcode == op::RESULT);
    REQUIRE(send_query(client, "CREATE TABLE ks.t (id int PRIMARY KEY, v int);").opcode == op::RESULT);
}

static void check_pipelined_inserts(Socket& client, S32 count) {
    DynamicArray<DynamicArray<U8>> frames{};
    for (S32 i = 0; i < count; i++) {
        AutoString8 q;
        push_back(frames, build_query(insert_query(q, i), S16(i + 1)));
    }
    send_pipelined(client, frames);

    DynamicArray<bool> answered{};
    resize(answered, U64(count) + 1);
    for (S32 i = 0; i < count; i++) {
        Frame f = recv_frame(client);
        CHECK(f.opcode == op::RESULT);
        REQUIRE(f.stream >= 1);
        REQUIRE(f.stream <= count);
        CHECK(!answered[U64(f.stream)]);
        answered[U64(f.stream)] = true;
    }

    Frame sel               = send_query(client, "SELECT COUNT(*) FROM ks.t;", S16(count + 1));
    U8    expected_count[8] = {0, 0, 0, 0, 0, 0, 0, U8(count)};
    CHECK(sel.opcode == op::RESULT);
    CHECK(body_contains(sel, expected_count, 8));
}

CQL_NATIVE_TEST_CASE("Pipelined requests on one connection all complete with their stream ids", "[cql.native][concurrency]") {
    run_native_server_with_handshake(fixture, [](Socket& client, Notifier& interrupt) {
        create_table(client);
        check_pipelined_inserts(client, 48);
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("requests beyond the server's limit wait and are all answered", "[cql.native][concurrency]") {
    native::ServerConfig config;
    config.max_in_flight = GENERATE(1_u64, 3_u64);
    run_native_server_with_config(fixture, config, [](U16 port, Notifier& interrupt) {
        Socket clients[4];
        for (Socket& client : clients) {
            client = client_connect(port);
            handshake(client);
        }
        create_table(clients[0]);

        constexpr S32 COUNT = 30;
        S32           id    = 0;
        for (Socket& client : clients) {
            DynamicArray<DynamicArray<U8>> frames{};
            for (S32 i = 0; i < COUNT; i++) {
                AutoString8 q;
                push_back(frames, build_query(insert_query(q, id++), S16(i)));
            }
            send_pipelined(client, frames);
        }
        for (Socket& client : clients) {
            for (S32 i = 0; i < COUNT; i++) {
                CHECK(recv_frame(client).opcode == op::RESULT);
            }
        }
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("clients that do not read leave the others able to run requests", "[cql.native][concurrency]") {
    native::ServerConfig config;
    config.max_in_flight = 2;
    run_native_server_with_config(fixture, config, [](U16 port, Notifier& interrupt) {
        Socket reader = client_connect(port);
        handshake(reader);
        REQUIRE(send_query(reader, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};").opcode == op::RESULT);
        REQUIRE(send_query(reader, "CREATE TABLE ks.t (id int PRIMARY KEY, v text);").opcode == op::RESULT);
        std::string insert = "INSERT INTO ks.t (id, v) VALUES (1, '" + std::string(1'000'000, 'x') + "');";
        REQUIRE(send_query(reader, insert.c_str()).opcode == op::RESULT);

        // more than the socket buffers and the server's own hold
        Socket                         silent = client_connect(port);
        DynamicArray<DynamicArray<U8>> frames{};
        for (S32 i = 0; i < 40; i++) {
            push_back(frames, build_query("SELECT v FROM ks.t WHERE id = 1;", S16(i)));
        }
        handshake(silent);
        send_pipelined(silent, frames);

        for (S32 i = 0; i < 20; i++) {
            CHECK(send_query(reader, "SELECT release_version FROM system.local;").opcode == op::RESULT);
        }
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("Stopping with pipelined writes unanswered leaves nothing running or locked", "[cql.native][concurrency]") {
    run_native_server_with_handshake(fixture, [](Socket& client, Notifier& interrupt) {
        create_table(client);
        DynamicArray<DynamicArray<U8>> frames{};
        for (S32 i = 0; i < 100; i++) {
            AutoString8 q;
            push_back(frames, build_query(insert_query(q, i), S16(i + 1)));
        }
        send_pipelined(client, frames);
        signal_notify_safe(interrupt);
    });
    pager::validate(fixture.pager);
    run_test_task([](Pager* pager) -> coroutine::Task<> {
        pager::WriteTx tx = co_await pager::begin_write(*pager);
        pager::rollback(tx);
    }(&fixture.pager));
}

CQL_NATIVE_TEST_CASE("A query pipelined behind STARTUP runs after READY", "[cql.native][concurrency]") {
    run_native_server(fixture, [](Socket& client, Notifier& interrupt) {
        DynamicArray<DynamicArray<U8>> frames{};
        push_back(frames, build_startup(0));
        push_back(frames, build_query("SELECT release_version FROM system.local;", 1));
        send_pipelined(client, frames);

        Frame ready = recv_frame(client);
        CHECK(ready.opcode == op::READY);
        CHECK(ready.stream == 0);
        Frame rows = recv_frame(client);
        CHECK(rows.opcode == op::RESULT);
        CHECK(rows.stream == 1);
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("USE pipelined with queries never corrupts the connection keyspace", "[cql.native][concurrency]") {
    run_native_server_with_handshake(fixture, [](Socket& client, Notifier& interrupt) {
        REQUIRE(send_query(client, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};").opcode == op::RESULT);
        REQUIRE(send_query(client, "CREATE KEYSPACE other_keyspace_with_a_longer_name WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};").opcode == op::RESULT);
        REQUIRE(send_query(client, "CREATE TABLE ks.t (id int PRIMARY KEY, v int);").opcode == op::RESULT);
        REQUIRE(send_query(client, "CREATE TABLE other_keyspace_with_a_longer_name.t (id int PRIMARY KEY, v int);").opcode == op::RESULT);

        // alternating USE statements with unqualified writes in flight together: each write
        // lands in one of the two keyspaces, and every response is well formed
        DynamicArray<DynamicArray<U8>> frames{};
        constexpr S32                  COUNT = 40;
        for (S32 i = 0; i < COUNT; i++) {
            AutoString8 q = i % 4 == 0 ? AutoString8(i % 8 == 0 ? "USE ks;" : "USE other_keyspace_with_a_longer_name;")
                                       : fmt("INSERT INTO t (id, v) VALUES (%d, 1);", i);
            push_back(frames, build_query(String8(q), S16(i + 1)));
        }
        send_pipelined(client, frames);
        for (S32 i = 0; i < COUNT; i++) {
            Frame f = recv_frame(client);
            CHECK(f.stream >= 1);
            CHECK(f.stream <= COUNT);
            CHECK((f.opcode == op::RESULT || f.opcode == op::ERROR));
        }

        // once a USE's response has arrived, requests sent after it see its keyspace
        REQUIRE(result_kind(send_query(client, "USE ks;")) == result::SET_KEYSPACE);
        CHECK(send_query(client, "INSERT INTO t (id, v) VALUES (1000, 7);").opcode == op::RESULT);
        Frame sel      = send_query(client, "SELECT v FROM ks.t WHERE id = 1000;");
        U8    seven[4] = {0, 0, 0, 7};
        CHECK(body_contains(sel, seven, 4));
        signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("Closing a connection with requests in flight leaves the server serving others", "[cql.native][concurrency]") {
    // @note the server answers requests whose client has gone; the server binary ignores SIGPIPE too
    os::signal_ignore_pipe();
    native::ServerConfig config{};
    run_native_server_with_config(fixture, config, [](U16 port, Notifier& interrupt) {
        {
            Socket setup = client_connect(port);
            handshake(setup);
            create_table(setup);
        }
        for (S32 round = 0; round < 8; round++) {
            Socket client = client_connect(port);
            handshake(client);
            DynamicArray<DynamicArray<U8>> frames{};
            for (S32 i = 0; i < 32; i++) {
                AutoString8 q;
                push_back(frames, build_query(insert_query(q, round * 100 + i), S16(i + 1)));
            }
            send_pipelined(client, frames);
            // closed without reading any response
        }

        Socket client = client_connect(port);
        handshake(client);
        CHECK(send_query(client, "INSERT INTO ks.t (id, v) VALUES (5000, 1);").opcode == op::RESULT);
        CHECK(send_query(client, "SELECT v FROM ks.t WHERE id = 5000;").opcode == op::RESULT);
        signal_notify_safe(interrupt);
    });
}
