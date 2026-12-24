module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.database;

import plexdb.btree.types;
import plexdb.os;
import plexdb.pager.types;

import cql.engine.schema.store;

namespace cql::engine {
    S64 next_timestamp(MonotonicTimestampClock& clock) {
        clock.last_us = max(S64(os::unix_us_now()), clock.last_us + 1);
        return clock.last_us;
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
        schema::Schema   schema = co_await schema::store::load(tx.handle);
        auth::Principals roles  = co_await auth::load_principals(schema, tx.handle);
        U64              seq    = co_await pager::commit(move(tx));
        publish_schema(database.schemas, move(schema), seq);
        publish(database.roles, move(roles), seq);
    }

    coroutine::Task<void> create_database(Pager& pager) {
        pager::WriteTx tx = co_await pager::begin_write(pager);
        co_await schema::store::open(tx.handle);
        co_await pager::commit(move(tx));
    }
}
