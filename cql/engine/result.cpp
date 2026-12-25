module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.result;

using namespace cql::column_types;

namespace cql::engine {
    String8 to_str(FailureKind kind) {
        switch (kind) {
            case FailureKind::ServerError:
                return "SERVER_ERROR";
            case FailureKind::SyntaxError:
                return "SYNTAX_ERROR";
            case FailureKind::Invalid:
                return "INVALID";
            case FailureKind::ConfigError:
                return "CONFIG_ERROR";
            case FailureKind::AlreadyExists:
                return "ALREADY_EXISTS";
            case FailureKind::Unauthorized:
                return "UNAUTHORIZED";
            case FailureKind::FunctionFailure:
                return "FUNCTION_FAILURE";
        }
        return "UNKNOWN";
    }

    String8 to_str(SchemaChangeTarget target) {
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

    String8 to_str(SchemaChangeType change) {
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

    SchemaChanged schema_changed(SchemaChangeType change, SchemaChangeTarget target, String8 keyspace, String8 name) {
        return {.change = change, .target = target, .keyspace = AutoString8(keyspace), .name = AutoString8(name)};
    }

    Failure server_error(String8 msg) {
        return {.kind = FailureKind::ServerError, .message = AutoString8(msg)};
    }

    Failure invalid(AutoString8 msg) {
        return {.kind = FailureKind::Invalid, .message = move(msg)};
    }

    Failure invalid(String8 msg) {
        return {.kind = FailureKind::Invalid, .message = AutoString8(msg)};
    }

    Unexpected<Failure> fail(AutoString8 msg) {
        return Unexpected<Failure>{invalid(move(msg))};
    }

    Failure system_keyspace_unauthorized(String8 keyspace_name) {
        return {.kind = FailureKind::Unauthorized, .message = AutoString8(keyspace_name) + " keyspace is not user-modifiable."};
    }

    Failure keyspace_already_exists(String8 keyspace_name) {
        return {.kind = FailureKind::AlreadyExists, .message = AutoString8("Keyspace already exists"), .keyspace = AutoString8(keyspace_name)};
    }

    Failure keyspace_not_found(String8 keyspace_name) {
        return {.kind = FailureKind::Invalid, .message = AutoString8("Keyspace '") + AutoString8(keyspace_name) + "' does not exist", .keyspace = AutoString8(keyspace_name)};
    }

    Failure no_keyspace_specified() {
        return {.kind = FailureKind::Invalid, .message = AutoString8("No keyspace has been specified. USE a keyspace, or explicitly specify keyspace.tablename")};
    }

    Failure table_already_exists(String8 keyspace_name, String8 table_name) {
        return {.kind = FailureKind::AlreadyExists, .message = AutoString8("Table already exists"), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    Failure table_not_found(String8 keyspace_name, String8 table_name) {
        return {
            .kind     = FailureKind::Invalid,
            .message  = AutoString8("Table '") + AutoString8(keyspace_name) + "." + AutoString8(table_name) + "' does not exist",
            .keyspace = AutoString8(keyspace_name),
            .table    = AutoString8(table_name),
        };
    }
}
