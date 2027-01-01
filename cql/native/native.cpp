module;
#include <coroutine>
#include <new>
#include <plexdb/support/tracy/tracy.hpp>

module cql.native;

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.coroutine;
import plexdb.pager;
import plexdb.tcp;

import cql.engine;
import cql.log;
import cql.lz4;
import cql.native.connection;
import cql.native.decode;
import cql.native.encode;
import cql.native.framing;
import cql.native.protocol;
import cql.native.request;
import cql.native.secure_transport;
import cql.native.session;
import cql.prepared;

namespace cql::native {
    // ========================================================================
    // connection state
    // ========================================================================
    // @note requests and event sends run in the server's task set and may outlive the connection's
    // coroutine, which tcp cancels when the socket closes. The state is freed once the coroutine
    // has ended and neither is running.
    struct ConnectionState {
        Connection                transport;
        Session                   session;
        Optional<SecureTransport> secure; // when the client uses TLS

        U64                  requests = 0; // statement requests running
        U64                  events   = 0; // event sends running
        bool                 closing  = false;
        bool                 closed   = false; // the connection's coroutine has ended
        coroutine::WaitQueue requests_changed;
    };

    static void free_if_unused(ConnectionState* c) {
        if (c->closed && c->requests == 0 && c->events == 0) {
            c->~ConnectionState();
            os::deallocate(c, sizeof(*c));
        }
    }

    // Counts one task that uses the state.
    // @note pass it as a task parameter: it is counted when the task is created and released with
    // the task's frame, even when the task is cancelled before it starts
    struct ConnectionUse {
        ConnectionState* c = nullptr;
        U64 ConnectionState::* counter;

        ConnectionUse(ConnectionState* in, U64 ConnectionState::* in_counter)
            : c(in)
            , counter(in_counter) {
            c->*counter += 1;
        }
        ConnectionUse(ConnectionUse&& other)
            : c(other.c)
            , counter(other.counter) {
            other.c = nullptr;
        }
        ConnectionUse(const ConnectionUse&)            = delete;
        ConnectionUse& operator=(const ConnectionUse&) = delete;
        ConnectionUse& operator=(ConnectionUse&&)      = delete;
        ~ConnectionUse() {
            if (c != nullptr) {
                c->*counter -= 1;
                coroutine::wake_all(c->requests_changed);
                free_if_unused(c);
            }
        }
    };

    // ========================================================================
    // events
    // ========================================================================
    static void unsubscribe(SchemaChangeSubscribers& subscribers, ConnectionState* c) {
        for (U64 i = 0; i < subscribers.length; i++) {
            if (subscribers[i] == c) {
                subscribers[i] = subscribers[subscribers.length - 1];
                pop_back(subscribers);
                return;
            }
        }
    }

    static coroutine::Task<> send_schema_change(ConnectionUse use, engine::SchemaChanged change) {
        ConnectionState* c = use.c;
        Frame            frame{.body = {}, .conn = &c->transport, .op = op_codes::EVENT, .stream = -1};
        append_cql_string(frame, "SCHEMA_CHANGE");
        append_schema_change_body(frame, change);
        co_await send_frame(frame);
    }

    // Each subscriber sends the event as its own task, so no connection writes to another.
    static void broadcast_schema_change(const SchemaChangeSubscribers& subscribers, RequestTasks& tasks, const engine::SchemaChanged& change) {
        for (ConnectionState* c : subscribers) {
            if (!c->transport.write_failed) {
                engine::SchemaChanged copy = change;
                coroutine::start(tasks, send_schema_change(ConnectionUse{c, &ConnectionState::events}, move(copy)));
            }
        }
    }

    // ========================================================================
    // envelopes
    // ========================================================================
    // An envelope's body, decompressed when it was compressed.
    struct EnvelopeBody {
        Reader           reader;
        DynamicArray<U8> decompressed;
    };

    // Checks the envelope header against the connection and decompresses the body. Sends an error
    // and returns empty when the connection must close.
    static coroutine::Task<Optional<EnvelopeBody>> open_envelope(Connection& c, const Session& session, TArrayView<const U8> envelope) {
        const U8* header  = envelope.ptr;
        const U8* body    = envelope.ptr + V4_FRAME_HEADER_BYTE_COUNT;
        U64       len     = envelope.length - V4_FRAME_HEADER_BYTE_COUNT;
        const U8  version = header[0] & 0x7Fu;
        const U8  flags   = header[1];
        const S16 stream  = read_be_s16(header + 2);

        if (header[0] & 0x80u) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Received a response envelope; expected a request");
            co_return {};
        }
        if (!session.started) {
            if (version < MIN_PROTOCOL_VERSION || version > MAX_PROTOCOL_VERSION) {
                c.version = 4;
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Invalid or unsupported protocol version (%d); supported versions are (3/v3, 4/v4, 5/v5)", (int)version)));
                co_return {};
            }
            c.version = version;
            if (flags & envelope_flags::COMPRESSION) {
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Compression is not negotiated before STARTUP");
                co_return {};
            }
        } else if (version != c.version) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Invalid message version. Got %d but previous messages on this connection had version %d", (int)version, (int)c.version)));
            co_return {};
        }

        EnvelopeBody out{};
        if (flags & envelope_flags::COMPRESSION) {
            if (c.version >= 5 || !c.compressed) {
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Envelope compression flag set but compression is not in use for this envelope format");
                co_return {};
            }
            // v3/v4 lz4 body: [int] uncompressed length, then an LZ4 block
            if (len < 4) {
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Truncated compressed envelope body");
                co_return {};
            }
            S32 uncompressed = read_be_s32(body);
            if (uncompressed < 0 || U64(uncompressed) > MAX_ENVELOPE_BODY_BYTE_COUNT) {
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Invalid uncompressed envelope length");
                co_return {};
            }
            resize(out.decompressed, U64(uncompressed));
            S32 got = uncompressed == 0 ? 0 : lz4::decompress(body + 4, out.decompressed.ptr, S32(len - 4), uncompressed);
            if (got != uncompressed) {
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "LZ4 decompression of the envelope body failed");
                co_return {};
            }
            body = out.decompressed.ptr;
            len  = out.decompressed.length;
        }

        out.reader = Reader{.p = body, .end = body + len};
        if ((flags & envelope_flags::CUSTOM_PAYLOAD) && c.version >= 4) {
            skip_bytes_map(out.reader);
        }
        co_return out;
    }

    // Runs a session message on the connection's own loop. Returns false when the connection must close.
    static coroutine::Task<bool> handle_session_envelope(
        ConnectionState& c, engine::Database& database, const ServerConfig& config,
        SchemaChangeSubscribers& subscribers, TArrayView<const U8> envelope
    ) {
        const S16              stream = read_be_s16(envelope.ptr + 2);
        const U8               op     = envelope.ptr[4];
        Optional<EnvelopeBody> body   = co_await open_envelope(c.transport, c.session, envelope);
        if (!body) {
            co_return false;
        }
        if (!co_await admit(c.transport, c.session, stream, op)) {
            co_return !c.transport.write_failed;
        }
        if (is_session_message(op)) {
            bool subscribed = c.session.events & event_types::SCHEMA_CHANGE;
            co_await handle_session_message(c.transport, c.session, database, config.credentials.length > 0, stream, op, body->reader);
            if (!subscribed && (c.session.events & event_types::SCHEMA_CHANGE)) {
                push_back(subscribers, &c);
            }
        } else {
            co_await send_error(c.transport, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Unknown or unexpected opcode 0x%02x", (unsigned)op)));
        }
        co_return !c.transport.write_failed;
    }

    // ========================================================================
    // request concurrency
    //   Responses carry their request's stream id and may be sent in any order, and the protocol
    //   orders nothing between requests in flight together: a client that needs B to see A waits
    //   for A's response. So once a session is ready its statements run concurrently; messages
    //   that change the session wait for the others.
    // ========================================================================
    // @note owns its envelope, keyspace and user: the connection's buffers and session move on
    static coroutine::Task<> run_request(
        ConnectionUse use, engine::Database& database, prepared::PreparedCache& cache,
        const SchemaChangeSubscribers& subscribers, RequestTasks& tasks, DynamicArray<U8> envelope,
        AutoString8 keyspace, Optional<AutoString8> user
    ) {
        ConnectionState* c      = use.c;
        const S16        stream = read_be_s16(envelope.ptr + 2);
        const U8         op     = envelope.ptr[4];

        Optional<EnvelopeBody> body = co_await open_envelope(c->transport, c->session, TArrayView<const U8>{envelope.ptr, envelope.length});
        if (!body) {
            c->closing = true;
            co_return;
        }
        const bool     traced  = (envelope.ptr[1] & envelope_flags::TRACING) != 0;
        RequestOutcome outcome = co_await handle_request(
            c->transport, database, cache,
            RequestSession{.keyspace = keyspace, .user = user ? Optional<String8>{String8(*user)} : Optional<String8>{}},
            stream, op, body->reader, traced
        );
        if (outcome.keyspace) {
            c->session.keyspace = move(*outcome.keyspace);
        }
        if (outcome.schema_change) {
            broadcast_schema_change(subscribers, tasks, *outcome.schema_change);
        }
        c->closing |= c->transport.write_failed;
    }

    // Returns false once the connection must close.
    static coroutine::Task<bool> dispatch_envelope(
        ConnectionState& c, engine::Database& database, prepared::PreparedCache& cache, const ServerConfig& config,
        SchemaChangeSubscribers& subscribers, RequestTasks& tasks, TArrayView<const U8> envelope
    ) {
        log::native_info(fmt("RX frame: op=%02x(%s) version=%d stream=%d body_len=%llu", envelope.ptr[4], (const char*)op_codes_to_str(envelope.ptr[4]), (int)(envelope.ptr[0] & 0x7Fu), (int)read_be_s16(envelope.ptr + 2), (unsigned long long)(envelope.length - V4_FRAME_HEADER_BYTE_COUNT)));
        if (!runs_concurrently(c.session, envelope.ptr[4])) {
            co_await coroutine::wait(c.requests_changed, [&c] { return c.requests == 0; });
            if (c.closing) {
                co_return false;
            }
            co_return co_await handle_session_envelope(c, database, config, subscribers, envelope);
        }

        U64 limit = max(config.max_in_flight_per_connection, U64(1));
        co_await coroutine::wait(c.requests_changed, [&c, limit] { return c.requests < limit; });
        if (c.closing || c.transport.write_failed) {
            co_return false;
        }
        DynamicArray<U8> copy{};
        resize(copy, envelope.length);
        os::memory_copy(copy.ptr, envelope.ptr, envelope.length);
        coroutine::start(
            tasks,
            run_request(ConnectionUse{&c, &ConnectionState::requests}, database, cache, subscribers, tasks, move(copy), AutoString8(c.session.keyspace), c.session.user)
        );
        co_return true;
    }

    static coroutine::Task<> connection_loop(
        ConnectionState& c, engine::Database& database, prepared::PreparedCache& cache, const ServerConfig& config,
        SchemaChangeSubscribers& subscribers, RequestTasks& tasks
    ) {
        Connection&      t = c.transport;
        DynamicArray<U8> buf{};
        DynamicArray<U8> payload{};
        DynamicArray<U8> large{}; // a v5 envelope spread over non-self-contained frames

        while (!t.write_failed) {
            if (!t.framed) {
                if (!co_await fill_to(t, buf, 1)) {
                    co_return;
                }
                // @note v1/v2 headers are 8 bytes; answer before trying to parse a v3+ header
                if (!c.session.started && (buf[0] & 0x7Fu) < MIN_PROTOCOL_VERSION) {
                    t.version = 4;
                    co_await send_error(t, 0, error_codes::PROTOCOL_ERROR, String8(fmt("Invalid or unsupported protocol version (%d); supported versions are (3/v3, 4/v4, 5/v5)", (int)(buf[0] & 0x7Fu))));
                    co_return;
                }
                if (!co_await fill_to(t, buf, V4_FRAME_HEADER_BYTE_COUNT)) {
                    co_return;
                }
                U64 size = envelope_size(buf.ptr);
                if (size == 0) {
                    co_await send_error(t, read_be_s16(buf.ptr + 2), error_codes::PROTOCOL_ERROR, "Invalid envelope body length");
                    co_return;
                }
                if (!co_await fill_to(t, buf, size)) {
                    co_return;
                }
                bool keep = co_await dispatch_envelope(c, database, cache, config, subscribers, tasks, TArrayView<const U8>{buf.ptr, size});
                consume_front(buf, size);
                if (!keep) {
                    co_return;
                }
                continue;
            }

            payload.length      = 0;
            bool self_contained = false;
            if (!co_await read_v5_frame(t, buf, payload, self_contained)) {
                co_return;
            }

            if (self_contained) {
                if (large.length > 0) {
                    co_await send_error(t, 0, error_codes::PROTOCOL_ERROR, "Self-contained frame received while a large envelope was incomplete");
                    co_return;
                }
                const U8* p   = payload.ptr;
                const U8* end = payload.ptr + payload.length;
                while (p < end) {
                    if (U64(end - p) < V4_FRAME_HEADER_BYTE_COUNT) {
                        co_await send_error(t, 0, error_codes::PROTOCOL_ERROR, "Truncated envelope in self-contained frame");
                        co_return;
                    }
                    U64 size = envelope_size(p);
                    if (size == 0 || U64(end - p) < size) {
                        co_await send_error(t, read_be_s16(p + 2), error_codes::PROTOCOL_ERROR, "Envelope does not fit its self-contained frame");
                        co_return;
                    }
                    if (!co_await dispatch_envelope(c, database, cache, config, subscribers, tasks, TArrayView<const U8>{p, size})) {
                        co_return;
                    }
                    p += size;
                }
                continue;
            }

            U64 old = large.length;
            resize(large, old + payload.length);
            os::memory_copy(large.ptr + old, payload.ptr, payload.length);
            if (large.length < V4_FRAME_HEADER_BYTE_COUNT) {
                continue;
            }
            U64 size = envelope_size(large.ptr);
            if (size == 0 || large.length > size) {
                co_await send_error(t, 0, error_codes::PROTOCOL_ERROR, "Invalid large envelope framing");
                co_return;
            }
            if (large.length == size) {
                bool keep    = co_await dispatch_envelope(c, database, cache, config, subscribers, tasks, TArrayView<const U8>{large.ptr, size});
                large.length = 0;
                if (!keep) {
                    co_return;
                }
            }
        }
    }

    // Ends the connection's use of its state, including when tcp cancels the coroutine.
    struct ConnectionClose {
        ConnectionState*         c;
        SchemaChangeSubscribers* subscribers;

        ConnectionClose(ConnectionState* in, SchemaChangeSubscribers* in_subscribers)
            : c(in)
            , subscribers(in_subscribers) {
        }
        ConnectionClose(const ConnectionClose&)            = delete;
        ConnectionClose& operator=(const ConnectionClose&) = delete;
        ~ConnectionClose() {
            unsubscribe(*subscribers, c);
            c->transport.write_failed = true;
            if (c->secure) {
                c->secure->closed = true;
            }
            c->closing = true;
            c->closed  = true;
            free_if_unused(c);
        }
    };

    coroutine::Task<void> create_login_roles(engine::Database& database, const ServerConfig& config) {
        for (const AuthCredential& credential : config.credentials) {
            co_await engine::create_superuser_if_missing(database, credential.username, credential.password);
        }
        co_await pager::wait_idle(*database.pager);
    }

    coroutine::Task<void> serve(tcp::TcpServer& server, aio::Interrupt& interrupt, RequestTasks& requests, engine::Database& database) {
        co_await tcp::serve_until(server, interrupt);
        // @note no client can hold these up: they no longer have a connection to send on
        co_await coroutine::join(requests);
        co_await pager::wait_idle(*database.pager);
    }

    coroutine::Task<void> handle_connection(
        engine::Database& database, prepared::PreparedCache& cache, const ServerConfig& config,
        SchemaChangeSubscribers& subscribers, RequestTasks& tasks, const tcp::Request& req
    ) {
        auto* c          = new (os::allocate_zero(sizeof(ConnectionState))) ConnectionState{};
        c->transport.req = &req;
        if (config.tls != nullptr) {
            c->secure.emplace(req, *config.tls);
            c->transport.req = &c->secure->secured;
        }
        ConnectionClose close{c, &subscribers};

        co_await connection_loop(*c, database, cache, config, subscribers, tasks);
        c->closing = true;
        co_await coroutine::wait(c->requests_changed, [c] { return c->requests == 0; });
    }
}
