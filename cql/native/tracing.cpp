module cql.native.tracing;

import plexdb.os;

import cql.column_types.uuid;
import cql.language.recorded_text;
import cql.language.term_text;
import cql.log;

namespace cql::native {
    // bounds the memory recent traces take
    constexpr U64 MAX_TRACED_QUERY_LENGTH = 10'000;
    constexpr U64 MAX_TRACED_VALUE_LENGTH = 1000;
    constexpr U64 MAX_TRACED_VALUES       = 100;

    static AutoString8 shortened(String8 text, U64 max_length) {
        return text.length > max_length ? AutoString8(String8(text.data, max_length)) + "..." : AutoString8(text);
    }

    static S32 session_us(const RequestTrace& trace) {
        return S32(min(elapsed_us(trace), S64(MAX_S32)));
    }

    RequestTrace begin_trace(String8 request, bool keep_session) {
        RequestTrace trace{.started_us = os::monotonic_us(), .session = {}};
        if (keep_session) {
            trace.session = engine::TraceSession{
                .id            = column_types::now_timeuuid(),
                .request       = AutoString8(request),
                .started_at_ms = S64(os::unix_ms_now()),
                .parameters    = {},
                .events        = {},
            };
        }
        return trace;
    }

    S64 elapsed_us(const RequestTrace& trace) {
        return os::monotonic_us() - trace.started_us;
    }

    void trace_step(RequestTrace& trace, String8 activity) {
        log::request_step(activity);
        if (trace.session) {
            push_back(
                trace.session->events,
                engine::TraceEvent{.id = column_types::now_timeuuid(), .activity = AutoString8(activity), .elapsed_us = session_us(trace)}
            );
        }
    }

    void trace_query(RequestTrace& trace, String8 query, const Statement* parsed) {
        if (trace.session) {
            push_back(trace.session->parameters, Pair<AutoString8, AutoString8>{"query"_as, shortened(recorded_text(query, parsed), MAX_TRACED_QUERY_LENGTH)});
        }
    }

    void trace_bound_values(RequestTrace& trace, const DynamicArray<Term>& values) {
        if (!trace.session) {
            return;
        }
        for (U64 i = 0; i < min(values.length, MAX_TRACED_VALUES); i++) {
            AutoString8 text = term_text(values[i]);
            push_back(trace.session->parameters, Pair<AutoString8, AutoString8>{"param["_as + plexdb::to_str(i) + "]", shortened(text, MAX_TRACED_VALUE_LENGTH)});
        }
    }

    void finish_trace(RequestTrace& trace, engine::RecentTraces& traces) {
        if (trace.session) {
            trace.session->duration_us = session_us(trace);
            engine::keep_trace(traces, *trace.session);
        }
    }
}
