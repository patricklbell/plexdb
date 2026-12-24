module;
#include <coroutine>

module cql.engine.auth.authorize;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;
import plexdb.pager;
import plexdb.tagged_union;

import cql.engine.auth.resource;
import cql.engine.auth.roles;
import cql.engine.execute.name_resolution;
import cql.engine.result;
import cql.engine.schema;
import cql.language.statements;

namespace cql::engine::auth {
    Failure unauthorized(AutoString8 message) {
        return {.kind = FailureKind::Unauthorized, .message = move(message)};
    }

    coroutine::Task<bool> has_permission(
        const schema::Schema& schema, pager::ReadHandle tx, const Principal& principal, U16 permission,
        const Resource& resource
    ) {
        if (principal.superuser) {
            co_return true;
        }
        for (Optional<Resource> r = resource; r; r = parent(*r)) {
            for (const AutoString8& role : principal.roles) {
                if (co_await read_permissions(schema, tx, role, *r) & permission) {
                    co_return true;
                }
            }
        }
        co_return false;
    }

    coroutine::Task<Optional<Failure>> require_permission(
        const schema::Schema& schema, pager::ReadHandle tx, const Principal& principal, U16 permission,
        const Resource& resource
    ) {
        if (co_await has_permission(schema, tx, principal, permission, resource)) {
            co_return Optional<Failure>{};
        }
        co_return unauthorized("User "_as + principal.name + " has no " + permission_name(bit_count_trailing_zeros(permission)) + " permission on " + display_name(resource) + " or any of its parents");
    }

    struct Requirement {
        U16      permission;
        Resource resource;
    };

    // every role may read the built-in keyspaces other than system_auth, and name resolution decides
    // what clients may write in them
    static bool is_protected(const schema::Schema& schema, String8 keyspace) {
        schema::Keyspace* ks = schema::read_keyspace(schema, keyspace).value;
        return keyspace == String8("system_auth") || ks == nullptr || !ks->builtin;
    }

    static void require(DynamicArray<Requirement>& out, const schema::Schema& schema, U16 permission, Resource resource) {
        // @note a statement without a keyspace fails when it runs
        if (resource.keyspace.length > 0 && is_protected(schema, resource.keyspace)) {
            push_back(out, Requirement{.permission = permission, .resource = move(resource)});
        }
    }

    static void require_modify(
        DynamicArray<Requirement>& out, const schema::Schema& schema, const TableName& table, bool conditional,
        String8 session_keyspace
    ) {
        Resource resource = table_resource(statement_keyspace(table.keyspace_name, session_keyspace), table.table_name);
        require(out, schema, permission::MODIFY, resource);
        if (conditional) {
            require(out, schema, permission::SELECT, move(resource));
        }
    }

    // what `stmt` needs, in the order Cassandra checks it
    static void collect_requirements(
        DynamicArray<Requirement>& out, const schema::Schema& schema, String8 session_keyspace, const auto& stmt
    ) {
        using T    = Decay<decltype(stmt)>;
        auto table = [&](const TableName& name) {
            return table_resource(statement_keyspace(name.keyspace_name, session_keyspace), name.table_name);
        };
        auto keyspace_of = [&](const TableName& name) {
            return keyspace_resource(statement_keyspace(name.keyspace_name, session_keyspace));
        };
        if constexpr (SameAs<T, Select>) {
            require(out, schema, permission::SELECT, table(stmt.from));
        } else if constexpr (SameAs<T, Insert>) {
            require_modify(out, schema, stmt.table, stmt.if_not_exists, session_keyspace);
        } else if constexpr (SameAs<T, Update> || SameAs<T, Delete>) {
            require_modify(out, schema, stmt.table, stmt.if_.has_value(), session_keyspace);
        } else if constexpr (SameAs<T, Batch>) {
            for (const Batch::ModificationStatement& child : stmt.statements) {
                visit(child.value, [&](const auto& s) {
                    collect_requirements(out, schema, session_keyspace, s);
                });
            }
        } else if constexpr (SameAs<T, TruncateTable>) {
            require(out, schema, permission::MODIFY, table(stmt.table));
        } else if constexpr (SameAs<T, CreateKeyspace>) {
            push_back(out, Requirement{.permission = permission::CREATE, .resource = all_keyspaces()});
        } else if constexpr (SameAs<T, AlterKeyspace>) {
            require(out, schema, permission::ALTER, keyspace_resource(stmt.keyspace));
        } else if constexpr (SameAs<T, DropKeyspace>) {
            require(out, schema, permission::DROP, keyspace_resource(stmt.keyspace));
        } else if constexpr (SameAs<T, CreateTable> || SameAs<T, CreateType>) {
            require(out, schema, permission::CREATE, keyspace_of(stmt.name));
        } else if constexpr (SameAs<T, AlterTable> || SameAs<T, CreateIndex>) {
            require(out, schema, permission::ALTER, table(stmt.table));
        } else if constexpr (SameAs<T, DropTable>) {
            require(out, schema, permission::DROP, table(stmt.table));
        } else if constexpr (SameAs<T, DropIndex>) {
            String8           keyspace = statement_keyspace(stmt.index_name.keyspace_name, session_keyspace);
            schema::Keyspace* ks       = schema::read_keyspace(schema, keyspace).value;
            if (ks != nullptr) {
                for (schema::Table& tbl : ks->tbls) {
                    if (schema::read_index(tbl, stmt.index_name.table_name).error == schema::Error::None) {
                        require(out, schema, permission::ALTER, table_resource(keyspace, tbl.name));
                        break;
                    }
                }
            }
        } else if constexpr (SameAs<T, AlterType>) {
            require(out, schema, permission::ALTER, keyspace_of(stmt.name));
        } else if constexpr (SameAs<T, DropType>) {
            require(out, schema, permission::DROP, keyspace_of(stmt.name));
        } else {
            static_assert(IsInTypeList<T, TypeList<UseKeyspace, CreateRole, AlterRole, DropRole, RoleGrant, PermissionGrant, ListRoles, ListPermissions, Describe>>, "statement type has no permission rule");
        }
    }

    coroutine::Task<Optional<Failure>> authorize(
        const schema::Schema& schema, pager::ReadHandle tx, String8 user, String8 session_keyspace,
        const Statement& statement
    ) {
        DynamicArray<Requirement> requirements;
        visit(statement.value, [&](const auto& stmt) {
            collect_requirements(requirements, schema, session_keyspace, stmt);
        });
        if (requirements.length == 0) {
            co_return Optional<Failure>{};
        }
        Principal principal = co_await load_principal(schema, tx, user);
        for (const Requirement& r : requirements) {
            if (Optional<Failure> failure = co_await require_permission(schema, tx, principal, r.permission, r.resource)) {
                co_return failure;
            }
        }
        co_return Optional<Failure>{};
    }
}
