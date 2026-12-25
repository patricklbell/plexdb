module cql.engine.tracing;

namespace cql::engine {
    constexpr U64 MAX_RECENT_TRACES = 256;

    void keep_trace(RecentTraces& traces, const TraceSession& session) {
        push_back(traces.sessions, session);
        if (traces.sessions.deque.length > MAX_RECENT_TRACES) {
            pop_front(traces.sessions);
        }
    }
}
