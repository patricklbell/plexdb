module;
#include <coroutine>

module cql.engine.auth.role_statements;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;
import plexdb.pager;
import plexdb.sort;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.auth.authorize;
import cql.engine.auth.resource;
import cql.engine.auth.roles;
import cql.engine.result;
import cql.engine.row_sink;
import cql.engine.schema;
import cql.language.statements;
import cql.language.types;
import cql.password;

using namespace cql::column_types;

namespace cql::engine::auth {
    static ColumnValue text(String8 s) {
        return ColumnValue{AutoString8(s)};
    }

    static ColumnValue flag(bool b) {
        return ColumnValue{U8(b)};
    }

    static Failure does_not_exist(String8 what) {
        return invalid(AutoString8(what) + " doesn't exist");
    }

    static AutoString8 role_noun(bool user_syntax, String8 name) {
        return AutoString8(user_syntax ? "User " : "") + name;
    }

    // @note does not name the permission, as Cassandra does not for statements about roles
    static coroutine::Task<Optional<Failure>> require_role_permission(const schema::Schema& schema, pager::ReadHandle tx, const Principal& actor, U16 permission, const Resource& resource) {
        if (co_await has_permission(schema, tx, actor, permission, resource)) {
            co_return Optional<Failure>{};
        }
        co_return unauthorized(AutoString8("User ") + actor.name + " does not have sufficient privileges to perform the requested operation");
    }

    static String8 option_name(RoleOption::Kind kind) {
        switch (kind) {
            case RoleOption::Kind::Password:
                return "password";
            case RoleOption::Kind::HashedPassword:
                return "hashed password";
            case RoleOption::Kind::Login:
                return "login";
            case RoleOption::Kind::Superuser:
                return "superuser";
            case RoleOption::Kind::Options:
                return "options";
            case RoleOption::Kind::Access:
                return "access";
        }
        return "";
    }

    struct RoleSettings {
        Optional<AutoString8> salted_hash;
        Optional<bool>        login;
        Optional<bool>        superuser;
    };

    static ExpandTaggedUnion<TypeList<RoleSettings, Failure>> parse_role_options(const DynamicArray<RoleOption>& options) {
        U8 seen = 0;
        for (const RoleOption& o : options) {
            U8 bit = U8(1 << U8(o.kind));
            if (seen & bit) {
                return Failure{.kind = FailureKind::SyntaxError, .message = AutoString8("Multiple definition for property ") + option_name(o.kind)};
            }
            seen |= bit;
        }
        if ((seen & (1 << U8(RoleOption::Kind::Password))) && (seen & (1 << U8(RoleOption::Kind::HashedPassword)))) {
            return invalid(String8("Options 'password' and 'hashed password' are mutually exclusive"));
        }
        RoleSettings out;
        for (const RoleOption& o : options) {
            switch (o.kind) {
                case RoleOption::Kind::Password:
                    out.salted_hash = password::hash(o.text);
                    break;
                case RoleOption::Kind::HashedPassword:
                    if (!password::is_hash(o.text)) {
                        return invalid(String8("Invalid hashed password value"));
                    }
                    out.salted_hash = AutoString8(o.text);
                    break;
                case RoleOption::Kind::Login:
                    out.login = o.flag;
                    break;
                case RoleOption::Kind::Superuser:
                    out.superuser = o.flag;
                    break;
                case RoleOption::Kind::Options:
                    return invalid(String8("Custom options are not supported by CassandraRoleManager"));
                case RoleOption::Kind::Access:
                    break;
            }
        }
        return out;
    }

    coroutine::Task<ExecutionResult> create_role(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, const CreateRole& stmt) {
        if (stmt.name.length == 0) {
            co_return invalid(String8("Role name can't be an empty string"));
        }
        auto parsed = parse_role_options(stmt.options);
        if (type_matches_tag<Failure>(parsed)) {
            co_return move(get<Failure>(parsed));
        }
        RoleSettings& settings  = get<RoleSettings>(parsed);
        bool          superuser = settings.superuser ? *settings.superuser : false;
        if (Optional<Failure> f = co_await require_role_permission(schema, tx, actor, permission::CREATE, all_roles())) {
            co_return move(*f);
        }
        if (superuser && !actor.superuser) {
            co_return unauthorized(AutoString8("Only superusers can create a role with superuser status"));
        }
        if (co_await read_role(schema, tx, stmt.name)) {
            if (stmt.if_not_exists) {
                co_return Done{};
            }
            co_return invalid(role_noun(stmt.user_syntax, stmt.name) + " already exists");
        }
        Role role{
            .name        = AutoString8(stmt.name),
            .can_login   = settings.login ? *settings.login : stmt.user_syntax,
            .superuser   = superuser,
            .member_of   = {},
            .salted_hash = move(settings.salted_hash),
        };
        co_await write_role(schema, tx, role);
        co_await write_permissions(schema, tx, actor.name, role_resource(stmt.name), applicable_permissions(ResourceKind::Role));
        co_return Done{};
    }

    // The failure when `actor` may not make the changes `stmt` asks for.
    static coroutine::Task<Optional<Failure>> check_alteration(const schema::Schema& schema, pager::ReadHandle tx, const Principal& actor, const AlterRole& stmt, bool sets_superuser) {
        if (sets_superuser && contains(actor.roles, stmt.name)) {
            co_return unauthorized(AutoString8("You aren't allowed to alter your own superuser status or that of a role granted to you"));
        }
        if (sets_superuser && !actor.superuser) {
            co_return unauthorized(AutoString8("Only superusers are allowed to alter superuser status"));
        }
        if (actor.superuser) {
            co_return Optional<Failure>{};
        }
        if (actor.name != stmt.name) {
            co_return co_await require_role_permission(schema, tx, actor, permission::ALTER, role_resource(stmt.name));
        }
        for (const RoleOption& o : stmt.options) {
            if (o.kind != RoleOption::Kind::Password && o.kind != RoleOption::Kind::HashedPassword) {
                co_return unauthorized(AutoString8("You aren't allowed to alter ") + option_name(o.kind));
            }
        }
        co_return Optional<Failure>{};
    }

    coroutine::Task<ExecutionResult> alter_role(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, const AlterRole& stmt) {
        auto parsed = parse_role_options(stmt.options);
        if (type_matches_tag<Failure>(parsed)) {
            co_return move(get<Failure>(parsed));
        }
        RoleSettings& settings = get<RoleSettings>(parsed);
        if (Optional<Failure> f = co_await check_alteration(schema, tx, actor, stmt, settings.superuser.has_value())) {
            co_return move(*f);
        }
        Optional<Role> role = co_await read_role(schema, tx, stmt.name);
        if (!role) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return does_not_exist(role_noun(stmt.user_syntax, stmt.name));
        }
        if (role->superuser && !actor.superuser) {
            co_return unauthorized(AutoString8("Only superusers are allowed to alter superuser status"));
        }
        if (settings.salted_hash) {
            role->salted_hash = move(settings.salted_hash);
        }
        role->can_login = settings.login ? *settings.login : role->can_login;
        role->superuser = settings.superuser ? *settings.superuser : role->superuser;
        co_await write_role(schema, tx, *role);
        co_return Done{};
    }

    coroutine::Task<ExecutionResult> drop_role(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, const DropRole& stmt) {
        if (Optional<Failure> f = co_await require_role_permission(schema, tx, actor, permission::DROP, role_resource(stmt.name))) {
            co_return move(*f);
        }
        if (actor.name == stmt.name) {
            co_return invalid(String8("Cannot DROP primary role for current login"));
        }
        Optional<Role> role = co_await read_role(schema, tx, stmt.name);
        if (!role) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return does_not_exist(role_noun(stmt.user_syntax, stmt.name));
        }
        if (role->superuser && !actor.superuser) {
            co_return unauthorized(AutoString8("Only superusers can drop a role with superuser status"));
        }
        co_await delete_role(schema, tx, stmt.name);
        co_return Done{};
    }

    coroutine::Task<ExecutionResult> grant_or_revoke_role(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, const RoleGrant& stmt) {
        if (Optional<Failure> f = co_await require_role_permission(schema, tx, actor, permission::AUTHORIZE, role_resource(stmt.role))) {
            co_return move(*f);
        }
        if (!co_await read_role(schema, tx, stmt.role)) {
            co_return does_not_exist(stmt.role);
        }
        Optional<Role> grantee = co_await read_role(schema, tx, stmt.grantee);
        if (!grantee) {
            co_return does_not_exist(stmt.grantee);
        }
        if (stmt.revoke) {
            if (!contains(grantee->member_of, stmt.role)) {
                co_return invalid(stmt.grantee + " is not a member of " + stmt.role);
            }
            remove_value(grantee->member_of, stmt.role);
        } else {
            if (contains((co_await load_principal(schema, tx, stmt.grantee)).roles, stmt.role)) {
                co_return invalid(stmt.grantee + " is a member of " + stmt.role);
            }
            if (contains((co_await load_principal(schema, tx, stmt.role)).roles, stmt.grantee)) {
                co_return invalid(stmt.role + " is a member of " + stmt.grantee);
            }
            push_back(grantee->member_of, stmt.role);
        }
        co_await write_role(schema, tx, *grantee);
        co_return Done{};
    }

    static coroutine::Task<bool> resource_exists(const schema::Schema& schema, pager::ReadHandle tx, const Resource& r) {
        switch (r.kind) {
            case ResourceKind::AllKeyspaces:
            case ResourceKind::AllRoles:
            case ResourceKind::AllFunctions:
                co_return true;
            case ResourceKind::Keyspace:
            case ResourceKind::KeyspaceFunctions:
                co_return schema::read_keyspace(schema, r.keyspace).value != nullptr;
            case ResourceKind::Table: {
                schema::Keyspace* ks = schema::read_keyspace(schema, r.keyspace).value;
                co_return (ks != nullptr && schema::read_table(*ks, r.name).value != nullptr);
            }
            case ResourceKind::Role:
                co_return (co_await read_role(schema, tx, r.name)).has_value();
            case ResourceKind::Function:
                co_return false;
        }
        co_return false;
    }

    coroutine::Task<ExecutionResult> grant_or_revoke_permissions(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, String8 session_keyspace, const PermissionGrant& stmt) {
        Optional<Resource> resource = resolve_resource(stmt.resource, session_keyspace);
        if (!resource) {
            co_return no_keyspace_specified();
        }
        U16 applicable = applicable_permissions(resource->kind);
        U16 changed    = stmt.all ? applicable : stmt.permissions;
        if (Optional<Failure> f = co_await require_permission(schema, tx, actor, permission::AUTHORIZE, *resource)) {
            co_return move(*f);
        }
        for (U16 i = 0; i < permission::COUNT; i++) {
            if (changed & (1 << i)) {
                if (Optional<Failure> f = co_await require_permission(schema, tx, actor, U16(1 << i), *resource)) {
                    co_return move(*f);
                }
            }
        }
        if (changed & ~applicable) {
            co_return invalid(AutoString8("Resource type ") + type_name(resource->kind) + " does not support any of the requested permissions");
        }
        if (!co_await resource_exists(schema, tx, *resource)) {
            co_return does_not_exist(display_name(*resource));
        }
        if (!co_await read_role(schema, tx, stmt.grantee)) {
            co_return does_not_exist(AutoString8("Role ") + stmt.grantee);
        }
        U16 held = co_await read_permissions(schema, tx, stmt.grantee, *resource);
        co_await write_permissions(schema, tx, stmt.grantee, *resource, stmt.revoke ? U16(held & ~changed) : U16(held | changed));
        co_return Done{};
    }

    // Whether `actor` may see the roles granted to `role` and its permissions.
    static coroutine::Task<bool> may_describe(const schema::Schema& schema, pager::ReadHandle tx, const Principal& actor, String8 role) {
        co_return contains(actor.roles, role) || co_await has_permission(schema, tx, actor, permission::DESCRIBE, role_resource(role));
    }

    coroutine::Task<ExecutionResult> list_roles(const schema::Schema& schema, pager::ReadHandle tx, const Principal& actor, RowSink sink, const ListRoles& stmt) {
        Membership                membership = stmt.recursive ? Membership::Transitive : Membership::Direct;
        DynamicArray<AutoString8> names;
        // @note authorized before the role is looked up, so the answer does not reveal whether it exists
        if (stmt.of) {
            if (!co_await may_describe(schema, tx, actor, *stmt.of)) {
                co_return unauthorized(AutoString8("You are not authorized to view roles granted to ") + *stmt.of);
            }
            names = (co_await load_principal(schema, tx, *stmt.of, membership)).roles;
            if (names.length == 0) {
                co_return does_not_exist(*stmt.of);
            }
        } else if (co_await has_permission(schema, tx, actor, permission::DESCRIBE, all_roles())) {
            for (Role& role : co_await read_all_roles(schema, tx)) {
                push_back(names, move(role.name));
            }
        } else {
            names = (co_await load_principal(schema, tx, actor.name, membership)).roles;
        }
        sort::sort<AutoString8, U64>(names);

        type::Type         text_type = type::create_basic(type::Basic::text);
        type::Type         bool_type = type::create_basic(type::Basic::boolean);
        const ResultColumn role_columns[]{
            {.name = AutoString8("role"), .type = text_type},
            {.name = AutoString8("super"), .type = bool_type},
            {.name = AutoString8("login"), .type = bool_type},
            {.name = AutoString8("options"), .type = type::create_map(type::Basic::text, type::Basic::text)},
            {.name = AutoString8("datacenters"), .type = text_type},
        };
        const ResultColumn user_columns[]{
            {       .name = AutoString8("name"), .type = text_type},
            {      .name = AutoString8("super"), .type = bool_type},
            {.name = AutoString8("datacenters"), .type = text_type},
        };
        if (stmt.user_syntax) {
            sink.begin(sink.context, {
                                         .keyspace = "system_auth", .table = "users", .columns = {user_columns, 3}
            });
        } else {
            sink.begin(sink.context, {
                                         .keyspace = "system_auth", .table = "roles", .columns = {role_columns, 5}
            });
        }
        U64 count = 0;
        for (const AutoString8& name : names) {
            Role role = *co_await read_role(schema, tx, name);
            if (stmt.user_syntax && !role.can_login) {
                continue;
            }
            if (stmt.user_syntax) {
                const ColumnValue values[]{text(name), flag(role.superuser), text("ALL")};
                sink.row(sink.context, {values, 3});
            } else {
                const ColumnValue values[]{text(name), flag(role.superuser), flag(role.can_login), ColumnValue{DynamicMap<NestedColumnValue, NestedColumnValue>{}}, text("ALL")};
                sink.row(sink.context, {values, 5});
            }
            count++;
        }
        co_return Rows{.count = count};
    }

    struct ListedPermission {
        AutoString8 role;
        AutoString8 resource_key;
        U16         bit;

        auto operator<=>(const ListedPermission&) const = default;
    };

    coroutine::Task<ExecutionResult> list_permissions(const schema::Schema& schema, pager::ReadHandle tx, const Principal& actor, String8 session_keyspace, RowSink sink, const ListPermissions& stmt) {
        if (stmt.of) {
            if (!co_await may_describe(schema, tx, actor, *stmt.of)) {
                co_return unauthorized(AutoString8("You are not authorized to view ") + *stmt.of + "'s permissions");
            }
        } else if (!co_await has_permission(schema, tx, actor, permission::DESCRIBE, all_roles())) {
            co_return unauthorized(AutoString8("You are not authorized to view everyone's permissions"));
        }

        DynamicArray<AutoString8> on;
        if (stmt.resource) {
            Optional<Resource> resource = resolve_resource(*stmt.resource, session_keyspace);
            if (!resource) {
                co_return no_keyspace_specified();
            }
            if (!co_await resource_exists(schema, tx, *resource)) {
                co_return does_not_exist(display_name(*resource));
            }
            push_back(on, to_key(*resource));
            for (Optional<Resource> r = parent(*resource); r && stmt.recursive; r = parent(*r)) {
                push_back(on, to_key(*r));
            }
        }
        DynamicArray<AutoString8> holders;
        if (stmt.of) {
            holders = (co_await load_principal(schema, tx, *stmt.of)).roles;
            if (holders.length == 0) {
                co_return does_not_exist(*stmt.of);
            }
            if (!stmt.recursive) {
                holders = {AutoString8(*stmt.of)};
            }
        }

        DynamicArray<ListedPermission> listed;
        for (const PermissionEntry& entry : co_await read_all_permissions(schema, tx)) {
            if ((stmt.of && !contains(holders, entry.role)) || (stmt.resource && !contains(on, entry.resource_key))) {
                continue;
            }
            for (U16 bit = 0; bit < permission::COUNT; bit++) {
                if (entry.permissions & (1 << bit) && (stmt.all || stmt.permissions & (1 << bit))) {
                    push_back(listed, ListedPermission{.role = entry.role, .resource_key = entry.resource_key, .bit = bit});
                }
            }
        }
        sort::sort<ListedPermission, U64>(listed);

        type::Type         text_type = type::create_basic(type::Basic::text);
        const ResultColumn columns[]{
            {      .name = AutoString8("role"), .type = text_type},
            {  .name = AutoString8("username"), .type = text_type},
            {  .name = AutoString8("resource"), .type = text_type},
            {.name = AutoString8("permission"), .type = text_type},
        };
        sink.begin(sink.context, {
                                     .keyspace = "system_auth", .table = "permissions", .columns = {columns, 4}
        });
        for (const ListedPermission& row : listed) {
            Optional<Resource> resource = parse_key(row.resource_key);
            assert_true(resource.has_value(), "stored resource keys are written by to_key");
            const ColumnValue values[]{text(row.role), text(row.role), text(display_name(*resource)), text(permission_name(row.bit))};
            sink.row(sink.context, {values, 4});
        }
        co_return Rows{.count = listed.length};
    }
}
