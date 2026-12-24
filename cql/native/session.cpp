module;
#include <coroutine>

module cql.native.session;

import plexdb.base;
import plexdb.os;
import plexdb.coroutine;

import cql.native.encode;
import cql.native.framing;
import cql.native.protocol;

namespace cql::native {
    bool is_session_message(U8 op) {
        return op == op_codes::OPTIONS || op == op_codes::STARTUP || op == op_codes::AUTH_RESPONSE || op == op_codes::REGISTER;
    }

    bool runs_concurrently(const Session& session, U8 op) {
        return session.started && session.authenticated && !is_session_message(op);
    }

    coroutine::Task<bool> admit(Connection& c, const Session& session, S16 stream, U8 op) {
        if (!session.started && op != op_codes::OPTIONS && op != op_codes::STARTUP) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Unexpected message %s, expecting STARTUP or OPTIONS", (const char*)op_codes_to_str(op))));
            co_return false;
        }
        if (session.started && !session.authenticated && op != op_codes::AUTH_RESPONSE && op != op_codes::OPTIONS) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Unexpected message %s, expecting SASL response", (const char*)op_codes_to_str(op))));
            co_return false;
        }
        co_return true;
    }

    static void append_supported(Frame& f) {
        String8 cql_versions[]      = {"3.4.7"};
        String8 compressions[]      = {"lz4"};
        String8 protocol_versions[] = {"3/v3", "4/v4", "5/v5"};
        append_be_u16(f, 3);
        append_cql_string(f, "CQL_VERSION");
        append_string_list(f, cql_versions, 1);
        append_cql_string(f, "COMPRESSION");
        append_string_list(f, compressions, 1);
        append_cql_string(f, "PROTOCOL_VERSIONS");
        append_string_list(f, protocol_versions, 3);
    }

    static coroutine::Task<> handle_options(Connection& c, S16 stream) {
        Frame frame{.body = {}, .conn = &c, .op = op_codes::SUPPORTED, .stream = stream};
        append_supported(frame);
        co_await send_frame(frame);
    }

    static coroutine::Task<> handle_startup(Connection& c, Session& session, bool authentication, S16 stream, Reader& r) {
        if (session.started) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "STARTUP sent after the connection was already started");
            co_return;
        }
        bool    want_lz4 = false;
        String8 bad_compression{};
        String8 bad_cql_version{};
        U16     n = read_u16(r);
        for (U16 i = 0; i < n && reader_ok(r); i++) {
            String8 key = read_string(r);
            String8 val = read_string(r);
            if (key == "COMPRESSION") {
                if (val == "lz4") {
                    want_lz4 = true;
                } else if (val.length > 0) {
                    bad_compression = val;
                }
            } else if (key == "CQL_VERSION") {
                if (val.length < 2 || val.data[0] != '3' || val.data[1] != '.') {
                    bad_cql_version = val;
                }
            }
            // @note DRIVER_NAME, DRIVER_VERSION, NO_COMPACT, THROW_ON_OVERLOAD are accepted and ignored
        }
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return;
        }
        if (bad_compression.length) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Unknown compression algorithm: %s", (const char*)AutoString8(bad_compression).c_str)));
            co_return;
        }
        if (bad_cql_version.length) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Unsupported CQL_VERSION %s; supported versions are 3.x", (const char*)AutoString8(bad_cql_version).c_str)));
            co_return;
        }

        session.started       = true;
        session.authenticated = !authentication;
        c.compressed          = want_lz4;

        if (session.authenticated) {
            Frame frame{.body = {}, .conn = &c, .op = op_codes::READY, .stream = stream};
            co_await send_frame(frame);
        } else {
            Frame frame{.body = {}, .conn = &c, .op = op_codes::AUTHENTICATE, .stream = stream};
            append_cql_string(frame, "org.apache.cassandra.auth.PasswordAuthenticator");
            co_await send_frame(frame);
        }
        // @note v5 switches to outer framing right after the STARTUP response
        c.framed = c.version >= 5;
    }

    static coroutine::Task<> handle_auth_response(Connection& c, Session& session, engine::Database& database, S16 stream, Reader& r) {
        if (session.authenticated) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Unexpected AUTH_RESPONSE: the connection is already authenticated");
            co_return;
        }
        const U8* token = nullptr;
        S32       len   = read_bytes(r, token);
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return;
        }
        Optional<SaslPlain> plain = len >= 0 ? parse_sasl_plain(TArrayView<const U8>{token, U64(len)}) : Optional<SaslPlain>{};
        if (!plain) {
            co_await send_error(c, stream, error_codes::BAD_CREDENTIALS, "Malformed SASL PLAIN authentication token");
            co_return;
        }
        if (!co_await engine::authenticate(database, plain->username, plain->password)) {
            co_await send_error(c, stream, error_codes::BAD_CREDENTIALS, String8(fmt("Provided username %s and/or password are incorrect", (const char*)AutoString8(plain->username).c_str)));
            co_return;
        }
        session.authenticated = true;
        session.user          = AutoString8(plain->username);
        Frame frame{.body = {}, .conn = &c, .op = op_codes::AUTH_SUCCESS, .stream = stream};
        append_be_s32(frame, -1);
        co_await send_frame(frame);
    }

    static coroutine::Task<> handle_register(Connection& c, Session& session, S16 stream, Reader& r) {
        U16 n      = read_u16(r);
        U8  events = 0;
        for (U16 i = 0; i < n && reader_ok(r); i++) {
            String8 type = read_string(r);
            if (!reader_ok(r)) {
                break;
            }
            if (type == "TOPOLOGY_CHANGE") {
                events |= event_types::TOPOLOGY_CHANGE;
            } else if (type == "STATUS_CHANGE") {
                events |= event_types::STATUS_CHANGE;
            } else if (type == "SCHEMA_CHANGE") {
                events |= event_types::SCHEMA_CHANGE;
            } else {
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Invalid value '%s' for Event.Type", (const char*)AutoString8(type).c_str)));
                co_return;
            }
        }
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return;
        }
        // @note single node: TOPOLOGY_CHANGE and STATUS_CHANGE are accepted but never fire
        session.events |= events;
        Frame frame{.body = {}, .conn = &c, .op = op_codes::READY, .stream = stream};
        co_await send_frame(frame);
    }

    coroutine::Task<> handle_session_message(
        Connection& c, Session& session, engine::Database& database, bool authentication, S16 stream, U8 op, Reader& r
    ) {
        switch (op) {
            case op_codes::OPTIONS:
                co_await handle_options(c, stream);
                break;
            case op_codes::STARTUP:
                co_await handle_startup(c, session, authentication, stream, r);
                break;
            case op_codes::AUTH_RESPONSE:
                co_await handle_auth_response(c, session, database, stream, r);
                break;
            case op_codes::REGISTER:
                co_await handle_register(c, session, stream, r);
                break;
            default:
                assert_true(false, "not a session message");
        }
    }
}
