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

namespace cql::engine {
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

    // @note under a write transaction: a loaded schema's blobs are written by DDL through it
    coroutine::Task<SchemaPin> load_schema_version(pager::WriteHandle tx) {
        U64 schema_page = 0;
        os::memory_copy(&schema_page, co_await pager::rpage(tx, pager::ROOT_PAGE), sizeof(schema_page));
        assert_true_always(schema_page != 0, "the database has no schema: it is damaged, or was never created");
        SchemaPin next{new (os::allocate_zero(sizeof(SchemaVersion))) SchemaVersion{}};
        co_await schema::load(next.version->schema, tx, schema_page);
        co_return next;
    }

    void publish(SchemaVersions& versions, SchemaPin next, U64 commit_seq) {
        U64 previous                 = versions.current.version != nullptr ? versions.current.version->schema.version : 0;
        next.version->schema.version = previous + 1;
        next.version->commit_seq     = commit_seq;
        next.version->previous       = move(versions.current);
        versions.current             = move(next);
    }

    coroutine::Task<void> load_schema(Database& database) {
        // @note writes nothing, so its commit returns the seq of the state it read
        pager::WriteTx tx     = co_await pager::begin_write(*database.pager);
        SchemaPin      loaded = co_await load_schema_version(tx.handle);
        U64            seq    = co_await pager::commit(move(tx));
        publish(database.schemas, move(loaded), seq);
    }

    coroutine::Task<void> create_database(Pager& pager) {
        pager::WriteTx tx          = co_await pager::begin_write(pager);
        U64            schema_page = co_await schema::create_schema(tx.handle);
        os::memory_copy(co_await pager::rwpage(tx.handle, pager::ROOT_PAGE), &schema_page, sizeof(schema_page));
        co_await pager::commit(move(tx));
    }
}
