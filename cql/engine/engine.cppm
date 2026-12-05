module;
#include <atomic>
#include <coroutine>

export module cql.engine;

export import cql.engine.types;
export import cql.engine.schema;
export import cql.engine.schema.types;
export import cql.engine.system_schema;
export import cql.engine.virtual_table;
export import cql.engine.it;
import plexdb.pager;

import cql.engine.statements;
import cql.engine.io;
import cql.engine.evaluator;

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.blob;
import plexdb.btree;
import plexdb.aio;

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
    struct SchemaVersion {
        schema::Schema   schema;
        std::atomic<U64> pins{0};
    };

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

    struct SchemaVersions {
        SchemaPin current;
    };

    SchemaPin pin(const SchemaVersions& versions);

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

    enum class ExecutionStatus : U16 {
        Success       = 0x0000,
        ServerError   = 0x0001, // Unexpected server-side error
        SyntaxError   = 0x2000, // Query has syntax error
        Unauthorized  = 0x2100, // No permission
        Invalid       = 0x2200, // Syntactically correct but invalid
        ConfigError   = 0x2300, // Configuration issue
        AlreadyExists = 0x2400, // Keyspace/table already exists
    };

    constexpr String8 to_str(ExecutionStatus status) {
        switch (status) {
            case ExecutionStatus::Success:
                return "SUCCESS";
            case ExecutionStatus::ServerError:
                return "SERVER_ERROR";
            case ExecutionStatus::SyntaxError:
                return "SYNTAX_ERROR";
            case ExecutionStatus::Unauthorized:
                return "UNAUTHORIZED";
            case ExecutionStatus::Invalid:
                return "INVALID";
            case ExecutionStatus::ConfigError:
                return "CONFIG_ERROR";
            case ExecutionStatus::AlreadyExists:
                return "ALREADY_EXISTS";
        }
        return "UNKNOWN";
    }

    enum class SchemaChangeTarget : U8 {
        Keyspace = 0,
        Table,
        Type,
    };

    constexpr String8 to_str(SchemaChangeTarget target) {
        switch (target) {
            case SchemaChangeTarget::Keyspace:
                return "KEYSPACE";
            case SchemaChangeTarget::Table:
                return "TABLE";
            case SchemaChangeTarget::Type:
                return "TYPE";
        }
        return "KEYSPACE";
    }

    enum class SchemaChangeType : U8 {
        Created,
        Updated,
        Dropped,
    };

    constexpr String8 to_str(SchemaChangeType change) {
        switch (change) {
            case SchemaChangeType::Created:
                return "CREATED";
            case SchemaChangeType::Updated:
                return "UPDATED";
            case SchemaChangeType::Dropped:
                return "DROPPED";
        }
        return "UNKNOWN";
    }

    // ========================================================================
    // execution result
    // ========================================================================
    // `keyspace` and `table` name the subject of an ALREADY_EXISTS error.
    struct Failure {
        ExecutionStatus status   = ExecutionStatus::ServerError;
        AutoString8     message  = {};
        AutoString8     keyspace = {};
        AutoString8     table    = {};
    };

    struct Done {};

    // A SELECT's rows went to the request's RowSink.
    struct Rows {
        U64 count = 0;
    };

    struct KeyspaceSet {
        AutoString8 keyspace;
    };

    // `name` is the table or type; empty for a keyspace.
    struct SchemaChanged {
        SchemaChangeType   change;
        SchemaChangeTarget target;
        AutoString8        keyspace;
        AutoString8        name = {};
    };

    using ExecutionResult = TaggedUnion<Done, Rows, KeyspaceSet, SchemaChanged, Failure>;

    // ========================================================================
    // row sink
    //   A SELECT delivers its result while the statement executes: `begin` once with the result's
    //   columns, then `row` once per row with one value per column. Everything passed to the sink
    //   is valid until `execute` returns.
    // ========================================================================
    struct ResultColumn {
        AutoString8 name;
        type::Type  type;
    };

    struct ResultSpec {
        String8                        keyspace;
        String8                        table;
        TArrayView<const ResultColumn> columns;
    };

    struct RowSink {
        void* context                                                    = nullptr;
        void (*begin)(void* context, const ResultSpec& spec)             = nullptr;
        void (*row)(void* context, TArrayView<const ColumnValue> values) = nullptr;
    };

    // `current_keyspace` is the session keyspace: it resolves unqualified names, and USE replaces it.
    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, const Statement& statement, AutoString8& current_keyspace, RowSink sink);
    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, Statement& statement, DynamicArray<Term>&& bound_values, AutoString8& current_keyspace, RowSink sink);
    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, U64 prepared_id, DynamicArray<Term>&& bound_values, AutoString8& current_keyspace, RowSink sink);

    // Substitutes `bound_values` into the statement's bind markers in query-text order. Returns
    // an error message (empty on success) when the count or a value cannot be placed.
    AutoString8 bind_values_to_statement(Statement& statement, DynamicArray<Term>& bound_values);

    // ========================================================================
    // bind variables
    // ========================================================================
    struct BindCollection {
        DynamicArray<BindVariableSpec> specs;
        AutoString8                    error{""}; // set when a marker cannot be typed (unknown column, uninferable position)
    };

    // Specs for every bind marker in query-text order, typed from the schema.
    BindCollection collect_bind_variables(schema::Schema& schema, const Statement& statement, String8 current_keyspace);

    // ========================================================================
    // prepared statements
    // ========================================================================
    struct Prepared {
        U64            id    = 0;
        PreparedEntry* entry = nullptr;
    };

    using PrepareResult = TaggedUnion<Prepared, Failure>;

    PrepareResult prepare(Catalog& catalog, String8 query, String8 current_keyspace);
    // Returns nullptr when the id is unknown or was prepared against an older schema, in which
    // case the client must re-prepare (UNPREPARED).
    PreparedEntry* try_get_prepared(Catalog& catalog, U64 prepared_id);

    // Fills in the keyspace of every unqualified table reference in a DML statement.
    void qualify_statement(Statement& statement, String8 keyspace);
}
