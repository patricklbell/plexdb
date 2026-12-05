module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.catalog;

import plexdb.btree.types;
import plexdb.os;

using namespace cql::column_types;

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

    coroutine::Task<SchemaPin> load_schema_version(pager::Tx tx) {
        U64 schema_page = tx.pager->header.root_page;
        assert_true(schema_page != MAX_U64, "root page is empty, database is corrupted");
        SchemaPin next{new (os::allocate_zero(sizeof(SchemaVersion))) SchemaVersion{}};
        co_await schema::load(next.version->schema, tx, schema_page);
        co_return next;
    }

    void publish(SchemaVersions& versions, SchemaPin next) {
        U64 previous                 = versions.current.version != nullptr ? versions.current.version->schema.version : 0;
        next.version->schema.version = previous + 1;
        versions.current             = move(next);
    }

    coroutine::Task<> load_catalog(Catalog& catalog, Pager& pager) {
        pager::ReadTx tx     = co_await pager::begin_read(pager);
        SchemaPin     loaded = co_await load_schema_version(tx.handle);
        pager::end(tx);
        publish(catalog.schemas, move(loaded));
    }

    coroutine::Task<void> create_database(Pager& pager) {
        pager::WriteTx tx          = co_await pager::begin_write(pager);
        U64            schema_page = co_await schema::create_schema(tx.handle);
        co_await pager::set_root(tx.handle, schema_page);
        co_await pager::commit(tx);
    }
}
