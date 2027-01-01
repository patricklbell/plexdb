module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.database;

import plexdb.btree.types;
import plexdb.directory;
import plexdb.os;
import plexdb.pager.types;

import cql.engine.schema.store;

namespace cql::engine {
    // directory entry of the timestamp limit
    constexpr char TIMESTAMP_ENTRY[] = "cql.timestamp";
    // @note how far timestamps may run ahead of the clock after a restart, and how often a limit is stored
    constexpr S64 TIMESTAMP_LIMIT_STEP_US = 1'000'000;

    static coroutine::Task<S64> stored_timestamp_limit(pager::WriteHandle tx) {
        Optional<U64> limit = co_await directory::find(tx, TIMESTAMP_ENTRY);
        co_return limit ? S64(*limit) : 0;
    }

    coroutine::Task<S64> next_timestamp(MonotonicTimestampClock& clock, pager::WriteHandle tx) {
        clock.last_us = max(S64(os::unix_us_now()), clock.last_us + 1);
        S64 timestamp = clock.last_us;
        if (timestamp < clock.limit_us) {
            co_return timestamp;
        }
        // @note a limit counts once a later transaction reads it: this one may roll back
        clock.limit_us = co_await stored_timestamp_limit(tx);
        if (timestamp >= clock.limit_us) {
            co_await directory::set(tx, TIMESTAMP_ENTRY, U64(timestamp + TIMESTAMP_LIMIT_STEP_US));
        }
        co_return timestamp;
    }

    void publish_schema(Versions<schema::Schema>& versions, schema::Schema next, U64 commit_seq) {
        next.version = versions.current.version != nullptr ? versions.current.version->value.version + 1 : 1;
        publish(versions, move(next), commit_seq);
    }

    SchemaPin pin_durable(const Database& database) {
        return pin_at(database.schemas, pager::durable_snapshot(*database.pager));
    }

    coroutine::Task<void> load_database(Database& database) {
        pager::WriteTx tx = co_await pager::begin_write(*database.pager);
        co_await schema::store::open(tx.handle);
        schema::Schema   schema  = co_await schema::store::load(tx.handle);
        auth::Principals roles   = co_await auth::load_principals(schema, tx.handle);
        S64              limit   = co_await stored_timestamp_limit(tx.handle);
        U64              seq     = co_await pager::commit(move(tx));
        database.timestamp_clock = {.last_us = limit, .limit_us = limit};
        publish_schema(database.schemas, move(schema), seq);
        publish(database.roles, move(roles), seq);
    }

    coroutine::Task<void> create_database(Pager& pager) {
        pager::WriteTx tx = co_await pager::begin_write(pager);
        co_await schema::store::open(tx.handle);
        co_await pager::commit(move(tx));
    }
}
