module;
#include <atomic>
#include <coroutine>

export module cql.engine.database;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager;

import cql.engine.schema;

using namespace plexdb;

export namespace cql::engine {
    // ========================================================================
    // schema versions
    // ========================================================================
    struct SchemaVersion;

    struct SchemaPin {
        SchemaVersion* version = nullptr;

        SchemaPin() = default;
        explicit SchemaPin(SchemaVersion* v);
        ~SchemaPin();

        SchemaPin(const SchemaPin&)            = delete;
        SchemaPin& operator=(const SchemaPin&) = delete;
        SchemaPin(SchemaPin&& o) noexcept;
        SchemaPin& operator=(SchemaPin&& o) noexcept;
    };

    struct SchemaVersion {
        schema::Schema   schema;
        std::atomic<U64> pins{0};
        U64              commit_seq = 0; // the commit that wrote it
        SchemaPin        previous;       // kept while a read transaction may still see it
    };

    struct SchemaVersions {
        SchemaPin current; // the newest, possibly of a commit that is not yet durable
    };

    SchemaPin pin(const SchemaVersions& versions);
    // The version a read transaction with `snapshot` sees: the newest committed at or before it.
    SchemaPin pin_at(const SchemaVersions& versions, U64 snapshot);
    // Drops versions no read transaction can see.
    void prune(SchemaVersions& versions, U64 oldest_snapshot);

    // Loads the schema stored in the transaction's pager as an unpublished version.
    coroutine::Task<SchemaPin> load_schema_version(pager::WriteHandle tx);
    // Makes `next` the version new requests pin.
    // @note call before the commit, with the seq the commit takes; a published version is immutable
    void publish(SchemaVersions& versions, SchemaPin next, U64 commit_seq);

    // ========================================================================
    // database
    //   @todo guard publishing once requests run on more than one thread
    // ========================================================================
    // What system.local reports about the node serving the database.
    struct LocalNode {
        U16 native_port = 9042;
    };

    struct Database {
        Pager*         pager = nullptr;
        SchemaVersions schemas;
        LocalNode      node;
    };

    // The version a read transaction begun now sees. Unlike `pin`, it never includes a schema
    // change a crash could still lose.
    SchemaPin pin_durable(const Database& database);

    // Writes an empty schema to a new pager.
    coroutine::Task<void> create_database(Pager& pager);
    // Publishes the schema stored in `database.pager` as its first version.
    coroutine::Task<void> load_schema(Database& database);
}
