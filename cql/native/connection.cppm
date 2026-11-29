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
import cql.engine.types;
import cql.engine.column_value;
import cql.engine.statements;
import cql.engine.evaluator;
import cql.engine.io;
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

    // FIFO coroutine mutex serializing whole envelopes onto one socket.
    struct WriteLock {
        bool                                  held = false;
        DynamicArray<std::coroutine_handle<>> waiters;
    };

    coroutine::Task<> lock(WriteLock& l);
    void              unlock(WriteLock& l);

    struct Server;

    struct ConnectionState {
        U64                 id     = 0;
        const tcp::Request* req    = nullptr;
        Server*             server = nullptr;

        U8   version       = 4;
        bool started       = false; // STARTUP accepted
        bool framed        = false; // v5 outer framing active
        bool compressed    = false; // lz4 negotiated
        bool authenticated = false;
        bool write_failed  = false;
        U8   events        = 0; // event_types bitmask from REGISTER

        AutoString8 keyspace{""};
        WriteLock   write_lock;

        // @note shared by the connection and each of its in-flight requests, so a request that
        // outlives its connection (closed under it) never touches freed state
        U32                            refs      = 0;
        U64                            in_flight = 0;
        bool                           closing   = false;
        Deque<std::coroutine_handle<>> request_waiters;
        // keyspaces replaced while requests were in flight; they may still hold views of them
        DynamicArray<AutoString8> retired_keyspaces;
    };

    struct Server {
        Engine*                        engine = nullptr;
        const ServerConfig*            config = nullptr;
        DynamicArray<ConnectionState*> connections;
        U64                            next_connection_id = 1;
        // in-flight and finished request tasks of every connection; finished ones are reaped lazily
        DynamicArray<coroutine::Task<void, coroutine::Start::Eager>> requests;
    };

}
