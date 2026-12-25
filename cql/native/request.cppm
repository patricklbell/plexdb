module;
#include <coroutine>

export module cql.native.request;

import plexdb.base;
import plexdb.coroutine;

import cql.engine;
import cql.prepared;
import cql.native.connection;
import cql.native.decode;

using namespace plexdb;

export namespace cql::native {
    // What a statement request changes beyond its own response.
    struct RequestOutcome {
        Optional<AutoString8>           keyspace;      // a USE succeeded
        Optional<engine::SchemaChanged> schema_change; // to send to subscribed connections
    };

    // the connection's state a request runs with. `keyspace` resolves unqualified names unless the
    // request names one; `user` is the role logged in as, absent without authentication
    struct RequestSession {
        String8           keyspace;
        Optional<String8> user;
    };

    // QUERY, PREPARE, EXECUTE or BATCH, or an unknown opcode: decodes the request, runs it and
    // sends its response. a `traced` statement can be read back from system_traces by the
    // session id its response carries
    coroutine::Task<RequestOutcome> handle_request(
        Connection& c, engine::Database& database, prepared::PreparedCache& cache, RequestSession session, S16 stream,
        U8 op, Reader& r, bool traced
    );
}
