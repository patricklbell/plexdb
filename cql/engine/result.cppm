module;

export module cql.engine.result;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;
import plexdb.tagged_union;

import cql.column_types;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    // When a write happens: the timestamp its cells and deletions carry unless USING TIMESTAMP
    // overrides it, and the server time its TTLs and deletion times count from.
    struct WriteTime {
        S64 timestamp_us = 0;
        S64 now_ms       = 0;
    };

    enum class FailureKind : U8 {
        ServerError,
        SyntaxError,
        Invalid,
        ConfigError,
        AlreadyExists,
        Unauthorized,
        FunctionFailure,
    };

    String8 to_str(FailureKind kind);

    enum class SchemaChangeTarget : U8 {
        Keyspace = 0,
        Table,
        Type,
    };

    String8 to_str(SchemaChangeTarget target);

    enum class SchemaChangeType : U8 {
        Created,
        Updated,
        Dropped,
    };

    String8 to_str(SchemaChangeType change);

    // ========================================================================
    // execution result
    // ========================================================================
    // `keyspace` and `table` name the subject of an ALREADY_EXISTS error; `keyspace`, `function` and
    // `argument_types` the call that a FUNCTION_FAILURE is about
    struct Failure {
        FailureKind kind     = FailureKind::ServerError;
        AutoString8 message  = {};
        AutoString8 keyspace = {};
        AutoString8 table    = {};
        AutoString8 function = {};

        DynamicArray<AutoString8> argument_types = {};
    };

    struct Done {};

    // A SELECT's rows went to the request's RowSink.
    struct Rows {
        U64              count        = 0;
        DynamicArray<U8> paging_state = {}; // where the next page starts; empty after the last page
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
    // failures shared by every statement kind
    // ========================================================================
    SchemaChanged schema_changed(SchemaChangeType change, SchemaChangeTarget target, String8 keyspace, String8 name = "");

    Failure server_error(String8 msg);

    Failure invalid(AutoString8 msg);
    Failure invalid(String8 msg);
    // an `invalid` to return as an Expected's error
    Unexpected<Failure> fail(AutoString8 msg);

    Failure system_keyspace_unauthorized(String8 keyspace_name);

    Failure keyspace_already_exists(String8 keyspace_name);

    Failure keyspace_not_found(String8 keyspace_name);

    Failure no_keyspace_specified();

    Failure table_already_exists(String8 keyspace_name, String8 table_name);

    Failure table_not_found(String8 keyspace_name, String8 table_name);
}
