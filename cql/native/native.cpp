module;
#include <coroutine>
#include <new>
#include <plexdb/support/tracy/tracy.hpp>

module cql.native;

import plexdb.base;
import plexdb.os;
import plexdb.os.uring;
import plexdb.aio;
import plexdb.dynamic.containers;
import plexdb.btree;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.coroutine;
import plexdb.tcp;
import plexdb.pager;

import cql.crc;
import cql.parsers;
import cql.column_types;
import cql.engine;
import cql.engine.types;
import cql.engine.column_value;
import cql.engine.statements;
import cql.engine.evaluator;
import cql.engine.io;
import cql.native.wire;
import cql.log;
import cql.lz4;

import xxhash;

using namespace cql::column_types;

namespace cql::native {
    // ========================================================================
    // connection state lifetime
    // ========================================================================
    static ConnectionState* retain(ConnectionState* c) {
        c->refs++;
        return c;
    }

    static void release(ConnectionState* c) {
        assert_true(c->refs > 0, "connection state released more times than retained");
        if (--c->refs == 0) {
            c->~ConnectionState();
            os::deallocate(c);
        }
    }

    // ========================================================================
    // events
    // ========================================================================
    // Holds the connections an event goes to: one that closes while an earlier send is
    // suspended stays valid and is skipped.
    struct RetainedSubscribers {
        DynamicArray<ConnectionState*> list;

        explicit RetainedSubscribers(const SchemaChangeSubscribers& subscribers) {
            for (ConnectionState* c : subscribers) {
                push_back(list, retain(c));
            }
        }
        RetainedSubscribers(const RetainedSubscribers&)            = delete;
        RetainedSubscribers& operator=(const RetainedSubscribers&) = delete;
        ~RetainedSubscribers() {
            for (ConnectionState* c : list) {
                release(c);
            }
        }
    };

    static coroutine::Task<> broadcast_schema_change(const SchemaChangeSubscribers& subscribers, const engine::ExecutionResult& result) {
        RetainedSubscribers targets{subscribers};
        for (ConnectionState* target : targets.list) {
            if (target->write_failed) {
                continue;
            }
            Frame frame{.body = {}, .conn = target, .op = op_codes::EVENT, .stream = -1};
            append_cql_string(frame, "SCHEMA_CHANGE");
            append_schema_change_body(frame, result);
            co_await send_frame(frame);
        }
    }

    static void unsubscribe(SchemaChangeSubscribers& subscribers, ConnectionState* c) {
        for (U64 i = 0; i < subscribers.length; i++) {
            if (subscribers[i] == c) {
                subscribers[i] = subscribers[subscribers.length - 1];
                pop_back(subscribers);
                return;
            }
        }
    }

    // ========================================================================
    // results
    // ========================================================================
    static coroutine::Task<> send_execution_result(ConnectionState& c, const SchemaChangeSubscribers& subscribers, S16 stream, engine::ExecutionResult& result) {
        if (result.status != engine::ExecutionStatus::Success) {
            Frame   frame{.body = {}, .conn = &c, .op = op_codes::ERROR, .stream = stream};
            String8 msg = result.message.length ? result.message : engine::to_str(result.status);
            append_error_body(frame, result.status, msg, String8(result.keyspace), String8(result.table));
            co_await send_frame(frame);
            co_return;
        }

        switch (result.kind) {
            case engine::ResultKind::Void: {
                Frame frame{.body = {}, .conn = &c, .op = op_codes::RESULT, .stream = stream};
                append_result_void(frame);
                co_await send_frame(frame);
            } break;
            case engine::ResultKind::SchemaChange: {
                Frame frame{.body = {}, .conn = &c, .op = op_codes::RESULT, .stream = stream};
                append_be_s32(frame, result_codes::SCHEMA_CHANGE);
                append_schema_change_body(frame, result);
                co_await send_frame(frame);
                co_await broadcast_schema_change(subscribers, result);
            } break;
            case engine::ResultKind::UseKeyspace: {
                Frame frame{.body = {}, .conn = &c, .op = op_codes::RESULT, .stream = stream};
                append_result_set_keyspace(frame, result.keyspace);
                co_await send_frame(frame);
            } break;
            case engine::ResultKind::Rows: {
                auto ks = schema::read_keyspace(result.schema.version->schema, result.keyspace).value;
                assert_true(ks != nullptr, "keyspace not found for rows result");
                auto tbl = schema::read_table(*ks, result.table).value;
                assert_true(tbl != nullptr, "table not found for rows result");
                Frame frame{.body = {}, .conn = &c, .op = op_codes::RESULT, .stream = stream};
                S32   row_count = 0;
                {
                    ZoneScopedN("select::iterate_rows (tx held)");
                    row_count = co_await append_result_rows(frame, result, tbl);
                }
                if (result.deferred_tx.started_transaction) {
                    co_await pager::commit(result.deferred_tx);
                }
                co_await send_frame(frame);
                cql::log::db_response_returned_rows(row_count);
            } break;
            case engine::ResultKind::VirtualRows: {
                assert_true(result.virtual_rows.has_value(), "virtual rows missing");
                Frame frame{.body = {}, .conn = &c, .op = op_codes::RESULT, .stream = stream};
                append_result_virtual_rows(frame, *result.virtual_rows);
                co_await send_frame(frame);
                cql::log::db_response_returned_rows(result.virtual_rows->rows.length);
            } break;
        }
    }

    // Replaces the connection's keyspace. In-flight requests may hold views of the old one, so
    // it is kept until the connection has no requests in flight.
    static void set_keyspace(ConnectionState& c, AutoString8 keyspace) {
        if (c.in_flight > 0) {
            push_back(c.retired_keyspaces, move(c.keyspace));
        }
        c.keyspace = move(keyspace);
    }

    // Executes with `keyspace` as the statement's current keyspace; a successful USE updates
    // the connection's keyspace.
    static coroutine::Task<engine::ExecutionResult> execute_in_keyspace(ConnectionState& c, engine::ShardStorage& shard, engine::Catalog& catalog, Statement& stmt, DynamicArray<Term>&& values, String8 keyspace) {
        AutoString8 ks{keyspace};
        ZoneScopedN("engine::execute");
        auto result = co_await engine::execute(shard, catalog, stmt, move(values), ks);
        if (result.status == engine::ExecutionStatus::Success && result.kind == engine::ResultKind::UseKeyspace) {
            set_keyspace(c, move(ks));
        }
        co_return result;
    }

    static U64 prepared_id_from_bytes(TArrayView<const U8> id) {
        if (id.length != 8) {
            return 0;
        }
        U64 v = 0;
        for (U64 i = 0; i < 8; i++) {
            v = (v << 8) | U64(id.ptr[i]);
        }
        return v;
    }

    // ========================================================================
    // message handlers
    // ========================================================================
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

    static coroutine::Task<> handle_startup(ConnectionState& c, const ServerConfig& config, S16 stream, Reader& r) {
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

        c.started       = true;
        c.compressed    = want_lz4;
        c.authenticated = config.credentials.length == 0;

        if (c.authenticated) {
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

    static coroutine::Task<> handle_auth_response(ConnectionState& c, const ServerConfig& config, S16 stream, Reader& r) {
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
        String8 username      = plain->username;
        bool    authenticated = authenticate(TArrayView<const AuthCredential>{config.credentials.ptr, config.credentials.length}, username, plain->password);
        if (!authenticated) {
            co_await send_error(c, stream, error_codes::BAD_CREDENTIALS, String8(fmt("Provided username %s and/or password are incorrect", (const char*)AutoString8(username).c_str)));
            co_return;
        }
        c.authenticated = true;
        Frame frame{.body = {}, .conn = &c, .op = op_codes::AUTH_SUCCESS, .stream = stream};
        append_be_s32(frame, -1);
        co_await send_frame(frame);
    }

    static coroutine::Task<> handle_register(ConnectionState& c, SchemaChangeSubscribers& subscribers, S16 stream, Reader& r) {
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
        if ((events & event_types::SCHEMA_CHANGE) && !(c.events & event_types::SCHEMA_CHANGE)) {
            push_back(subscribers, &c);
        }
        c.events |= events;
        Frame frame{.body = {}, .conn = &c, .op = op_codes::READY, .stream = stream};
        co_await send_frame(frame);
    }

    // Drivers attach a client-generated "now" to every request by default. Writes are applied
    // in arrival order (see engine USING TIMESTAMP handling), which matches such a timestamp up
    // to clock skew, so it is accepted and otherwise unused; a timestamp far from the server
    // clock was set deliberately and cannot be honoured.
    // @todo honour client timestamps once writes reconcile by timestamp
    constexpr S64        CLIENT_TIMESTAMP_TOLERANCE_US = 5_s64 * 60 * 1000 * 1000;
    static const String8 CLIENT_TIMESTAMP_ERROR        = "Client-supplied write timestamps more than 5 minutes from server time are not supported: writes are ordered by arrival";

    static bool client_timestamp_acceptable(const Optional<S64>& timestamp_us) {
        if (!timestamp_us) {
            return true;
        }
        S64 now = S64(os::unix_us_now());
        return *timestamp_us >= now - CLIENT_TIMESTAMP_TOLERANCE_US && *timestamp_us <= now + CLIENT_TIMESTAMP_TOLERANCE_US;
    }

    // Executes a statement whose bind values are still raw; the bind specs depend on the keyspace.
    static coroutine::Task<> run_statement(ConnectionState& c, engine::ShardStorage& shard, engine::Catalog& catalog, const SchemaChangeSubscribers& subscribers, S16 stream, Statement& stmt, Reader& r, const RawQueryParameters& raw, String8 keyspace, const DynamicArray<engine::BindVariableSpec>& specs) {
        DynamicArray<Term> values = decode_bound_values(r, raw, specs, c.version);
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return;
        }
        auto result = co_await execute_in_keyspace(c, shard, catalog, stmt, move(values), keyspace);
        co_await send_execution_result(c, subscribers, stream, result);
    }

    static coroutine::Task<> handle_query(ConnectionState& c, engine::ShardStorage& shard, engine::Catalog& catalog, const SchemaChangeSubscribers& subscribers, S16 stream, Reader& r) {
        String8 query = read_long_string(r);
        auto    raw   = read_raw_query_parameters(r, c.version);
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return;
        }
        if (raw.params.has_paging) {
            co_await send_status_error(c, stream, engine::ExecutionStatus::Invalid, "Paging state is not supported: this server never returns one");
            co_return;
        }
        if (!client_timestamp_acceptable(raw.params.timestamp)) {
            co_await send_status_error(c, stream, engine::ExecutionStatus::Invalid, CLIENT_TIMESTAMP_ERROR);
            co_return;
        }

        auto pr = parsers::parse(query);
        if (!pr.statement) {
            String8 msg = pr.err.length ? String8(pr.err) : String8("Failed to parse CQL");
            co_await send_status_error(c, stream, engine::ExecutionStatus::SyntaxError, msg);
            co_return;
        }

        String8           keyspace = raw.params.keyspace ? *raw.params.keyspace : String8(c.keyspace);
        engine::SchemaPin schema   = engine::pin(catalog.schemas);
        auto              binds    = engine::collect_bind_variables(schema.version->schema, *pr.statement, keyspace);
        if (binds.error.length > 0) {
            co_await send_status_error(c, stream, engine::ExecutionStatus::Invalid, String8(binds.error));
            co_return;
        }
        co_await run_statement(c, shard, catalog, subscribers, stream, *pr.statement, r, raw, keyspace, binds.specs);
    }

    static coroutine::Task<> handle_prepare(ConnectionState& c, engine::Catalog& catalog, S16 stream, Reader& r) {
        String8 query    = read_long_string(r);
        String8 keyspace = String8(c.keyspace);
        if (c.version >= 5) {
            U32 prepare_flags = U32(read_s32(r));
            if (prepare_flags & 0x01u) {
                keyspace = read_string(r);
            }
        }
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return;
        }

        auto result = engine::prepare(catalog, query, keyspace);
        if (result.status != engine::ExecutionStatus::Success) {
            String8 msg = result.message.length ? result.message : engine::to_str(result.status);
            co_await send_status_error(c, stream, result.status, msg);
            co_return;
        }

        Frame frame{.body = {}, .conn = &c, .op = op_codes::RESULT, .stream = stream};
        append_result_prepared(frame, result.id, *result.entry);
        co_await send_frame(frame);
    }

    static coroutine::Task<> handle_execute(ConnectionState& c, engine::ShardStorage& shard, engine::Catalog& catalog, const SchemaChangeSubscribers& subscribers, S16 stream, Reader& r) {
        TArrayView<const U8> id = read_short_bytes(r);
        if (c.version >= 5) {
            (void)read_short_bytes(r); // result_metadata_id
        }
        auto raw = read_raw_query_parameters(r, c.version);
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return;
        }
        if (raw.params.has_paging) {
            co_await send_status_error(c, stream, engine::ExecutionStatus::Invalid, "Paging state is not supported: this server never returns one");
            co_return;
        }
        if (!client_timestamp_acceptable(raw.params.timestamp)) {
            co_await send_status_error(c, stream, engine::ExecutionStatus::Invalid, CLIENT_TIMESTAMP_ERROR);
            co_return;
        }

        U64   prepared_id = prepared_id_from_bytes(id);
        auto* entry       = engine::try_get_prepared(catalog, prepared_id);
        if (entry == nullptr) {
            Frame frame{.body = {}, .conn = &c, .op = op_codes::ERROR, .stream = stream};
            append_unprepared_error(frame, id.ptr, U16(id.length));
            co_await send_frame(frame);
            co_return;
        }

        DynamicArray<Term> values = decode_bound_values(r, raw, entry->bind_variables, c.version);
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return;
        }
        AutoString8 keyspace{String8(c.keyspace)};
        ZoneScopedN("engine::execute(prepared)");
        auto result = co_await engine::execute(shard, catalog, prepared_id, move(values), keyspace);
        if (result.status == engine::ExecutionStatus::Success && result.kind == engine::ResultKind::UseKeyspace) {
            set_keyspace(c, move(keyspace));
        }
        co_await send_execution_result(c, subscribers, stream, result);
    }

    static coroutine::Task<> handle_batch(ConnectionState& c, engine::ShardStorage& shard, engine::Catalog& catalog, const SchemaChangeSubscribers& subscribers, S16 stream, Reader& r) {
        struct RawChild {
            U8                     kind = 0;
            String8                query;
            TArrayView<const U8>   id{};
            DynamicArray<RawValue> values;
        };

        U8 batch_type = read_u8(r);
        if (reader_ok(r) && batch_type > 2) {
            reader_fail_protocol(r, "Invalid BATCH type");
        }
        U16                    n = read_u16(r);
        DynamicArray<RawChild> children;
        for (U16 i = 0; i < n && reader_ok(r); i++) {
            RawChild child{};
            child.kind = read_u8(r);
            if (child.kind == 0) {
                child.query = read_long_string(r);
            } else if (child.kind == 1) {
                child.id = read_short_bytes(r);
            } else if (reader_ok(r)) {
                reader_fail_protocol(r, "Invalid BATCH child kind");
            }
            U16 n_values = read_u16(r);
            for (U16 vi = 0; vi < n_values && reader_ok(r); vi++) {
                push_back(child.values, RawValue{.name = {}, .at = r.p});
                skip_value(r);
            }
            push_back(children, move(child));
        }
        (void)read_u16(r); // consistency
        U32 flags = c.version >= 5 ? U32(read_s32(r)) : U32(read_u8(r));
        if (reader_ok(r) && (flags & query_flags::NAMES_FOR_VALUES)) {
            reader_fail_protocol(r, "Named values are not supported in BATCH");
        }
        if (flags & query_flags::SERIAL_CONSISTENCY) {
            (void)read_u16(r);
        }
        Optional<S64> batch_timestamp = {};
        if (flags & query_flags::DEFAULT_TIMESTAMP) {
            batch_timestamp = read_s64(r);
        }
        String8 keyspace = String8(c.keyspace);
        if (c.version >= 5) {
            if (flags & query_flags::KEYSPACE) {
                keyspace = read_string(r);
            }
            if (flags & query_flags::NOW_IN_SECONDS) {
                (void)read_s32(r);
            }
        }
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return;
        }
        if (!client_timestamp_acceptable(batch_timestamp)) {
            co_await send_status_error(c, stream, engine::ExecutionStatus::Invalid, CLIENT_TIMESTAMP_ERROR);
            co_return;
        }

        engine::SchemaPin schema = engine::pin(catalog.schemas);
        Batch             batch{};
        batch.kind = batch_type == 0 ? Batch::Kind::LOGGED
                   : batch_type == 1 ? Batch::Kind::UNLOGGED
                                     : Batch::Kind::COUNTER;

        for (RawChild& child : children) {
            Optional<Statement>                    stmt;
            DynamicArray<engine::BindVariableSpec> specs;
            if (child.kind == 0) {
                auto parsed = parsers::parse(child.query);
                if (!parsed.statement) {
                    String8 msg = parsed.err.length ? String8(parsed.err) : String8("Failed to parse CQL in BATCH child");
                    co_await send_status_error(c, stream, engine::ExecutionStatus::SyntaxError, msg);
                    co_return;
                }
                auto binds = engine::collect_bind_variables(schema.version->schema, *parsed.statement, keyspace);
                if (binds.error.length > 0) {
                    co_await send_status_error(c, stream, engine::ExecutionStatus::Invalid, String8(binds.error));
                    co_return;
                }
                specs = move(binds.specs);
                engine::qualify_statement(*parsed.statement, keyspace);
                stmt = move(*parsed.statement);
            } else {
                auto* entry = engine::try_get_prepared(catalog, prepared_id_from_bytes(child.id));
                if (entry == nullptr) {
                    Frame frame{.body = {}, .conn = &c, .op = op_codes::ERROR, .stream = stream};
                    append_unprepared_error(frame, child.id.ptr, U16(child.id.length));
                    co_await send_frame(frame);
                    co_return;
                }
                auto parsed = parsers::parse(String8(entry->query_string));
                if (!parsed.statement) {
                    co_await send_status_error(c, stream, engine::ExecutionStatus::ServerError, "Failed to re-parse prepared BATCH child");
                    co_return;
                }
                specs = entry->bind_variables;
                engine::qualify_statement(*parsed.statement, String8(entry->prepare_keyspace));
                stmt = move(*parsed.statement);
            }

            RawQueryParameters raw{};
            raw.has_values            = true;
            raw.raw_values            = move(child.values);
            DynamicArray<Term> values = decode_bound_values(r, raw, specs, c.version);
            if (!reader_ok(r)) {
                co_await send_reader_error(c, stream, r);
                co_return;
            }
            if (AutoString8 bind_error = engine::bind_values_to_statement(*stmt, values); bind_error.length > 0) {
                co_await send_status_error(c, stream, engine::ExecutionStatus::Invalid, String8(bind_error));
                co_return;
            }

            Batch::ModificationStatement mod;
            bool                         is_mutation = visit(stmt->value, [&](auto& s) -> bool {
                using ST = RemoveCVRef<decltype(s)>;
                if constexpr (SameAs<ST, Insert> || SameAs<ST, Update> || SameAs<ST, Delete>) {
                    mod.value = move(s);
                    return true;
                } else {
                    return false;
                }
            });
            if (!is_mutation) {
                co_await send_status_error(c, stream, engine::ExecutionStatus::Invalid, "BATCH children must be INSERT, UPDATE, or DELETE");
                co_return;
            }
            push_back(batch.statements, move(mod));
        }

        Statement stmt;
        stmt.value  = move(batch);
        auto result = co_await execute_in_keyspace(c, shard, catalog, stmt, DynamicArray<Term>{}, keyspace);
        co_await send_execution_result(c, subscribers, stream, result);
    }

    // ========================================================================
    // envelope dispatch
    // ========================================================================
    // Returns false when the connection must be closed.
    static coroutine::Task<bool> handle_envelope(ConnectionState& c, engine::ShardStorage& shard, engine::Catalog& catalog, const ServerConfig& config, SchemaChangeSubscribers& subscribers, const U8* header, const U8* body, U64 body_len) {
        ZoneScopedN("handle_envelope");
        const U8  version = header[0] & 0x7Fu;
        const U8  flags   = header[1];
        const S16 stream  = read_be_s16(header + 2);
        const U8  op      = header[4];
        S64       t0      = os::monotonic_us();

        log::native_info(fmt("RX frame: op=%02x(%s) version=%d stream=%d body_len=%llu", op, (const char*)op_codes_to_str(op), (int)version, (int)stream, (unsigned long long)body_len));

        if (header[0] & 0x80u) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Received a response envelope; expected a request");
            co_return false;
        }

        if (!c.started) {
            if (version < MIN_PROTOCOL_VERSION || version > MAX_PROTOCOL_VERSION) {
                c.version = 4;
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Invalid or unsupported protocol version (%d); supported versions are (3/v3, 4/v4, 5/v5)", (int)version)));
                co_return false;
            }
            c.version = version;
            if (flags & envelope_flags::COMPRESSION) {
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Compression is not negotiated before STARTUP");
                co_return false;
            }
        } else if (version != c.version) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Invalid message version. Got %d but previous messages on this connection had version %d", (int)version, (int)c.version)));
            co_return false;
        }

        DynamicArray<U8> decompressed{};
        if (flags & envelope_flags::COMPRESSION) {
            if (c.version >= 5 || !c.compressed) {
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Envelope compression flag set but compression is not in use for this envelope format");
                co_return false;
            }
            // v3/v4 lz4 body: [int] uncompressed length, then an LZ4 block
            if (body_len < 4) {
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Truncated compressed envelope body");
                co_return false;
            }
            S32 uncompressed = read_be_s32(body);
            if (uncompressed < 0 || U64(uncompressed) > MAX_ENVELOPE_BODY_BYTE_COUNT) {
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Invalid uncompressed envelope length");
                co_return false;
            }
            resize(decompressed, U64(uncompressed));
            S32 got = uncompressed == 0 ? 0 : lz4::decompress(body + 4, decompressed.ptr, S32(body_len - 4), uncompressed);
            if (got != uncompressed) {
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "LZ4 decompression of the envelope body failed");
                co_return false;
            }
            body     = decompressed.ptr;
            body_len = decompressed.length;
        }

        Reader r{.p = body, .end = body + body_len};
        if ((flags & envelope_flags::CUSTOM_PAYLOAD) && c.version >= 4) {
            skip_bytes_map(r);
        }

        if (!c.started && op != op_codes::OPTIONS && op != op_codes::STARTUP) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Unexpected message %s, expecting STARTUP or OPTIONS", (const char*)op_codes_to_str(op))));
            co_return true;
        }
        if (c.started && !c.authenticated && op != op_codes::AUTH_RESPONSE && op != op_codes::OPTIONS) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Unexpected message %s, expecting SASL response", (const char*)op_codes_to_str(op))));
            co_return true;
        }

        switch (op) {
            case op_codes::OPTIONS: {
                Frame frame{.body = {}, .conn = &c, .op = op_codes::SUPPORTED, .stream = stream};
                append_supported(frame);
                co_await send_frame(frame);
            } break;
            case op_codes::STARTUP: {
                if (c.started) {
                    co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "STARTUP sent after the connection was already started");
                    break;
                }
                co_await handle_startup(c, config, stream, r);
            } break;
            case op_codes::AUTH_RESPONSE: {
                if (c.authenticated) {
                    co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, "Unexpected AUTH_RESPONSE: the connection is already authenticated");
                    break;
                }
                co_await handle_auth_response(c, config, stream, r);
            } break;
            case op_codes::REGISTER:
                co_await handle_register(c, subscribers, stream, r);
                break;
            case op_codes::QUERY:
                co_await handle_query(c, shard, catalog, subscribers, stream, r);
                cql::log::db_operation_duration(os::monotonic_us() - t0);
                break;
            case op_codes::PREPARE:
                co_await handle_prepare(c, catalog, stream, r);
                cql::log::db_operation_duration(os::monotonic_us() - t0);
                break;
            case op_codes::EXECUTE:
                co_await handle_execute(c, shard, catalog, subscribers, stream, r);
                cql::log::db_operation_duration(os::monotonic_us() - t0);
                break;
            case op_codes::BATCH:
                co_await handle_batch(c, shard, catalog, subscribers, stream, r);
                cql::log::db_operation_duration(os::monotonic_us() - t0);
                break;
            default:
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Unknown or unexpected opcode 0x%02x", (unsigned)op)));
                break;
        }
        co_return !c.write_failed;
    }

    // ========================================================================
    // request concurrency
    //   Responses carry their request's stream id and may be sent in any order, and the protocol
    //   orders nothing between requests in flight together: a client that needs B to see A waits
    //   for A's response. So once a connection is ready its requests run concurrently, except the
    //   ones that change connection state (handshake, REGISTER), which wait for the others.
    // ========================================================================
    static coroutine::Task<> wait_on(Deque<std::coroutine_handle<>>& waiters) {
        Deque<std::coroutine_handle<>>::Node node{};
        co_await coroutine::Awaitable{
            [w = &waiters, n = &node](std::coroutine_handle<> h) { n->value = h; push_back(*w, n); },
            []() {},
            [w = &waiters, n = &node]() {
                remove(*w, n);
            }
        };
    }

    static void wake_all(Deque<std::coroutine_handle<>>& waiters) {
        while (waiters.length > 0) {
            auto h = *front(waiters);
            pop_front(waiters);
            h.resume();
        }
    }

    // One request's hold on its connection: keeps the state alive and counts it as in flight.
    struct RequestHold {
        ConnectionState* c;
        bool             finished = false;

        explicit RequestHold(ConnectionState* in)
            : c(retain(in)) {
        }
        RequestHold(const RequestHold&)            = delete;
        RequestHold& operator=(const RequestHold&) = delete;
        ~RequestHold() {
            if (!finished) {
                c->in_flight--;
            }
            release(c);
        }

        // @note the last access to connection memory: waking may tear the connection down
        void finish() {
            finished = true;
            c->in_flight--;
            if (c->in_flight == 0) {
                clear(c->retired_keyspaces);
            }
            wake_all(c->request_waiters);
        }
    };

    // @note the shared state is owned by native::run and outlives every request task
    static coroutine::Task<void, coroutine::Start::Eager> run_request(ConnectionState* c, engine::ShardStorage& shard, engine::Catalog& catalog, const ServerConfig& config, SchemaChangeSubscribers& subscribers, DynamicArray<U8> envelope) {
        RequestHold hold{c};
        bool        keep = co_await handle_envelope(*c, shard, catalog, config, subscribers, envelope.ptr, envelope.ptr + V4_FRAME_HEADER_BYTE_COUNT, envelope.length - V4_FRAME_HEADER_BYTE_COUNT);
        c->closing |= !keep;
        hold.finish();
    }

    static void reap_requests(RequestTasks& requests) {
        for (U64 i = 0; i < requests.length;) {
            if (requests[i].done()) {
                if (i + 1 < requests.length) {
                    requests[i] = move(requests[requests.length - 1]);
                }
                pop_back(requests);
            } else {
                i++;
            }
        }
    }

    static bool runs_alone(const ConnectionState& c, U8 op) {
        bool ready = c.started && c.authenticated;
        return !ready || op == op_codes::STARTUP || op == op_codes::AUTH_RESPONSE || op == op_codes::REGISTER;
    }

    // Runs one complete envelope: inline after draining for connection-state requests, otherwise
    // as a concurrent request. Returns false once the connection must close.
    static coroutine::Task<bool> dispatch_envelope(ConnectionState& c, engine::ShardStorage& shard, engine::Catalog& catalog, const ServerConfig& config, SchemaChangeSubscribers& subscribers, RequestTasks& requests, const U8* envelope, U64 size) {
        if (runs_alone(c, envelope[4])) {
            while (c.in_flight > 0) {
                co_await wait_on(c.request_waiters);
            }
            if (c.closing) {
                co_return false;
            }
            co_return co_await handle_envelope(c, shard, catalog, config, subscribers, envelope, envelope + V4_FRAME_HEADER_BYTE_COUNT, size - V4_FRAME_HEADER_BYTE_COUNT);
        }

        U64 limit = max(config.max_in_flight_per_connection, U64(1));
        while (c.in_flight >= limit) {
            co_await wait_on(c.request_waiters);
        }
        if (c.closing || c.write_failed) {
            co_return false;
        }

        // @note an owned copy: v5 frames and large envelopes reuse the loop's buffers
        DynamicArray<U8> copy{};
        resize(copy, size);
        os::memory_copy(copy.ptr, envelope, size);
        c.in_flight++;
        reap_requests(requests);
        push_back(requests, run_request(&c, shard, catalog, config, subscribers, move(copy)));
        co_return !c.closing;
    }

    static coroutine::Task<> connection_loop(ConnectionState& c, engine::ShardStorage& shard, engine::Catalog& catalog, const ServerConfig& config, SchemaChangeSubscribers& subscribers, RequestTasks& requests) {
        DynamicArray<U8> buf{};
        DynamicArray<U8> payload{};
        DynamicArray<U8> large{}; // a v5 envelope spread over non-self-contained frames

        while (!c.write_failed) {
            if (!c.framed) {
                if (!co_await fill_to(c, buf, 1)) {
                    co_return;
                }
                // @note v1/v2 headers are 8 bytes; answer before trying to parse a v3+ header
                if (!c.started && (buf[0] & 0x7Fu) < MIN_PROTOCOL_VERSION) {
                    c.version = 4;
                    co_await send_error(c, 0, error_codes::PROTOCOL_ERROR, String8(fmt("Invalid or unsupported protocol version (%d); supported versions are (3/v3, 4/v4, 5/v5)", (int)(buf[0] & 0x7Fu))));
                    co_return;
                }
                if (!co_await fill_to(c, buf, V4_FRAME_HEADER_BYTE_COUNT)) {
                    co_return;
                }
                U64 size = envelope_size(buf.ptr);
                if (size == 0) {
                    co_await send_error(c, read_be_s16(buf.ptr + 2), error_codes::PROTOCOL_ERROR, "Invalid envelope body length");
                    co_return;
                }
                if (!co_await fill_to(c, buf, size)) {
                    co_return;
                }
                DynamicArray<U8> env{};
                resize(env, size);
                os::memory_copy(env.ptr, buf.ptr, size);
                consume_front(buf, size);
                if (!co_await dispatch_envelope(c, shard, catalog, config, subscribers, requests, env.ptr, size)) {
                    co_return;
                }
                continue;
            }

            payload.length      = 0;
            bool self_contained = false;
            if (!co_await read_v5_frame(c, buf, payload, self_contained)) {
                co_return;
            }

            if (self_contained) {
                if (large.length > 0) {
                    co_await send_error(c, 0, error_codes::PROTOCOL_ERROR, "Self-contained frame received while a large envelope was incomplete");
                    co_return;
                }
                const U8* p   = payload.ptr;
                const U8* end = payload.ptr + payload.length;
                while (p < end) {
                    if (U64(end - p) < V4_FRAME_HEADER_BYTE_COUNT) {
                        co_await send_error(c, 0, error_codes::PROTOCOL_ERROR, "Truncated envelope in self-contained frame");
                        co_return;
                    }
                    U64 size = envelope_size(p);
                    if (size == 0 || U64(end - p) < size) {
                        co_await send_error(c, read_be_s16(p + 2), error_codes::PROTOCOL_ERROR, "Envelope does not fit its self-contained frame");
                        co_return;
                    }
                    if (!co_await dispatch_envelope(c, shard, catalog, config, subscribers, requests, p, size)) {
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
                co_await send_error(c, 0, error_codes::PROTOCOL_ERROR, "Invalid large envelope framing");
                co_return;
            }
            if (large.length == size) {
                bool keep    = co_await dispatch_envelope(c, shard, catalog, config, subscribers, requests, large.ptr, size);
                large.length = 0;
                if (!keep) {
                    co_return;
                }
            }
        }
    }

    // The connection coroutine's hold on its state. Also runs when the tcp layer destroys the
    // coroutine early (socket error), so requests still in flight stop writing to the socket.
    struct ConnectionHold {
        ConnectionState*         c;
        SchemaChangeSubscribers* subscribers;

        ConnectionHold(ConnectionState* in, SchemaChangeSubscribers* in_subscribers)
            : c(retain(in))
            , subscribers(in_subscribers) {
        }
        ConnectionHold(const ConnectionHold&)            = delete;
        ConnectionHold& operator=(const ConnectionHold&) = delete;
        ~ConnectionHold() {
            unsubscribe(*subscribers, c);
            c->write_failed = true;
            c->closing      = true;
            release(c);
        }
    };

    coroutine::Task<void> handle_connection(engine::ShardStorage& shard, engine::Catalog& catalog, const ServerConfig& config, SchemaChangeSubscribers& subscribers, RequestTasks& requests, const tcp::Request& req) {
        auto* c = new (os::allocate_zero(sizeof(ConnectionState))) ConnectionState{};
        c->req  = &req;
        ConnectionHold hold{c, &subscribers};

        co_await connection_loop(*c, shard, catalog, config, subscribers, requests);
        c->closing = true;
        while (c->in_flight > 0) {
            co_await wait_on(c->request_waiters);
        }

        unsubscribe(subscribers, c);
        // @note waits out any event send another connection has in flight on this socket
        co_await lock(c->write_lock);
        unlock(c->write_lock);
    }
}
