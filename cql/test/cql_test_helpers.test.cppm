module;
#include <coroutine>

export module cql.test_helpers;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.aio.worker;
import plexdb.tcp;
import plexdb.threads;
import plexdb.pager;
import plexdb.coroutine;
import plexdb.dynamic.containers;

import plexdb.test.pager_helpers;
import plexdb.test.server_helpers;

import cql.engine;
import cql.column_types;
import cql.prepared;
import cql.native;

using namespace plexdb;
using namespace plexdb::os;
using namespace cql;
using namespace cql::column_types;

export namespace cql::test {
    // ========================================================================
    // opcodes / result kinds
    // ========================================================================
    namespace op {
        constexpr U8 ERROR     = 0x00;
        constexpr U8 STARTUP   = 0x01;
        constexpr U8 READY     = 0x02;
        constexpr U8 OPTIONS   = 0x05;
        constexpr U8 SUPPORTED = 0x06;
        constexpr U8 QUERY     = 0x07;
        constexpr U8 RESULT    = 0x08;
        constexpr U8 PREPARE   = 0x09;
        constexpr U8 EXECUTE   = 0x0A;
        constexpr U8 BATCH     = 0x0D;
    }

    namespace result {
        constexpr S32 VOID          = 0x0001;
        constexpr S32 ROWS          = 0x0002;
        constexpr S32 SET_KEYSPACE  = 0x0003;
        constexpr S32 PREPARED      = 0x0004;
        constexpr S32 SCHEMA_CHANGE = 0x0005;
    }

    constexpr U8 RESPONSE_VERSION = 0x84;

    // ========================================================================
    // server fixture
    //   @note Pager is not movable in convenient ways here, so ServerFixture
    //   lives on the stack and is mutated by open/close.
    // ========================================================================
    struct ServerFixture {
        Handle                  db_file  = zero_handle();
        Handle                  wal_file = zero_handle();
        Pager                   pager;
        engine::Database        database;
        prepared::PreparedCache cache;
        U16                     port      = 0;
        U64                     page_size = 4_kb;
    };

    coroutine::Task<void> open_server(ServerFixture& f);
    void                  close_server(ServerFixture& f);

    Socket client_connect(U16 port, int timeout_ms = 2000);

    // ========================================================================
    // native frame I/O
    // ========================================================================
    struct Frame {
        DynamicArray<U8> body;
        U8               version  = 0;
        U8               flags    = 0;
        S16              stream   = 0;
        U8               opcode   = 0;
        S32              body_len = 0;
    };

    // Low-level byte encoders for building bodies and frames
    void append_u8(DynamicArray<U8>& buf, U8 v);
    void append_be_u16(DynamicArray<U8>& buf, U16 v);
    void append_be_s32(DynamicArray<U8>& buf, S32 v);
    void append_be_s64(DynamicArray<U8>& buf, S64 v);
    void append_be_f64(DynamicArray<U8>& buf, F64 v);
    void append_bytes(DynamicArray<U8>& buf, const U8* data, U64 n);

    void append_cql_string(DynamicArray<U8>& buf, String8 s);
    void append_cql_long_string(DynamicArray<U8>& buf, String8 s);
    void append_cql_short_bytes(DynamicArray<U8>& buf, const U8* data, U16 n);
    void append_cql_bytes(DynamicArray<U8>& buf, const U8* data, S32 n);

    // Wrap the buffer with the 9-byte frame header at the given protocol version.
    void prepend_frame_header(DynamicArray<U8>& buf, U8 opcode, S16 stream, U8 version);
    // Convenience for the (still common) v4-only case.
    void prepend_v4_header(DynamicArray<U8>& buf, U8 opcode, S16 stream);

    // Construct ready-to-send frames
    DynamicArray<U8> build_startup(S16 stream = 0, U8 version = 4);
    DynamicArray<U8> build_options(S16 stream = 0);
    DynamicArray<U8> build_query(String8 cql, S16 stream = 0);
    DynamicArray<U8> build_prepare(String8 cql, S16 stream = 0);

    // Version-aware: once handshake() has negotiated protocol 5 on this
    // thread, these transparently wrap/unwrap the v5 outer frame (CRC24
    // header, CRC32 payload) around the same v4-style envelope bytes.
    // STARTUP/OPTIONS never go through this — see send_startup/send_options.
    void  send_frame(Socket& socket, const DynamicArray<U8>& frame);
    Frame recv_frame(Socket& socket);

    // Unwrapped bytes / v4-style envelopes regardless of the negotiated version.
    void  send_raw(Socket& socket, const DynamicArray<U8>& bytes);
    Frame recv_raw(Socket& socket);
    // Selects the framing send_frame/recv_frame use on this thread (handshake() sets it).
    void set_connection_version(U8 version);

    // Send-then-recv convenience
    Frame send_startup(Socket& socket, S16 stream = 0, U8 version = 4);
    Frame send_options(Socket& socket, S16 stream = 0);
    Frame send_query(Socket& socket, String8 cql, S16 stream = 0);
    Frame send_prepare(Socket& socket, String8 cql, S16 stream = 0);

    // Perform STARTUP at the given protocol version and assert via
    // assert_true that READY is returned. Negotiating version 5 switches
    // send_frame/recv_frame on this thread to v5 outer-frame wrapping for
    // the rest of the connection — the same low-level helpers every existing
    // test already uses, so no test body needs to know which version it's
    // running under.
    void handshake(Socket& socket, U8 version = 4);

    // ========================================================================
    // frame inspection
    // ========================================================================
    S32     result_kind(const Frame& f);
    String8 body_str(const Frame& f);
    bool    body_contains(const Frame& f, String8 needle);
    bool    body_contains(const Frame& f, const U8* needle, U64 needle_len);
    // Returns the first offset where `needle` appears in the body, or MAX_U64 if absent.
    U64 body_index_of(const Frame& f, String8 needle);

    // Read prepared-statement id ([short bytes] starting at body offset 4).
    // The returned view points into f.body and is valid until f is destroyed.
    TArrayView<const U8> read_prepared_id(const Frame& f);

    // ========================================================================
    // typed bind-value helpers (CQL [bytes] encoding for EXECUTE / QUERY bodies)
    // ========================================================================
    void append_cql_bind_s32(DynamicArray<U8>& buf, S32 v);     // [bytes] of 4
    void append_cql_bind_s64(DynamicArray<U8>& buf, S64 v);     // [bytes] of 8
    void append_cql_bind_f64(DynamicArray<U8>& buf, F64 v);     // [bytes] of 8
    void append_cql_bind_str(DynamicArray<U8>& buf, String8 s); // [bytes] of s.length

    // one bind value on its own
    DynamicArray<U8> int_value(S32 v);
    DynamicArray<U8> text_value(String8 s);

    // Named-value prefix: [string] name then the bind value bytes
    void append_cql_named_s32(DynamicArray<U8>& buf, String8 name, S32 v);
    void append_cql_named_s64(DynamicArray<U8>& buf, String8 name, S64 v);
    void append_cql_named_f64(DynamicArray<U8>& buf, String8 name, F64 v);
    void append_cql_named_str(DynamicArray<U8>& buf, String8 name, String8 s);

    // ========================================================================
    // server runner
    //   The client lambda runs on a background thread, the server on the main
    //   (calling) thread. The client is responsible for calling
    //   signal_notify_safe(interrupt) before returning — without it the
    //   server will not shut down and the test will hang.
    // ========================================================================

    // serves until the interrupt fires, and leaves the pager open
    void serve(
        engine::Database& database, prepared::PreparedCache& cache, U16 port, const native::ServerConfig& config,
        const auto& on_ready, aio::Interrupt& interrupt, os::Poll& poll
    ) {
        native::SchemaChangeSubscribers subscribers;
        native::RequestTasks            requests;
        auto                            handle_connection = [&](const tcp::Request& req) {
            return native::handle_connection(database, cache, config, subscribers, requests, req);
        };
        auto               tcp_server = tcp::create_tcp_server(&handle_connection, poll, false);
        aio::EventConsumer no_worker{};
        auto               run = [&]() -> coroutine::Task<> {
            co_await native::create_login_roles(database, config);
            auto error = tcp::listen(tcp_server, os::IPV4_LOOPBACK, port);
            assert_true_always(!error, "the test server cannot listen");
            on_ready();
            co_await aio::wait(interrupt);
            co_await tcp::close(tcp_server);
            co_await coroutine::join(requests);
            co_await pager::wait_idle(*database.pager);
        };
        aio::run(poll, run(), g_test_sync_consumer, database.worker != nullptr ? database.worker->consumer : no_worker, tcp_server.consumer, interrupt.consumer);
    }

    // Fixture-based variant (standard single-session tests)
    template<typename ClientFn>
    void run_native_server(ServerFixture& f, ClientFn&& client_fn) {
        run_server_test("cql-test-client", [&](Notifier& interrupt) {
                Socket client = client_connect(f.port);
                client_fn(client, interrupt); }, [&](auto on_ready, auto& server_interrupt, auto& poll) { serve(f.database, f.cache, f.port, {}, on_ready, server_interrupt, poll); });
    }

    // Fixture variant with a server configuration (e.g. authentication). The client lambda
    // receives the port so it can open extra connections.
    template<typename ClientFn>
    void run_native_server_with_config(ServerFixture& f, const native::ServerConfig& config, ClientFn&& client_fn) {
        run_server_test("cql-test-client", [&](Notifier& interrupt) { client_fn(f.port, interrupt); }, [&](auto on_ready, auto& server_interrupt, auto& poll) {
            aio::Worker worker{poll};
            f.database.worker = &worker;
            serve(f.database, f.cache, f.port, config, on_ready, server_interrupt, poll);
            f.database.worker = nullptr; });
    }

    // Variant for multi-session / WAL / crash tests where the caller manages
    // file handles and pager lifecycle manually.
    template<typename ClientFn>
    void run_native_server(engine::Database& database, prepared::PreparedCache& cache, U16 port, ClientFn&& client_fn) {
        run_server_test("cql-test-client", [&](Notifier& interrupt) {
                Socket client = client_connect(port);
                client_fn(client, interrupt); }, [&](auto on_ready, auto& server_interrupt, auto& poll) { serve(database, cache, port, {}, on_ready, server_interrupt, poll); });
    }

    // Handshake variants (perform STARTUP before handing socket to client_fn).
    // `version` is the protocol version (4 or 5) for the whole connection.
    template<typename ClientFn>
    void run_native_server_with_handshake(ServerFixture& f, ClientFn&& client_fn, U8 version = 4) {
        run_native_server(f, [&](Socket& client, Notifier& interrupt) {
            handshake(client, version);
            client_fn(client, interrupt);
        });
    }

    template<typename ClientFn>
    void run_native_server_with_handshake(engine::Database& database, prepared::PreparedCache& cache, U16 port, ClientFn&& client_fn, U8 version = 4) {
        run_native_server(database, cache, port, [&](Socket& client, Notifier& interrupt) {
            handshake(client, version);
            client_fn(client, interrupt);
        });
    }
}
