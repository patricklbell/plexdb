module;
#include <atomic>
#include <coroutine>

export module cql.engine.catalog;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.schema;
import cql.engine.types;
import cql.engine.virtual_table;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    // ========================================================================
    // prepared statement cache
    // ========================================================================
    struct BindVariableSpec {
        AutoString8 name;
        type::Type  type;
    };

    struct PreparedEntry {
        AutoString8                    query_string;
        AutoString8                    prepare_keyspace; // connection keyspace at PREPARE time
        AutoString8                    keyspace;         // resolved keyspace of the statement's table
        AutoString8                    table;
        DynamicArray<BindVariableSpec> bind_variables;
        // Bind indices of every partition key component, in partition key order; empty unless
        // each component is bound by exactly one marker.
        DynamicArray<U16> pk_indices;
        U64               schema_version = 0;
    };

    // @todo determine what the correct strategy is here
    constexpr U64 MAX_PREPARED_STATEMENTS = 1024;
    // @note entries are evicted past this load factor; clients re-prepare on UNPREPARED.
    constexpr U64 MAX_LIVE_PREPARED_STATEMENTS = MAX_PREPARED_STATEMENTS * 3 / 4;

    struct PreparedCache {
        MapFixedChained<U64, PreparedEntry, MAX_PREPARED_STATEMENTS> entries;
        U64                                                          count = 0;
    };

    // ========================================================================
    // schema versions
    //   A published version is never changed. DDL loads the next version from storage inside its
    //   write transaction, changes that, and publishes it once the transaction is durable and
    //   before any other request can begin.
    //   Requests pin the version they started with, which stays alive until its last pin goes.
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
    // the version a read transaction with `snapshot` sees: the newest committed at or before it
    SchemaPin pin_at(const SchemaVersions& versions, U64 snapshot);
    // drops versions no read transaction can see
    void prune(SchemaVersions& versions, U64 oldest_snapshot);

    // ========================================================================
    // catalog: node-wide, shared by every shard
    //   @todo guard publishing and the prepared cache once shards run on their own threads
    // ========================================================================
    struct Catalog {
        SchemaVersions schemas;
        PreparedCache  prepared;
    };

    // ========================================================================
    // shard storage: one per shard
    // ========================================================================
    struct VirtualTableCacheEntry {
        U64         schema_version = MAX_U64; // MAX_U64 means never populated
        VirtualRows rows;
    };
    constexpr U64 VIRTUAL_TABLE_CACHE_SIZE = 16;

    // system/system_schema tables, rebuilt only when the schema version changes
    struct VirtualTables {
        U16                    native_port = 9042;
        VirtualTableCacheEntry cache[VIRTUAL_TABLE_CACHE_SIZE];
    };

    struct ShardStorage {
        Pager*        pager = nullptr;
        VirtualTables virtual_tables;
    };

    // Publishes the schema stored in `pager` as the catalog's first version.
    coroutine::Task<> load_catalog(Catalog& catalog, Pager& pager);
    // in its own write transaction
    coroutine::Task<void> create_database(Pager& pager);

    // Loads the schema stored in the transaction's pager as an unpublished version.
    coroutine::Task<SchemaPin> load_schema_version(pager::WriteHandle tx);
    // Makes `next` the version new requests pin.
    void publish(SchemaVersions& versions, SchemaPin next, U64 commit_seq);
}
