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

    enum class ResultKind : U8 {
        Void = 0,     // No result (INSERT, UPDATE, DELETE)
        Rows,         // SELECT result
        VirtualRows,  // Virtual/system table result (not backed by storage)
        SchemaChange, // CREATE/DROP/ALTER result
        UseKeyspace,  // USE keyspace
    };

    // ========================================================================
    // execution result
    // ========================================================================
    struct ExecutionResult {
        ExecutionStatus status          = ExecutionStatus::Success;
        ResultKind      kind            = ResultKind::Void;
        String8         message         = "";
        AutoString8     message_storage = {}; // @note owns message string when dynamic (message.data points here)
        AutoString8     keyspace        = {};
        AutoString8     table           = {}; // @note holds the type name for SchemaChangeTarget::Type

        // SchemaChange results: `message` is the change type (CREATED / UPDATED / DROPPED).
        SchemaChangeTarget schema_target = SchemaChangeTarget::Keyspace;

        U64                   row_limit_count = MAX_U64;
        bool                  is_distinct     = false;
        Optional<RowRange>    rows            = {};
        Optional<VirtualRows> virtual_rows    = {};

        const schema::Table* resolved_table     = nullptr;
        DynamicArray<U64>    select_col_indices = {};
        // Parallel to select_col_indices when populated; an alias overrides the
        // schema column name in the result frame's column spec. Empty Optional
        // means "no alias — use the underlying column name".
        DynamicArray<Optional<AutoString8>> select_col_aliases = {};

        DynamicArray<cql::WhereClause::Relation> filter_predicates = {};
        cql::EvalContext                         filter_ctx        = {};

        // For SELECT results: the schema version `resolved_table` belongs to.
        SchemaPin schema = {};

        // For SELECT results: the read transaction `rows` iterate in; end it once the rows are
        // consumed.
        pager::ReadTx read_tx = {};
    };

    // `current_keyspace` is the session keyspace: it resolves unqualified names, and USE replaces it.
    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, const Statement& statement, AutoString8& current_keyspace);
    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, Statement& statement, DynamicArray<Term>&& bound_values, AutoString8& current_keyspace);
    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, U64 prepared_id, DynamicArray<Term>&& bound_values, AutoString8& current_keyspace);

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
    struct PrepareResult {
        ExecutionStatus status          = ExecutionStatus::Success;
        String8         message         = "";
        AutoString8     message_storage = {}; // @note owns message string when dynamic (message.data points here)
        U64             id              = 0;
        PreparedEntry*  entry           = nullptr;
    };

    PrepareResult prepare(Catalog& catalog, String8 query, String8 current_keyspace);
    // Returns nullptr when the id is unknown or was prepared against an older schema, in which
    // case the client must re-prepare (UNPREPARED).
    PreparedEntry* try_get_prepared(Catalog& catalog, U64 prepared_id);

    // Fills in the keyspace of every unqualified table reference in a DML statement.
    void qualify_statement(Statement& statement, String8 keyspace);
}
