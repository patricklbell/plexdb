module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.native.request;

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.coroutine;
import plexdb.dynamic.tagged_union;

import cql.engine;
import cql.language;
import cql.log;
import cql.native.encode;
import cql.native.framing;
import cql.native.protocol;
import cql.native.tracing;
import cql.prepared;

namespace cql::native {
    // A SELECT has already written its rows into `rows` while it executed.
    static coroutine::Task<> send_execution_result(Connection& c, S16 stream, const engine::ExecutionResult& result, RowsFrame& rows) {
        if (type_matches_tag<engine::Failure>(result)) {
            co_await send_failure(c, stream, get<engine::Failure>(result));
            co_return;
        }
        if (type_matches_tag<engine::Rows>(result)) {
            const auto& paging_state = get<engine::Rows>(result).paging_state;
            finish_rows(rows, {paging_state.ptr, paging_state.length});
            co_await send_frame(*rows.frame);
            cql::log::db_response_returned_rows(get<engine::Rows>(result).count);
            co_return;
        }

        Frame frame{.body = {}, .conn = &c, .op = op_codes::RESULT, .stream = stream, .tracing_id = rows.frame->tracing_id, .warnings = rows.frame->warnings};
        visit(result, [&frame]<typename T>(const T& r) {
            if constexpr (SameAs<T, engine::Done>) {
                append_result_void(frame);
            } else if constexpr (SameAs<T, engine::KeyspaceSet>) {
                append_result_set_keyspace(frame, String8(r.keyspace));
            } else if constexpr (SameAs<T, engine::SchemaChanged>) {
                append_be_s32(frame, result_codes::SCHEMA_CHANGE);
                append_schema_change_body(frame, r);
            } else {
                static_assert(SameAs<T, engine::Rows> || SameAs<T, engine::Failure>, "unhandled execution result");
            }
        });
        co_await send_frame(frame);
    }

    // the page a request asks for: a page size of zero or less asks for every row at once
    static engine::PageRequest page_request(const QueryParameters& params) {
        return {.size = params.page_size > 0 ? U64(params.page_size) : MAX_U64, .state = params.paging_state};
    }

    // what an EXECUTE says about the result metadata the client holds
    struct ClientMetadata {
        Optional<U64> id   = {}; // v5 only
        bool          skip = false;
    };

    static coroutine::Task<RequestOutcome> execute_and_respond(
        Connection& c, engine::Database& database, S16 stream, const Statement& stmt, String8 keyspace,
        Optional<String8> user, Optional<S64> timestamp_us, engine::PageRequest page, Tracing* trace,
        ClientMetadata metadata = {}
    ) {
        Frame     rows_frame{.body = {}, .conn = &c, .op = op_codes::RESULT, .stream = stream, .tracing_id = trace != nullptr ? &trace->session.id : nullptr};
        RowsFrame rows{.frame = &rows_frame, .client_metadata_id = metadata.id, .skip_metadata = metadata.skip};
        ZoneScopedN("engine::execute");
        if (trace != nullptr) {
            trace_event(*trace, "Executing statement");
        }
        engine::ExecutionResult result = co_await engine::execute(
            database, stmt, keyspace, rows_sink(rows),
            engine::RequestOptions{.timestamp_us = timestamp_us, .user = user, .page = page}
        );
        if (trace != nullptr) {
            trace_event(*trace, "Request complete");
            end_tracing(*trace);
            // @note recorded before the response, so a client that reads the trace once it has
            // the response finds it complete
            co_await engine::record_trace(database, trace->session);
        }
        co_await send_execution_result(c, stream, result, rows);

        RequestOutcome outcome{};
        if (type_matches_tag<engine::KeyspaceSet>(result)) {
            outcome.keyspace = move(get<engine::KeyspaceSet>(result).keyspace);
        }
        if (type_matches_tag<engine::SchemaChanged>(result)) {
            outcome.schema_change = move(get<engine::SchemaChanged>(result));
        }
        co_return outcome;
    }

    // Decodes the request's values for `parsed` and binds them. Returns false once a response has
    // been sent.
    static coroutine::Task<bool> decode_and_bind(
        Connection& c, S16 stream, Reader& r, const RawQueryParameters& raw, prepared::ParsedStatement& parsed,
        Tracing* trace
    ) {
        DynamicArray<Term> values = decode_bound_values(r, raw, parsed.bind_variables, c.version);
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return false;
        }
        if (trace != nullptr) {
            trace_bound_values(*trace, values);
        }
        if (auto failure = prepared::bind(parsed.statement, values)) {
            co_await send_failure(c, stream, *failure);
            co_return false;
        }
        co_return true;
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

    static coroutine::Task<RequestOutcome> handle_query(
        Connection& c, engine::Database& database, RequestSession session, S16 stream, Reader& r, Tracing* trace
    ) {
        String8 query = read_long_string(r);
        auto    raw   = read_raw_query_parameters(r, c.version);
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return {};
        }

        String8               keyspace = raw.params.keyspace ? *raw.params.keyspace : session.keyspace;
        prepared::ParseResult parsed   = prepared::parse(database, query, keyspace);
        if (type_matches_tag<engine::Failure>(parsed)) {
            co_await send_failure(c, stream, get<engine::Failure>(parsed));
            co_return {};
        }
        auto& statement = get<prepared::ParsedStatement>(parsed);
        if (trace != nullptr) {
            trace_query(*trace, query);
        }
        if (!co_await decode_and_bind(c, stream, r, raw, statement, trace)) {
            co_return {};
        }
        co_return co_await execute_and_respond(
            c, database, stream, statement.statement, keyspace, session.user, raw.params.timestamp,
            page_request(raw.params), trace
        );
    }

    static coroutine::Task<> handle_prepare(Connection& c, engine::Database& database, prepared::PreparedCache& cache, String8 session_keyspace, S16 stream, Reader& r) {
        String8 query    = read_long_string(r);
        String8 keyspace = session_keyspace;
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

        auto result = prepared::prepare(cache, database, query, keyspace);
        if (type_matches_tag<engine::Failure>(result)) {
            co_await send_failure(c, stream, get<engine::Failure>(result));
            co_return;
        }
        const auto& statement = get<prepared::Prepared>(result);
        Frame       frame{.body = {}, .conn = &c, .op = op_codes::RESULT, .stream = stream};
        append_result_prepared(frame, statement.id, *statement.statement);
        co_await send_frame(frame);
    }

    static coroutine::Task<> send_unprepared(Connection& c, S16 stream, TArrayView<const U8> id) {
        Frame frame{.body = {}, .conn = &c, .op = op_codes::ERROR, .stream = stream};
        append_unprepared_error(frame, id.ptr, U16(id.length));
        co_await send_frame(frame);
    }

    static coroutine::Task<RequestOutcome> handle_execute(
        Connection& c, engine::Database& database, prepared::PreparedCache& cache, Optional<String8> user, S16 stream,
        Reader& r, Tracing* trace
    ) {
        TArrayView<const U8> id = read_short_bytes(r);
        ClientMetadata       metadata{};
        if (c.version >= 5) {
            metadata.id = prepared_id_from_bytes(read_short_bytes(r));
        }
        auto raw = read_raw_query_parameters(r, c.version);
        if (!reader_ok(r)) {
            co_await send_reader_error(c, stream, r);
            co_return {};
        }

        prepared::PreparedStatement* statement = prepared::find(cache, database, prepared_id_from_bytes(id));
        if (statement == nullptr) {
            co_await send_unprepared(c, stream, id);
            co_return {};
        }
        prepared::ParseResult parsed = prepared::reparse(*statement);
        if (type_matches_tag<engine::Failure>(parsed)) {
            co_await send_failure(c, stream, get<engine::Failure>(parsed));
            co_return {};
        }
        auto& bound = get<prepared::ParsedStatement>(parsed);
        if (trace != nullptr) {
            trace_query(*trace, statement->query);
        }
        if (!co_await decode_and_bind(c, stream, r, raw, bound, trace)) {
            co_return {};
        }
        metadata.skip = raw.params.skip_metadata;
        co_return co_await execute_and_respond(
            c, database, stream, bound.statement, String8(statement->keyspace), user, raw.params.timestamp,
            page_request(raw.params), trace, metadata
        );
    }

    struct BatchChild {
        U8                     kind = 0; // 0: query text, 1: prepared id
        String8                query;
        TArrayView<const U8>   id{};
        DynamicArray<RawValue> values;
    };

    // The statement of a BATCH child, or empty when its prepared id is unknown.
    static Optional<prepared::ParseResult> batch_child_statement(engine::Database& database, prepared::PreparedCache& cache, const BatchChild& child, String8 keyspace) {
        if (child.kind == 0) {
            return prepared::parse(database, child.query, keyspace);
        }
        prepared::PreparedStatement* statement = prepared::find(cache, database, prepared_id_from_bytes(child.id));
        if (statement == nullptr) {
            return {};
        }
        return prepared::reparse(*statement);
    }

    static coroutine::Task<RequestOutcome> handle_batch(
        Connection& c, engine::Database& database, prepared::PreparedCache& cache, RequestSession session, S16 stream,
        Reader& r, Tracing* trace
    ) {
        U8 batch_type = read_u8(r);
        if (reader_ok(r) && batch_type > 2) {
            reader_fail_protocol(r, "Invalid BATCH type");
        }
        U16                      n = read_u16(r);
        DynamicArray<BatchChild> children;
        for (U16 i = 0; i < n && reader_ok(r); i++) {
            BatchChild child{};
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
        String8 keyspace = session.keyspace;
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
            co_return {};
        }

        Batch batch{};
        batch.kind = batch_type == 0 ? Batch::Kind::LOGGED
                   : batch_type == 1 ? Batch::Kind::UNLOGGED
                                     : Batch::Kind::COUNTER;

        for (BatchChild& child : children) {
            Optional<prepared::ParseResult> parsed = batch_child_statement(database, cache, child, keyspace);
            if (!parsed) {
                co_await send_unprepared(c, stream, child.id);
                co_return {};
            }
            if (type_matches_tag<engine::Failure>(*parsed)) {
                co_await send_failure(c, stream, get<engine::Failure>(*parsed));
                co_return {};
            }
            auto&              bound = get<prepared::ParsedStatement>(*parsed);
            RawQueryParameters raw{};
            raw.has_values = true;
            raw.raw_values = move(child.values);
            if (!co_await decode_and_bind(c, stream, r, raw, bound, nullptr)) {
                co_return {};
            }
            if (auto failure = prepared::add_to_batch(batch, move(bound.statement))) {
                co_await send_failure(c, stream, *failure);
                co_return {};
            }
        }

        Statement stmt;
        stmt.value = move(batch);
        co_return co_await execute_and_respond(c, database, stream, stmt, keyspace, session.user, batch_timestamp, {}, trace);
    }

    // as Cassandra names a request in system_traces.sessions
    static String8 traced_request_name(U8 op) {
        switch (op) {
            case op_codes::QUERY:
                return "Execute CQL3 query";
            case op_codes::EXECUTE:
                return "Execute CQL3 prepared query";
            default:
                return "Execute batch of CQL3 queries";
        }
    }

    coroutine::Task<RequestOutcome> handle_request(
        Connection& c, engine::Database& database, prepared::PreparedCache& cache, RequestSession session, S16 stream,
        U8 op, Reader& r, bool traced
    ) {
        S64               t0      = os::monotonic_us();
        RequestOutcome    outcome = {};
        Optional<Tracing> tracing;
        if (traced) {
            tracing = begin_tracing(traced_request_name(op));
        }
        Tracing* const trace = tracing ? &*tracing : nullptr;
        switch (op) {
            case op_codes::QUERY:
                outcome = co_await handle_query(c, database, session, stream, r, trace);
                break;
            case op_codes::PREPARE:
                co_await handle_prepare(c, database, cache, session.keyspace, stream, r);
                break;
            case op_codes::EXECUTE:
                outcome = co_await handle_execute(c, database, cache, session.user, stream, r, trace);
                break;
            case op_codes::BATCH:
                outcome = co_await handle_batch(c, database, cache, session, stream, r, trace);
                break;
            default:
                co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, String8(fmt("Unknown or unexpected opcode 0x%02x", (unsigned)op)));
                co_return outcome;
        }
        cql::log::db_operation_duration(os::monotonic_us() - t0);
        co_return outcome;
    }
}
