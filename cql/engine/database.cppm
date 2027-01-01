module;
#include <coroutine>

export module cql.engine.database;

import plexdb.aio.worker;
import plexdb.base;
import plexdb.os;
import plexdb.coroutine;
import plexdb.pager;

import cql.engine.auth.roles;
import cql.engine.schema;
import cql.engine.tracing;
export import cql.engine.versions;

using namespace plexdb;

export namespace cql::engine {
    using SchemaPin = Pin<schema::Schema>;
    using RolesPin  = Pin<auth::Principals>;

    // ========================================================================
    // database
    //   @todo guard publishing once requests run on more than one thread
    // ========================================================================
    // the node serving the database: the address and port it listens on, which system.local
    // reports
    struct LocalNode {
        os::IPv4Address address     = os::IPV4_LOOPBACK;
        U16             native_port = 9042;
    };
    inline constexpr char CLUSTER_NAME[] = "cql";
    // the one token of the ring, which the node owns whole
    inline constexpr char NODE_TOKEN[] = "0";

    // Hands out write timestamps, in microseconds, each greater than the last, also across restarts:
    // with one writer at a time, timestamp order is commit order.
    struct MonotonicTimestampClock {
        S64 last_us  = 0;
        S64 limit_us = 0; // a stored limit, which every timestamp handed out before a restart is below
    };

    // @note may store a new limit in `tx`, which must be the transaction that uses the timestamp
    coroutine::Task<S64> next_timestamp(MonotonicTimestampClock& clock, pager::WriteHandle tx);

    struct Database {
        Pager*                     pager = nullptr;
        Versions<schema::Schema>   schemas;
        Versions<auth::Principals> roles;
        LocalNode                  node;
        MonotonicTimestampClock    timestamp_clock;
        RecentTraces               traces;
        aio::Worker*               worker = nullptr; // hashes passwords; without one the event loop does
    };

    // Makes `next` the schema new requests pin, under the version number after the current one's.
    void publish_schema(Versions<schema::Schema>& versions, schema::Schema next, U64 commit_seq);

    // The schema a read transaction begun now sees. Unlike `pin`, it never includes a schema
    // change a crash could still lose.
    SchemaPin pin_durable(const Database& database);

    // Creates the built-in tables in a new pager, or brings an existing database's up to date.
    coroutine::Task<void> create_database(Pager& pager);
    // Publishes the schema and roles stored in `database.pager` as their first versions.
    coroutine::Task<void> load_database(Database& database);
}
