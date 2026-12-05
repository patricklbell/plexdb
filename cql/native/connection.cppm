module;
#include <coroutine>

export module cql.native.connection;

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
import cql.engine.language.types;
import cql.engine.language.column_value;
import cql.engine.language.statements;
import cql.engine.language.evaluator;
import cql.engine.storage.io;
import cql.native.wire;
import cql.log;
import cql.lz4;

import xxhash;
export import cql.native.protocol;
export import cql.native.auth;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

export namespace cql::native {
    // ========================================================================
    // server / connection state
    // ========================================================================
    // @note an empty credential list disables authentication (AllowAllAuthenticator).
    struct ServerConfig {
        DynamicArray<AuthCredential> credentials;
        // requests of one connection running at once; reading stops while the limit is reached
        U64 max_in_flight_per_connection = 128;
    };

    struct ConnectionState {
        const tcp::Request* req = nullptr;

        U8   version       = 4;
        bool started       = false; // STARTUP accepted
        bool framed        = false; // v5 outer framing active
        bool compressed    = false; // lz4 negotiated
        bool authenticated = false;
        bool write_failed  = false;
        U8   events        = 0; // event_types bitmask from REGISTER

        AutoString8      keyspace{""};
        coroutine::Mutex write_lock; // serializes whole envelopes onto the socket

        // @note shared by the connection and each of its in-flight requests, so a request that
        // outlives its connection (closed under it) never touches freed state
        U32                  refs      = 0;
        U64                  in_flight = 0;
        bool                 closing   = false;
        coroutine::WaitQueue request_waiters;
        // keyspaces replaced while requests were in flight; they may still hold views of them
        DynamicArray<AutoString8> retired_keyspaces;
    };

    // connections that REGISTERed for SCHEMA_CHANGE events
    using SchemaChangeSubscribers = DynamicArray<ConnectionState*>;

    // request tasks running detached from their connection's coroutine
    using RequestTasks = coroutine::JobSet;

}
