module;
#include <plexdb/macros/macros.h>
#include <plexdb/support/tracy/tracy.hpp>
#include <coroutine>

export module cql.native;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.coroutine;
import plexdb.support.openssl.tls;
import plexdb.tcp;

import cql.engine;
import cql.prepared;

export import cql.native.auth;
export import cql.native.request_slots;

using namespace plexdb;
using namespace cql;

export namespace cql::native {
    struct ServerConfig {
        // @note empty disables authentication
        DynamicArray<AuthCredential> credentials;
        // requests of one connection running at once; reading stops while the limit is reached
        U64 max_in_flight_per_connection = 128;
        // requests of all connections running at once; the others wait their turn
        U64 max_in_flight = 1024;
        // clients must then use TLS
        const support::tls::ServerContext* tls = nullptr;
    };

    struct ConnectionState;
    // connections that REGISTERed for SCHEMA_CHANGE events
    using SchemaChangeSubscribers = DynamicArray<ConnectionState*>;
    // requests and event sends, which may outlive their connection
    using RequestTasks = coroutine::JobSet;

    // each credential becomes a superuser role that may log in, unless a role of its name exists
    coroutine::Task<void> create_login_roles(engine::Database& database, const ServerConfig& config);

    // the handler for a tcp server. Join `requests` after it stops: no client can hold them up, as
    // they no longer have a connection to send on
    coroutine::Task<void> handle_connection(
        engine::Database& database, prepared::PreparedCache& cache, const ServerConfig& config,
        SchemaChangeSubscribers& subscribers, RequestTasks& requests, RequestSlots& slots, const tcp::Request& req
    );
}
