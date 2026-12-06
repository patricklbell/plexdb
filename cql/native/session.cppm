module;
#include <coroutine>

export module cql.native.session;

import plexdb.base;
import plexdb.coroutine;

import cql.native.auth;
import cql.native.connection;
import cql.native.decode;

using namespace plexdb;

export namespace cql::native {
    // What a client has set up on its connection. Only the connection's own loop changes it.
    struct Session {
        bool        started       = false; // STARTUP accepted
        bool        authenticated = false;
        U8          events        = 0; // event_types from REGISTER
        AutoString8 keyspace{""};
    };

    // True for the messages that run through this module rather than as statement requests.
    bool is_session_message(U8 op);

    // Whether `op` may run alongside the connection's other requests: only statements on a ready
    // session do; anything else waits until nothing else is in flight.
    bool runs_concurrently(const Session& session, U8 op);

    // Sends an error and returns false when the session cannot accept `op` yet.
    coroutine::Task<bool> admit(Connection& c, const Session& session, S16 stream, U8 op);

    // OPTIONS, STARTUP, AUTH_RESPONSE or REGISTER.
    // @note an empty credential list disables authentication
    coroutine::Task<> handle_session_message(Connection& c, Session& session, TArrayView<const AuthCredential> credentials, S16 stream, U8 op, Reader& r);
}
