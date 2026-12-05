module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.result;

using namespace cql::column_types;

namespace cql::engine {
    String8 to_str(ExecutionStatus status) {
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

    Failure create_server_error(String8 msg) {
        return {.status = ExecutionStatus::ServerError, .message = AutoString8(msg)};
    }

    Failure create_invalid(AutoString8 msg) {
        return {.status = ExecutionStatus::Invalid, .message = move(msg)};
    }

    Failure create_system_keyspace_invalid() {
        return {.status = ExecutionStatus::Invalid, .message = AutoString8("system keyspaces cannot be modified")};
    }

    Failure create_keyspace_already_exists(String8 keyspace_name) {
        return {.status = ExecutionStatus::AlreadyExists, .message = AutoString8("Keyspace already exists"), .keyspace = AutoString8(keyspace_name)};
    }

    Failure create_keyspace_not_found(String8 keyspace_name) {
        return {.status = ExecutionStatus::Invalid, .message = AutoString8("Keyspace '") + AutoString8(keyspace_name) + "' does not exist", .keyspace = AutoString8(keyspace_name)};
    }

    Failure create_no_keyspace_specified() {
        return {.status = ExecutionStatus::Invalid, .message = AutoString8("No keyspace has been specified. USE a keyspace, or explicitly specify keyspace.tablename")};
    }

    Failure create_table_already_exists(String8 keyspace_name, String8 table_name) {
        return {.status = ExecutionStatus::AlreadyExists, .message = AutoString8("Table already exists"), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    Failure create_table_not_found(String8 keyspace_name, String8 table_name) {
        return {
            .status   = ExecutionStatus::Invalid,
            .message  = AutoString8("Table '") + AutoString8(keyspace_name) + "." + AutoString8(table_name) + "' does not exist",
            .keyspace = AutoString8(keyspace_name),
            .table    = AutoString8(table_name),
        };
    }

    Failure create_insert_column_does_not_match_value_count(String8 keyspace_name, String8 table_name) {
        return {.status = ExecutionStatus::Invalid, .message = AutoString8("Column count does not match value count"), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    Failure create_insert_into_unknown_column(String8 keyspace_name, String8 table_name, String8 col_name) {
        return {.status = ExecutionStatus::Invalid, .message = AutoString8("Undefined column name ") + AutoString8(col_name), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    Failure create_insert_duplicate_column(String8 keyspace_name, String8 table_name, String8 col_name) {
        return {.status = ExecutionStatus::Invalid, .message = AutoString8("Multiple definitions of identifier ") + AutoString8(col_name), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    Failure create_insert_incompatible_literal(String8 keyspace_name, String8 table_name) {
        return {.status = ExecutionStatus::Invalid, .message = AutoString8("Incompatible literal for column type"), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    Failure create_missing_primary_key_part(String8 keyspace_name, String8 table_name, String8 col_name) {
        return {.status = ExecutionStatus::Invalid, .message = AutoString8("Missing mandatory PRIMARY KEY part ") + AutoString8(col_name), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    Failure create_unset_on_key_column(String8 keyspace_name, String8 table_name, String8 col_name) {
        return {.status = ExecutionStatus::Invalid, .message = AutoString8("Invalid unset value for column ") + AutoString8(col_name), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    Optional<Failure> create_error_if_plan_invalid(const planner::PlanResult& result) {
        switch (result.error) {
            case planner::PlanError::None:
                return {};
            case planner::PlanError::RequiresAllowFiltering:
                return Failure{
                    .status  = ExecutionStatus::Invalid,
                    .message = AutoString8("Cannot execute this query as it might involve data filtering and thus may have unpredictable performance. If you want to execute this query despite the performance unpredictability, use ALLOW FILTERING"),
                };
            case planner::PlanError::ClusteringRestrictedAfterNonEq:
            case planner::PlanError::ClusteringRestrictedWithoutPrefix: {
                return create_invalid(AutoString8(result.context));
            }
            case planner::PlanError::MissingPartitionKey: {
                return create_invalid("Some partition key parts are missing: " + result.context);
            }
            case planner::PlanError::MissingClusteringKey: {
                return create_invalid("Some clustering keys are missing: " + result.context);
            }
            case planner::PlanError::StaticOnlyUpdateWithCK:
                return Failure{
                    .status  = ExecutionStatus::Invalid,
                    .message = AutoString8("Invalid restrictions on clustering columns since the UPDATE statement modifies only static columns"),
                };
            case planner::PlanError::StaticOnlyDeleteWithCK:
                return Failure{
                    .status  = ExecutionStatus::Invalid,
                    .message = AutoString8("Invalid restrictions on clustering columns since the DELETE statement modifies only static columns"),
                };
            case planner::PlanError::RangeDeletionOnSpecificColumns:
                return Failure{
                    .status  = ExecutionStatus::Invalid,
                    .message = AutoString8("Range deletions are not supported for specific columns"),
                };
            case planner::PlanError::OrderByOnNonClusteringColumn: {
                return create_invalid("Order by is currently only supported on the clustered columns of the PRIMARY KEY, got " + result.context);
            }
            case planner::PlanError::ColumnNotFound: {
                return create_invalid("Undefined column name " + result.context);
            }
            case planner::PlanError::TypeMismatch: {
                return create_invalid(result.context.length > 0 ? AutoString8(result.context) : AutoString8("Type mismatch for key column"));
            }
            case planner::PlanError::TokenFunctionInMutation:
                return Failure{
                    .status  = ExecutionStatus::Invalid,
                    .message = AutoString8("The token function cannot be used in WHERE clauses for UPDATE"),
                };
            case planner::PlanError::DuplicateColumnInMutation: {
                return create_invalid("Column " + result.context + " is assigned twice in UPDATE");
            }
            case planner::PlanError::NonKeyColumnInMutationWhere: {
                return create_invalid("Non PRIMARY KEY columns found in where clause: " + result.context);
            }
            case planner::PlanError::NonEqInOnPartitionKeyMutation: {
                AutoString8 message{"Only EQ and IN relation are supported on the partition key (unless you use the token() function)"};
                if (result.context.length > 0) {
                    message = message + " — " + result.context + " is not supported";
                }
                return create_invalid(move(message));
            }
            case planner::PlanError::CounterOperationOnNonCounter: {
                return create_invalid("Cannot apply counter operations on non-counter column " + result.context);
            }
            case planner::PlanError::CounterAssignmentNotIncrement: {
                return create_invalid("Invalid operation for counter column " + result.context);
            }
            case planner::PlanError::NullValueForCounter:
                return Failure{
                    .status  = ExecutionStatus::Invalid,
                    .message = AutoString8("Invalid null value for counter increment/decrement"),
                };
            case planner::PlanError::SliceOnDuration:
                return create_invalid(AutoString8("Slice restrictions are not supported on duration columns"));
            case planner::PlanError::DistinctRestrictionInvalid:
                return Failure{
                    .status  = ExecutionStatus::Invalid,
                    .message = AutoString8("SELECT DISTINCT with WHERE clause only supports restriction by partition key and/or static columns."),
                };
            case planner::PlanError::InvalidCollectionMutation: {
                return create_invalid(result.context);
            }
            case planner::PlanError::InvalidSubscriptTarget: {
                return create_invalid(result.context);
            }
            case planner::PlanError::UnsetSubscriptValue: {
                return create_invalid(AutoString8("Invalid unset value for argument in call to subscript on ") + result.context);
            }
            case planner::PlanError::UnsetValueInWhere:
                return Failure{
                    .status  = ExecutionStatus::Invalid,
                    .message = AutoString8("Invalid unset value in where clause"),
                };
            case planner::PlanError::InvalidTtlArgument:
            case planner::PlanError::InvalidWritetimeArgument: {
                return create_invalid(result.context);
            }
        }
        return {};
    }
}
