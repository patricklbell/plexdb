module;

export module cql.engine.result;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.planner;
import cql.engine.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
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

    // ========================================================================
    // results shared by every statement kind
    // ========================================================================
    SchemaChanged schema_changed(SchemaChangeType change, SchemaChangeTarget target, String8 keyspace, String8 name = "");

    Failure create_server_error(String8 msg);

    Failure create_invalid(AutoString8 msg);

    Failure create_system_keyspace_invalid();

    Failure create_keyspace_already_exists(String8 keyspace_name);

    Failure create_keyspace_not_found(String8 keyspace_name);

    Failure create_no_keyspace_specified();

    Failure create_table_already_exists(String8 keyspace_name, String8 table_name);

    Failure create_table_not_found(String8 keyspace_name, String8 table_name);

    Failure create_insert_column_does_not_match_value_count(String8 keyspace_name, String8 table_name);

    Failure create_insert_into_unknown_column(String8 keyspace_name, String8 table_name, String8 col_name);

    Failure create_insert_duplicate_column(String8 keyspace_name, String8 table_name, String8 col_name);

    Failure create_insert_incompatible_literal(String8 keyspace_name, String8 table_name);

    Failure create_missing_primary_key_part(String8 keyspace_name, String8 table_name, String8 col_name);

    Failure create_unset_on_key_column(String8 keyspace_name, String8 table_name, String8 col_name);

    Optional<Failure> create_error_if_plan_invalid(const planner::PlanResult& result);
}
