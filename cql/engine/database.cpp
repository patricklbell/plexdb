module;
#include <atomic>
#include <new>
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

    // ========================================================================
    // schema versions
    // ========================================================================
    static void destroy_version(SchemaVersion* v) {
        v->~SchemaVersion();
        os::deallocate(v);
    }

    SchemaPin::SchemaPin(SchemaVersion* v)
        : version(v) {
        if (version != nullptr) {
            version->pins.fetch_add(1, std::memory_order_relaxed);
        }
    }

    SchemaPin::~SchemaPin() {
        if (version != nullptr && version->pins.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            destroy_version(version);
        }
    }

    SchemaPin::SchemaPin(SchemaPin&& o) noexcept
        : version(o.version) {
        o.version = nullptr;
    }

    SchemaPin& SchemaPin::operator=(SchemaPin&& o) noexcept {
        if (this != &o) {
            SchemaPin old{move(*this)};
            version   = o.version;
            o.version = nullptr;
        }
        return *this;
    }

    SchemaPin pin(const SchemaVersions& versions) {
        return SchemaPin{versions.current.version};
    }

    SchemaPin pin_at(const SchemaVersions& versions, U64 snapshot) {
        SchemaVersion* v = versions.current.version;
        while (v != nullptr && v->commit_seq > snapshot) {
            v = v->previous.version;
        }
        assert_true(v != nullptr, "no schema version at or before the snapshot");
        return SchemaPin{v};
    }

    SchemaPin pin_durable(const Database& database) {
        return pin_at(database.schemas, pager::durable_snapshot(*database.pager));
    }

    void prune(SchemaVersions& versions, U64 oldest_snapshot) {
        SchemaVersion* v = versions.current.version;
        while (v != nullptr && v->commit_seq > oldest_snapshot) {
            v = v->previous.version;
        }
        if (v != nullptr) {
            v->previous = {};
        }
    }

    SchemaPin make_version(schema::Schema schema) {
        SchemaPin version{new (os::allocate_zero(sizeof(SchemaVersion))) SchemaVersion{}};
        version.version->schema = move(schema);
        return version;
    }

    void publish(SchemaVersions& versions, SchemaPin next, U64 commit_seq) {
        U64 previous                 = versions.current.version != nullptr ? versions.current.version->schema.version : 0;
        next.version->schema.version = previous + 1;
        next.version->commit_seq     = commit_seq;
        next.version->previous       = move(versions.current);
        versions.current             = move(next);
    }

    coroutine::Task<void> load_schema(Database& database) {
        pager::WriteTx tx = co_await pager::begin_write(*database.pager);
        co_await schema::store::open(tx.handle);
        SchemaPin loaded = make_version(co_await schema::store::load(tx.handle));
        U64       seq    = co_await pager::commit(move(tx));
        publish(database.schemas, move(loaded), seq);
    }

    coroutine::Task<void> create_database(Pager& pager) {
        pager::WriteTx tx = co_await pager::begin_write(pager);
        co_await schema::store::open(tx.handle);
        co_await pager::commit(move(tx));
    }
}
