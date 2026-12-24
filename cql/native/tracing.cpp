module cql.native.tracing;

import plexdb.os;

import cql.column_types.uuid;
import cql.language.term_text;

namespace cql::native {
    // @note longer bound values are cut, as Cassandra does
    constexpr U64 TRACED_VALUE_MAX_LENGTH = 1000;

    static S32 elapsed_us(const Tracing& trace) {
        return S32(min(os::monotonic_us() - trace.started_us, S64(MAX_S32)));
    }

    Tracing begin_tracing(String8 request) {
        return Tracing{
            .session    = {.id = column_types::now_timeuuid(), .request = AutoString8(request), .started_at_ms = S64(os::unix_ms_now()), .duration_us = 0, .parameters = {}, .events = {}},
            .started_us = os::monotonic_us(),
        };
    }

    void trace_event(Tracing& trace, String8 activity) {
        push_back(
            trace.session.events,
            engine::TraceEvent{.id = column_types::now_timeuuid(), .activity = AutoString8(activity), .elapsed_us = elapsed_us(trace)}
        );
    }

    void trace_query(Tracing& trace, String8 query) {
        push_back(trace.session.parameters, Pair<AutoString8, AutoString8>{"query"_as, AutoString8(query)});
    }

    void trace_bound_values(Tracing& trace, const DynamicArray<Term>& values) {
        for (U64 i = 0; i < values.length; i++) {
            AutoString8 text = term_text(values[i]);
            if (text.length > TRACED_VALUE_MAX_LENGTH) {
                text = AutoString8(String8(text.c_str, TRACED_VALUE_MAX_LENGTH)) + "...";
            }
            push_back(trace.session.parameters, Pair<AutoString8, AutoString8>{"param["_as + plexdb::to_str(i) + "]", move(text)});
        }
    }

    void end_tracing(Tracing& trace) {
        trace.session.duration_us = elapsed_us(trace);
    }
}
