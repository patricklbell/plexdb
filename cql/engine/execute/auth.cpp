module;
#include <coroutine>

module cql.engine.execute.auth;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;
import plexdb.sort;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.engine.execute.name_resolution;
import cql.engine.result;
import cql.engine.row_sink;
import cql.engine.schema;
import cql.engine.schema.builtin;
import cql.engine.schema.store;
import cql.engine.storage.row_store;
import cql.language.statements;
import cql.language.types;
import cql.password;

using namespace cql::column_types;

namespace cql::engine::auth {
    using R = schema::builtin::system_auth::roles;
    using P = schema::builtin::system_auth::role_permissions;

    static const String8 PERMISSION_NAMES[permission::COUNT] = {
        "CREATE", "ALTER", "DROP", "SELECT", "MODIFY", "AUTHORIZE", "DESCRIBE", "EXECUTE", "UNMASK", "SELECT_MASKED"
    };

    constexpr U16 DATA_PERMISSIONS     = permission::CREATE | permission::ALTER | permission::DROP | permission::SELECT | permission::MODIFY | permission::AUTHORIZE | permission::UNMASK | permission::SELECT_MASKED;
    constexpr U16 TABLE_PERMISSIONS    = DATA_PERMISSIONS & ~permission::CREATE;
    constexpr U16 ROLES_PERMISSIONS    = permission::CREATE | permission::ALTER | permission::DROP | permission::AUTHORIZE | permission::DESCRIBE;
    constexpr U16 ROLE_PERMISSIONS     = permission::ALTER | permission::DROP | permission::AUTHORIZE | permission::DESCRIBE;
    constexpr U16 FUNCTIONS_PERMISSION = permission::CREATE | permission::ALTER | permission::DROP | permission::AUTHORIZE | permission::EXECUTE;
    constexpr U16 FUNCTION_PERMISSIONS = FUNCTIONS_PERMISSION & ~permission::CREATE;

    // ========================================================================
    // resources
    // ========================================================================
    using Kind = AuthResource::Kind;

    // `keyspace` and `name` are those the kind takes; a role's name is in `name`.
    struct Resource {
        Kind        kind;
        AutoString8 keyspace  = {};
        AutoString8 name      = {};
        AutoString8 arguments = {}; // a function's argument types, comma separated
    };

    static U16 applicable_permissions(Kind kind) {
        switch (kind) {
            case Kind::AllKeyspaces:
            case Kind::Keyspace:
                return DATA_PERMISSIONS;
            case Kind::Table:
                return TABLE_PERMISSIONS;
            case Kind::AllRoles:
                return ROLES_PERMISSIONS;
            case Kind::Role:
                return ROLE_PERMISSIONS;
            case Kind::AllFunctions:
            case Kind::KeyspaceFunctions:
                return FUNCTIONS_PERMISSION;
            case Kind::Function:
                return FUNCTION_PERMISSIONS;
        }
        return 0;
    }

    static String8 resource_type_name(Kind kind) {
        switch (kind) {
            case Kind::AllKeyspaces:
            case Kind::Keyspace:
            case Kind::Table:
                return "DataResource";
            case Kind::AllRoles:
            case Kind::Role:
                return "RoleResource";
            case Kind::AllFunctions:
            case Kind::KeyspaceFunctions:
            case Kind::Function:
                return "FunctionResource";
        }
        return "";
    }

    // The resource as role_permissions stores it, as Cassandra names it: `data/ks/t`, `roles/r`,
    // `functions/ks/f(int,text)`.
    static AutoString8 resource_key(const Resource& r) {
        switch (r.kind) {
            case Kind::AllKeyspaces:
                return AutoString8("data");
            case Kind::Keyspace:
                return AutoString8("data/") + r.keyspace;
            case Kind::Table:
                return AutoString8("data/") + r.keyspace + "/" + r.name;
            case Kind::AllRoles:
                return AutoString8("roles");
            case Kind::Role:
                return AutoString8("roles/") + r.name;
            case Kind::AllFunctions:
                return AutoString8("functions");
            case Kind::KeyspaceFunctions:
                return AutoString8("functions/") + r.keyspace;
            case Kind::Function:
                return AutoString8("functions/") + r.keyspace + "/" + r.name + "(" + r.arguments + ")";
        }
        return {};
    }

    static Optional<U64> find_char(String8 text, char c, U64 from) {
        for (U64 i = from; i < text.length; i++) {
            if (text.data[i] == c) {
                return i;
            }
        }
        return {};
    }

    static String8 slice(String8 text, U64 from, U64 to) {
        return String8(text.data + from, to - from);
    }

    static Optional<Resource> parse_resource_key(String8 key) {
        Optional<U64> first = find_char(key, '/', 0);
        String8       head  = first ? slice(key, 0, *first) : key;
        if (head == String8("roles")) {
            return first ? Resource{.kind = Kind::Role, .name = AutoString8(slice(key, *first + 1, key.length))} : Resource{.kind = Kind::AllRoles};
        }
        bool data = head == String8("data");
        if (!data && head != String8("functions")) {
            return {};
        }
        if (!first) {
            return Resource{.kind = data ? Kind::AllKeyspaces : Kind::AllFunctions};
        }
        Optional<U64> second = find_char(key, '/', *first + 1);
        if (!second) {
            return Resource{.kind = data ? Kind::Keyspace : Kind::KeyspaceFunctions, .keyspace = AutoString8(slice(key, *first + 1, key.length))};
        }
        Resource r{.kind = Kind::Table, .keyspace = AutoString8(slice(key, *first + 1, *second))};
        String8  rest = slice(key, *second + 1, key.length);
        if (data) {
            r.name = AutoString8(rest);
            return r;
        }
        Optional<U64> open = find_char(rest, '(', 0);
        if (!open || rest.length == 0 || rest.data[rest.length - 1] != ')') {
            return {};
        }
        r.kind      = Kind::Function;
        r.name      = AutoString8(slice(rest, 0, *open));
        r.arguments = AutoString8(slice(rest, *open + 1, rest.length - 1));
        return r;
    }

    // As Cassandra shows a resource in messages and LIST PERMISSIONS.
    static AutoString8 resource_display(const Resource& r) {
        switch (r.kind) {
            case Kind::AllKeyspaces:
                return AutoString8("<all keyspaces>");
            case Kind::Keyspace:
                return AutoString8("<keyspace ") + r.keyspace + ">";
            case Kind::Table:
                return AutoString8("<table ") + r.keyspace + "." + r.name + ">";
            case Kind::AllRoles:
                return AutoString8("<all roles>");
            case Kind::Role:
                return AutoString8("<role ") + r.name + ">";
            case Kind::AllFunctions:
                return AutoString8("<all functions>");
            case Kind::KeyspaceFunctions:
                return AutoString8("<all functions in ") + r.keyspace + ">";
            case Kind::Function:
                return AutoString8("<function ") + r.keyspace + "." + r.name + "(" + r.arguments + ")>";
        }
        return {};
    }

    static Optional<Resource> parent(const Resource& r) {
        switch (r.kind) {
            case Kind::Keyspace:
                return Resource{.kind = Kind::AllKeyspaces};
            case Kind::Table:
                return Resource{.kind = Kind::Keyspace, .keyspace = AutoString8(r.keyspace)};
            case Kind::Role:
                return Resource{.kind = Kind::AllRoles};
            case Kind::KeyspaceFunctions:
                return Resource{.kind = Kind::AllFunctions};
            case Kind::Function:
                return Resource{.kind = Kind::KeyspaceFunctions, .keyspace = AutoString8(r.keyspace)};
            case Kind::AllKeyspaces:
            case Kind::AllRoles:
            case Kind::AllFunctions:
                return {};
        }
        return {};
    }

    static void append_ast_type(AutoString8& out, const type::ast::Type& t) {
        visit(t.value, [&out]<typename T>(const T& v) {
            if constexpr (SameAs<T, type::Basic>) {
                out += plexdb::to_str(v);
            } else if constexpr (SameAs<T, type::ast::ListAst>) {
                out += v.frozen ? "frozen<list<" : "list<";
                append_ast_type(out, v.element);
                out += v.frozen ? ">>" : ">";
            } else if constexpr (SameAs<T, type::ast::SetAst>) {
                out += v.frozen ? "frozen<set<" : "set<";
                append_ast_type(out, v.key);
                out += v.frozen ? ">>" : ">";
            } else if constexpr (SameAs<T, type::ast::MapAst>) {
                out += v.frozen ? "frozen<map<" : "map<";
                append_ast_type(out, v.key);
                out += ", ";
                append_ast_type(out, v.value);
                out += v.frozen ? ">>" : ">";
            } else if constexpr (SameAs<T, type::ast::VectorAst>) {
                out += "vector<";
                append_ast_type(out, v.element);
                out += String8(fmt(", %llu>", (unsigned long long)v.count));
            } else if constexpr (SameAs<T, type::ast::TupleAst>) {
                out += "frozen<tuple<";
                for (U64 i = 0; i < v.elements.length; i++) {
                    out += i > 0 ? ", " : "";
                    append_ast_type(out, v.elements[i]);
                }
                out += ">>";
            } else {
                out += v.frozen ? "frozen<" : "";
                out += v.name;
                out += v.frozen ? ">" : "";
            }
        });
    }

    // The resource a statement names, with an unqualified table or function in `keyspace`.
    static Optional<Resource> resolve_resource(const AuthResource& r, String8 keyspace) {
        String8 ks = statement_keyspace(r.name.keyspace_name, keyspace);
        switch (r.kind) {
            case Kind::AllKeyspaces:
            case Kind::AllRoles:
            case Kind::AllFunctions:
                return Resource{.kind = r.kind};
            case Kind::Keyspace:
            case Kind::KeyspaceFunctions:
                return Resource{.kind = r.kind, .keyspace = AutoString8(ks)};
            case Kind::Role:
                return Resource{.kind = r.kind, .name = AutoString8(r.name.table_name)};
            case Kind::Table:
            case Kind::Function: {
                if (ks.length == 0) {
                    return {};
                }
                Resource out{.kind = r.kind, .keyspace = AutoString8(ks), .name = AutoString8(r.name.table_name)};
                for (U64 i = 0; i < r.arguments.length; i++) {
                    out.arguments += i > 0 ? ", " : "";
                    append_ast_type(out.arguments, r.arguments[i]);
                }
                return out;
            }
        }
        return {};
    }

    // ========================================================================
    // stored roles and permissions
    // ========================================================================
    struct Role {
        AutoString8               name;
        bool                      can_login = false;
        bool                      superuser = false;
        DynamicArray<AutoString8> member_of;
        Optional<AutoString8>     salted_hash;
    };

    static ColumnValue text(String8 s) {
        return ColumnValue{AutoString8(s)};
    }

    static ColumnValue flag(bool b) {
        return ColumnValue{U8(b)};
    }

    static bool read_flag(const ColumnValue& v) {
        return type_matches_tag<U8>(v) && get<U8>(v) != 0;
    }

    static DynamicArray<AutoString8> read_text_set(ColumnValue& v) {
        DynamicArray<AutoString8> out;
        if (type_matches_tag<DynamicSet<NestedColumnValue>>(v)) {
            for (NestedColumnValue& e : get<DynamicSet<NestedColumnValue>>(v)) {
                push_back(out, AutoString8(get<AutoString8>(e.value)));
            }
        }
        return out;
    }

    static ColumnValue text_set(TArrayView<const AutoString8> values) {
        if (values.length == 0) {
            return ColumnValue{Null{}};
        }
        DynamicSet<NestedColumnValue> set{};
        for (const AutoString8& v : values) {
            insert(set, NestedColumnValue{text(v)});
        }
        return ColumnValue{move(set)};
    }

    static bool contains(TArrayView<const AutoString8> values, String8 value) {
        for (const AutoString8& v : values) {
            if (String8(v) == value) {
                return true;
            }
        }
        return false;
    }

    static void remove_value(DynamicArray<AutoString8>& values, String8 value) {
        DynamicArray<AutoString8> kept;
        for (AutoString8& v : values) {
            if (String8(v) != value) {
                push_back(kept, move(v));
            }
        }
        values = move(kept);
    }

    static Role role_from_row(row_store::Row& row) {
        Role r{
            .name        = AutoString8(get<AutoString8>(row[R::role])),
            .can_login   = read_flag(row[R::can_login]),
            .superuser   = read_flag(row[R::is_superuser]),
            .member_of   = read_text_set(row[R::member_of]),
            .salted_hash = {},
        };
        if (type_matches_tag<AutoString8>(row[R::salted_hash])) {
            r.salted_hash = AutoString8(get<AutoString8>(row[R::salted_hash]));
        }
        return r;
    }

    static coroutine::Task<Optional<Role>> read_role(const schema::Schema& schema, pager::ReadHandle tx, String8 name) {
        const schema::Table& tbl          = schema::store::builtin_table(schema, R::TABLE);
        row_store::Row       key          = row_store::empty_row(tbl);
        key[R::role]                      = text(name);
        DynamicArray<row_store::Row> rows = co_await row_store::read_rows(tx, tbl, key);
        if (rows.length == 0) {
            co_return Optional<Role>{};
        }
        co_return role_from_row(rows[0]);
    }

    static coroutine::Task<DynamicArray<Role>> read_all_roles(const schema::Schema& schema, pager::ReadHandle tx) {
        DynamicArray<row_store::Row> rows = co_await row_store::read_all(tx, schema::store::builtin_table(schema, R::TABLE));
        DynamicArray<Role>           out;
        for (row_store::Row& row : rows) {
            push_back(out, role_from_row(row));
        }
        co_return out;
    }

    static coroutine::Task<void> write_role(const schema::Schema& schema, pager::WriteHandle tx, const Role& role) {
        const schema::Table& tbl = schema::store::builtin_table(schema, R::TABLE);
        row_store::Row       row = row_store::empty_row(tbl);
        row[R::role]             = text(role.name);
        row[R::can_login]        = flag(role.can_login);
        row[R::is_superuser]     = flag(role.superuser);
        row[R::member_of]        = text_set(TArrayView<const AutoString8>{role.member_of.ptr, role.member_of.length});
        row[R::salted_hash]      = role.salted_hash ? text(*role.salted_hash) : ColumnValue{Null{}};
        co_await row_store::put_row(tx, tbl, row);
    }

    static coroutine::Task<void> delete_role_row(const schema::Schema& schema, pager::WriteHandle tx, String8 name) {
        const schema::Table& tbl = schema::store::builtin_table(schema, R::TABLE);
        row_store::Row       key = row_store::empty_row(tbl);
        key[R::role]             = text(name);
        co_await row_store::delete_rows(tx, tbl, key);
    }

    static U16 permission_bits(TArrayView<const AutoString8> names) {
        U16 bits = 0;
        for (const AutoString8& name : names) {
            for (U16 i = 0; i < permission::COUNT; i++) {
                bits |= U16(String8(name) == PERMISSION_NAMES[i]) << i;
            }
        }
        return bits;
    }

    static coroutine::Task<U16> read_permissions(const schema::Schema& schema, pager::ReadHandle tx, String8 role, String8 resource) {
        const schema::Table& tbl          = schema::store::builtin_table(schema, P::TABLE);
        row_store::Row       key          = row_store::empty_row(tbl);
        key[P::role]                      = text(role);
        key[P::resource]                  = text(resource);
        DynamicArray<row_store::Row> rows = co_await row_store::read_rows(tx, tbl, key, 1);
        if (rows.length == 0) {
            co_return U16(0);
        }
        DynamicArray<AutoString8> names = read_text_set(rows[0][P::permissions]);
        co_return permission_bits(TArrayView<const AutoString8>{names.ptr, names.length});
    }

    static coroutine::Task<void> write_permissions(const schema::Schema& schema, pager::WriteHandle tx, String8 role, String8 resource, U16 bits) {
        const schema::Table& tbl = schema::store::builtin_table(schema, P::TABLE);
        row_store::Row       row = row_store::empty_row(tbl);
        row[P::role]             = text(role);
        row[P::resource]         = text(resource);
        if (bits == 0) {
            co_await row_store::delete_rows(tx, tbl, row, 1);
            co_return;
        }
        DynamicArray<AutoString8> names;
        for (U16 i = 0; i < permission::COUNT; i++) {
            if (bits & (1 << i)) {
                push_back(names, AutoString8(PERMISSION_NAMES[i]));
            }
        }
        row[P::permissions] = text_set(TArrayView<const AutoString8>{names.ptr, names.length});
        co_await row_store::put_row(tx, tbl, row);
    }

    // Removes every permission held on the resources `matches` accepts, by any role.
    template<typename Matches>
    static coroutine::Task<void> remove_permissions_on(const schema::Schema& schema, pager::WriteHandle tx, Matches matches) {
        const schema::Table&         tbl  = schema::store::builtin_table(schema, P::TABLE);
        DynamicArray<row_store::Row> rows = co_await row_store::read_all(tx, tbl);
        for (row_store::Row& row : rows) {
            if (matches(String8(get<AutoString8>(row[P::resource])))) {
                co_await row_store::delete_rows(tx, tbl, row, 1);
            }
        }
    }

    static bool has_prefix(String8 text, String8 prefix) {
        return text.length >= prefix.length && String8(text.data, prefix.length) == prefix;
    }

    // ========================================================================
    // principals
    // ========================================================================
    // A role with every role granted to it, directly or through others.
    struct Principal {
        AutoString8               name;
        DynamicArray<AutoString8> roles;
        bool                      superuser = false;
    };

    // `recursive` false takes only the roles granted to `name` directly. Names of roles that no
    // longer exist are skipped.
    static coroutine::Task<Principal> load_principal(const schema::Schema& schema, pager::ReadHandle tx, String8 name, bool recursive = true) {
        Principal                 p{.name = AutoString8(name), .roles = {}, .superuser = false};
        DynamicArray<AutoString8> pending;
        push_back(pending, AutoString8(name));
        for (U64 depth = 0; pending.length > 0; depth++) {
            DynamicArray<AutoString8> next;
            for (const AutoString8& role_name : pending) {
                if (contains(TArrayView<const AutoString8>{p.roles.ptr, p.roles.length}, role_name)) {
                    continue;
                }
                Optional<Role> role = co_await read_role(schema, tx, role_name);
                if (!role) {
                    continue;
                }
                push_back(p.roles, AutoString8(role_name));
                p.superuser = p.superuser || role->superuser;
                if (recursive || depth == 0) {
                    for (AutoString8& granted : role->member_of) {
                        push_back(next, move(granted));
                    }
                }
            }
            pending = move(next);
        }
        co_return p;
    }

    static bool holds(const Principal& p, String8 role) {
        return contains(TArrayView<const AutoString8>{p.roles.ptr, p.roles.length}, role);
    }

    static coroutine::Task<bool> has_permission(const schema::Schema& schema, pager::ReadHandle tx, const Principal& p, U16 permission, const Resource& resource) {
        if (p.superuser) {
            co_return true;
        }
        for (Optional<Resource> r = resource; r; r = parent(*r)) {
            AutoString8 key = resource_key(*r);
            for (const AutoString8& role : p.roles) {
                if (co_await read_permissions(schema, tx, role, key) & permission) {
                    co_return true;
                }
            }
        }
        co_return false;
    }

    static Failure unauthorized(AutoString8 message) {
        return {.kind = FailureKind::Unauthorized, .message = move(message)};
    }

    static Failure missing_permission(const Principal& p, U16 permission, const Resource& resource) {
        return unauthorized(AutoString8("User ") + p.name + " has no " + PERMISSION_NAMES[bit_count_trailing_zeros(permission)] + " permission on " + resource_display(resource) + " or any of its parents");
    }

    // Statements that manage roles report a missing permission without naming it, as Cassandra does.
    static coroutine::Task<Optional<Failure>> ensure_role_management(const schema::Schema& schema, pager::ReadHandle tx, const Principal& p, U16 permission, const Resource& resource) {
        if (co_await has_permission(schema, tx, p, permission, resource)) {
            co_return Optional<Failure>{};
        }
        co_return unauthorized(AutoString8("User ") + p.name + " does not have sufficient privileges to perform the requested operation");
    }

    static coroutine::Task<Optional<Failure>> ensure(const schema::Schema& schema, pager::ReadHandle tx, const Principal& p, U16 permission, const Resource& resource) {
        if (co_await has_permission(schema, tx, p, permission, resource)) {
            co_return Optional<Failure>{};
        }
        co_return missing_permission(p, permission, resource);
    }

    // ========================================================================
    // authorization of statements
    // ========================================================================
    struct Check {
        U16      permission;
        Resource resource;
    };

    // Built-in keyspaces other than system_auth are readable by every role, and clients cannot
    // write to them beyond what name resolution allows.
    static bool needs_check(const schema::Schema& schema, String8 keyspace) {
        if (keyspace == String8("system_auth")) {
            return true;
        }
        schema::Keyspace* ks = schema::read_keyspace(schema, keyspace).value;
        return ks == nullptr || !ks->builtin;
    }

    static void require(DynamicArray<Check>& checks, const schema::Schema& schema, U16 permission, Kind kind, String8 keyspace, String8 name = "") {
        if (keyspace.length == 0 || !needs_check(schema, keyspace)) {
            return;
        }
        push_back(checks, Check{
                              .permission = permission, .resource = Resource{.kind = kind, .keyspace = AutoString8(keyspace), .name = AutoString8(name)}
        });
    }

    static void require_table(DynamicArray<Check>& checks, const schema::Schema& schema, U16 permission, const TableName& table, String8 keyspace) {
        require(checks, schema, permission, Kind::Table, statement_keyspace(table.keyspace_name, keyspace), table.table_name);
    }

    static void require_modification(DynamicArray<Check>& checks, const schema::Schema& schema, const TableName& table, bool conditional, String8 keyspace) {
        require_table(checks, schema, permission::MODIFY, table, keyspace);
        if (conditional) {
            require_table(checks, schema, permission::SELECT, table, keyspace);
        }
    }

    // What `stmt` needs, in the order Cassandra checks it.
    static void requirements(DynamicArray<Check>& checks, const schema::Schema& schema, String8 keyspace, const Statement& statement) {
        visit(statement.value, [&]<typename T>(const T& stmt) {
            if constexpr (SameAs<T, Select>) {
                require_table(checks, schema, permission::SELECT, stmt.from, keyspace);
            } else if constexpr (SameAs<T, Insert>) {
                require_modification(checks, schema, stmt.table, stmt.if_not_exists, keyspace);
            } else if constexpr (SameAs<T, Update> || SameAs<T, Delete>) {
                require_modification(checks, schema, stmt.table, stmt.if_.has_value(), keyspace);
            } else if constexpr (SameAs<T, Batch>) {
                for (const Batch::ModificationStatement& child : stmt.statements) {
                    visit(child.value, [&]<typename C>(const C& s) {
                        if constexpr (SameAs<C, Insert>) {
                            require_modification(checks, schema, s.table, s.if_not_exists, keyspace);
                        } else {
                            require_modification(checks, schema, s.table, s.if_.has_value(), keyspace);
                        }
                    });
                }
            } else if constexpr (SameAs<T, TruncateTable>) {
                require_table(checks, schema, permission::MODIFY, stmt.table, keyspace);
            } else if constexpr (SameAs<T, CreateKeyspace>) {
                push_back(checks, Check{.permission = permission::CREATE, .resource = Resource{.kind = Kind::AllKeyspaces}});
            } else if constexpr (SameAs<T, AlterKeyspace>) {
                require(checks, schema, permission::ALTER, Kind::Keyspace, stmt.keyspace);
            } else if constexpr (SameAs<T, DropKeyspace>) {
                require(checks, schema, permission::DROP, Kind::Keyspace, stmt.keyspace);
            } else if constexpr (SameAs<T, CreateTable>) {
                require(checks, schema, permission::CREATE, Kind::Keyspace, statement_keyspace(stmt.name.keyspace_name, keyspace));
            } else if constexpr (SameAs<T, AlterTable>) {
                require_table(checks, schema, permission::ALTER, stmt.table, keyspace);
            } else if constexpr (SameAs<T, DropTable>) {
                require_table(checks, schema, permission::DROP, stmt.table, keyspace);
            } else if constexpr (SameAs<T, CreateIndex>) {
                require_table(checks, schema, permission::ALTER, stmt.table, keyspace);
            } else if constexpr (SameAs<T, DropIndex>) {
                String8           ks_name = statement_keyspace(stmt.index_name.keyspace_name, keyspace);
                schema::Keyspace* ks      = schema::read_keyspace(schema, ks_name).value;
                if (ks != nullptr) {
                    for (schema::Table& tbl : ks->tbls) {
                        if (schema::read_index(tbl, stmt.index_name.table_name).error == schema::Error::None) {
                            require(checks, schema, permission::ALTER, Kind::Table, ks_name, tbl.name);
                            break;
                        }
                    }
                }
            } else if constexpr (SameAs<T, CreateType>) {
                require(checks, schema, permission::CREATE, Kind::Keyspace, statement_keyspace(stmt.name.keyspace_name, keyspace));
            } else if constexpr (SameAs<T, AlterType>) {
                require(checks, schema, permission::ALTER, Kind::Keyspace, statement_keyspace(stmt.name.keyspace_name, keyspace));
            } else if constexpr (SameAs<T, DropType>) {
                require(checks, schema, permission::DROP, Kind::Keyspace, statement_keyspace(stmt.name.keyspace_name, keyspace));
            }
        });
    }

    coroutine::Task<Optional<Failure>> authorize(const schema::Schema& schema, pager::ReadHandle tx, String8 user, String8 keyspace, const Statement& statement) {
        DynamicArray<Check> checks;
        requirements(checks, schema, keyspace, statement);
        if (checks.length == 0) {
            co_return Optional<Failure>{};
        }
        Principal p = co_await load_principal(schema, tx, user);
        for (const Check& check : checks) {
            if (Optional<Failure> failure = co_await ensure(schema, tx, p, check.permission, check.resource)) {
                co_return failure;
            }
        }
        co_return Optional<Failure>{};
    }

    coroutine::Task<void> update_permissions(const schema::Schema& schema, pager::WriteHandle tx, Optional<String8> user, String8 keyspace, const Statement& statement) {
        Optional<Resource> created;
        visit(statement.value, [&]<typename T>(const T& stmt) {
            if constexpr (SameAs<T, CreateKeyspace>) {
                created = Resource{.kind = Kind::Keyspace, .keyspace = AutoString8(stmt.name)};
            } else if constexpr (SameAs<T, CreateTable>) {
                created = Resource{.kind = Kind::Table, .keyspace = AutoString8(statement_keyspace(stmt.name.keyspace_name, keyspace)), .name = AutoString8(stmt.name.table_name)};
            }
        });
        if (created && user) {
            co_await write_permissions(schema, tx, *user, resource_key(*created), applicable_permissions(created->kind));
            co_return;
        }
        if (type_matches_tag<DropKeyspace>(statement.value)) {
            const DropKeyspace& drop      = get<DropKeyspace>(statement.value);
            AutoString8         data      = AutoString8("data/") + drop.keyspace;
            AutoString8         functions = AutoString8("functions/") + drop.keyspace;
            co_await remove_permissions_on(schema, tx, [&](String8 key) {
                return key == String8(data) || has_prefix(key, String8(data + "/")) || key == String8(functions) || has_prefix(key, String8(functions + "/"));
            });
        } else if (type_matches_tag<DropTable>(statement.value)) {
            const DropTable& drop = get<DropTable>(statement.value);
            AutoString8      key  = resource_key(Resource{.kind = Kind::Table, .keyspace = AutoString8(statement_keyspace(drop.table.keyspace_name, keyspace)), .name = AutoString8(drop.table.table_name)});
            co_await remove_permissions_on(schema, tx, [&](String8 k) { return k == String8(key); });
        }
    }

    // ========================================================================
    // role statements
    // ========================================================================
    static Failure syntax_error(AutoString8 message) {
        return {.kind = FailureKind::SyntaxError, .message = move(message)};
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

    struct RoleOptions {
        Optional<AutoString8> salted_hash;
        Optional<bool>        login;
        Optional<bool>        superuser;
        bool                  password = false; // a password or hash is set
    };

    static ExpandTaggedUnion<TypeList<RoleOptions, Failure>> read_options(TArrayView<const RoleOption> options) {
        U8 seen = 0;
        for (const RoleOption& o : options) {
            U8 bit = U8(1 << U8(o.kind));
            if (seen & bit) {
                return syntax_error(AutoString8("Multiple definition for property ") + option_name(o.kind));
            }
            seen |= bit;
        }
        if ((seen & (1 << U8(RoleOption::Kind::Password))) && (seen & (1 << U8(RoleOption::Kind::HashedPassword)))) {
            return invalid(String8("Options 'password' and 'hashed password' are mutually exclusive"));
        }
        RoleOptions out;
        for (const RoleOption& o : options) {
            switch (o.kind) {
                case RoleOption::Kind::Password:
                    out.salted_hash = password::hash(o.text);
                    out.password    = true;
                    break;
                case RoleOption::Kind::HashedPassword:
                    if (!password::is_hash(o.text)) {
                        return invalid(String8("Invalid hashed password value"));
                    }
                    out.salted_hash = AutoString8(o.text);
                    out.password    = true;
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

    static AutoString8 role_noun(bool user_syntax, String8 name) {
        return AutoString8(user_syntax ? "User " : "") + name;
    }

    // Who runs a role statement; without authentication, a superuser.
    static coroutine::Task<Principal> actor_of(const schema::Schema& schema, pager::ReadHandle tx, Optional<String8> user) {
        if (!user) {
            co_return Principal{.name = {}, .roles = {}, .superuser = true};
        }
        co_return co_await load_principal(schema, tx, *user);
    }

    static coroutine::Task<ExecutionResult> run(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, bool authenticated, String8, RowSink, const CreateRole& stmt) {
        if (stmt.name.length == 0) {
            co_return invalid(String8("Role name can't be an empty string"));
        }
        auto options = read_options(TArrayView<const RoleOption>{stmt.options.ptr, stmt.options.length});
        if (type_matches_tag<Failure>(options)) {
            co_return move(get<Failure>(options));
        }
        RoleOptions& opts = get<RoleOptions>(options);
        if (Optional<Failure> f = co_await ensure_role_management(schema, tx, actor, permission::CREATE, Resource{.kind = Kind::AllRoles})) {
            co_return move(*f);
        }
        if ((opts.superuser ? *opts.superuser : false) && !actor.superuser) {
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
            .can_login   = (opts.login ? *opts.login : stmt.user_syntax),
            .superuser   = (opts.superuser ? *opts.superuser : false),
            .member_of   = {},
            .salted_hash = move(opts.salted_hash),
        };
        co_await write_role(schema, tx, role);
        if (authenticated) {
            co_await write_permissions(schema, tx, actor.name, resource_key(Resource{.kind = Kind::Role, .name = AutoString8(stmt.name)}), ROLE_PERMISSIONS);
        }
        co_return Done{};
    }

    static coroutine::Task<ExecutionResult> run(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, bool, String8, RowSink, const AlterRole& stmt) {
        auto options = read_options(TArrayView<const RoleOption>{stmt.options.ptr, stmt.options.length});
        if (type_matches_tag<Failure>(options)) {
            co_return move(get<Failure>(options));
        }
        RoleOptions& opts = get<RoleOptions>(options);
        if (opts.superuser) {
            if (holds(actor, stmt.name)) {
                co_return unauthorized(AutoString8("You aren't allowed to alter your own superuser status or that of a role granted to you"));
            }
            if (!actor.superuser) {
                co_return unauthorized(AutoString8("Only superusers are allowed to alter superuser status"));
            }
        }
        if (!actor.superuser) {
            if (String8(actor.name) == String8(stmt.name)) {
                for (const RoleOption& o : stmt.options) {
                    if (o.kind != RoleOption::Kind::Password && o.kind != RoleOption::Kind::HashedPassword) {
                        co_return unauthorized(AutoString8("You aren't allowed to alter ") + option_name(o.kind));
                    }
                }
            } else if (Optional<Failure> f = co_await ensure_role_management(schema, tx, actor, permission::ALTER, Resource{.kind = Kind::Role, .name = AutoString8(stmt.name)})) {
                co_return move(*f);
            }
        }
        Optional<Role> role = co_await read_role(schema, tx, stmt.name);
        if (!role) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return invalid(role_noun(stmt.user_syntax, stmt.name) + " doesn't exist");
        }
        if (role->superuser && !actor.superuser) {
            co_return unauthorized(AutoString8("Only superusers are allowed to alter superuser status"));
        }
        if (opts.password) {
            role->salted_hash = move(opts.salted_hash);
        }
        role->can_login = (opts.login ? *opts.login : role->can_login);
        role->superuser = (opts.superuser ? *opts.superuser : role->superuser);
        co_await write_role(schema, tx, *role);
        co_return Done{};
    }

    static coroutine::Task<ExecutionResult> run(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, bool authenticated, String8, RowSink, const DropRole& stmt) {
        Resource resource{.kind = Kind::Role, .name = AutoString8(stmt.name)};
        if (Optional<Failure> f = co_await ensure_role_management(schema, tx, actor, permission::DROP, resource)) {
            co_return move(*f);
        }
        if (authenticated && String8(actor.name) == String8(stmt.name)) {
            co_return invalid(String8("Cannot DROP primary role for current login"));
        }
        Optional<Role> role = co_await read_role(schema, tx, stmt.name);
        if (!role) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return invalid(role_noun(stmt.user_syntax, stmt.name) + " doesn't exist");
        }
        if (role->superuser && !actor.superuser) {
            co_return unauthorized(AutoString8("Only superusers can drop a role with superuser status"));
        }
        co_await delete_role_row(schema, tx, stmt.name);
        for (Role& other : co_await read_all_roles(schema, tx)) {
            if (contains(TArrayView<const AutoString8>{other.member_of.ptr, other.member_of.length}, stmt.name)) {
                remove_value(other.member_of, stmt.name);
                co_await write_role(schema, tx, other);
            }
        }
        const schema::Table& tbl = schema::store::builtin_table(schema, P::TABLE);
        row_store::Row       key = row_store::empty_row(tbl);
        key[P::role]             = text(stmt.name);
        co_await row_store::delete_rows(tx, tbl, key);
        AutoString8 role_key = resource_key(resource);
        co_await remove_permissions_on(schema, tx, [&](String8 k) { return k == String8(role_key); });
        co_return Done{};
    }

    static coroutine::Task<ExecutionResult> run(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, bool, String8, RowSink, const RoleGrant& stmt) {
        if (Optional<Failure> f = co_await ensure_role_management(schema, tx, actor, permission::AUTHORIZE, Resource{.kind = Kind::Role, .name = AutoString8(stmt.role)})) {
            co_return move(*f);
        }
        for (String8 name : {String8(stmt.role), String8(stmt.grantee)}) {
            if (!co_await read_role(schema, tx, name)) {
                co_return invalid(AutoString8(name) + " doesn't exist");
            }
        }
        Role grantee = *co_await read_role(schema, tx, stmt.grantee);
        if (stmt.revoke) {
            if (!contains(TArrayView<const AutoString8>{grantee.member_of.ptr, grantee.member_of.length}, stmt.role)) {
                co_return invalid(AutoString8(stmt.grantee) + " is not a member of " + stmt.role);
            }
            remove_value(grantee.member_of, stmt.role);
        } else {
            if (holds(co_await load_principal(schema, tx, stmt.grantee), stmt.role)) {
                co_return invalid(AutoString8(stmt.grantee) + " is a member of " + stmt.role);
            }
            if (holds(co_await load_principal(schema, tx, stmt.role), stmt.grantee)) {
                co_return invalid(AutoString8(stmt.role) + " is a member of " + stmt.grantee);
            }
            push_back(grantee.member_of, AutoString8(stmt.role));
        }
        co_await write_role(schema, tx, grantee);
        co_return Done{};
    }

    static coroutine::Task<bool> resource_exists(const schema::Schema& schema, pager::ReadHandle tx, const Resource& r) {
        switch (r.kind) {
            case Kind::AllKeyspaces:
            case Kind::AllRoles:
            case Kind::AllFunctions:
                co_return true;
            case Kind::Keyspace:
            case Kind::KeyspaceFunctions:
                co_return schema::read_keyspace(schema, r.keyspace).value != nullptr;
            case Kind::Table: {
                schema::Keyspace*         ks = schema::read_keyspace(schema, r.keyspace).value;
                co_return ks != nullptr&& schema::read_table(*ks, r.name).value != nullptr;
            }
            case Kind::Role:
                co_return (co_await read_role(schema, tx, r.name)).has_value();
            case Kind::Function:
                co_return false;
        }
        co_return false;
    }

    static coroutine::Task<ExecutionResult> run(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, bool, String8 keyspace, RowSink, const PermissionGrant& stmt) {
        Optional<Resource> resolved = resolve_resource(stmt.resource, keyspace);
        if (!resolved) {
            co_return no_keyspace_specified();
        }
        const Resource& resource = *resolved;
        U16             bits     = stmt.all ? applicable_permissions(resource.kind) : stmt.permissions;
        if (Optional<Failure> f = co_await ensure(schema, tx, actor, permission::AUTHORIZE, resource)) {
            co_return move(*f);
        }
        for (U16 i = 0; i < permission::COUNT; i++) {
            if (bits & (1 << i)) {
                if (Optional<Failure> f = co_await ensure(schema, tx, actor, U16(1 << i), resource)) {
                    co_return move(*f);
                }
            }
        }
        if (bits & ~applicable_permissions(resource.kind)) {
            co_return invalid(AutoString8("Resource type ") + resource_type_name(resource.kind) + " does not support any of the requested permissions");
        }
        if (!co_await resource_exists(schema, tx, resource)) {
            co_return invalid(resource_display(resource) + " doesn't exist");
        }
        if (!co_await read_role(schema, tx, stmt.grantee)) {
            co_return invalid(AutoString8("Role ") + stmt.grantee + " doesn't exist");
        }
        AutoString8 key     = resource_key(resource);
        U16         current = co_await read_permissions(schema, tx, stmt.grantee, key);
        co_await write_permissions(schema, tx, stmt.grantee, key, stmt.revoke ? U16(current & ~bits) : U16(current | bits));
        co_return Done{};
    }

    // @todo common sort
    // Whether `actor` may see the roles granted to `role` and its permissions.
    static coroutine::Task<bool> may_describe(const schema::Schema& schema, pager::ReadHandle tx, const Principal& actor, String8 role) {
        co_return holds(actor, role) || co_await has_permission(schema, tx, actor, permission::DESCRIBE, Resource{.kind = Kind::Role, .name = AutoString8(role)});
    }

    static coroutine::Task<ExecutionResult> run(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, bool, String8, RowSink sink, const ListRoles& stmt) {
        DynamicArray<AutoString8> names;
        // @note authorized before the role is looked up, so the answer does not reveal whether it exists
        if (stmt.of) {
            if (!co_await may_describe(schema, tx, actor, *stmt.of)) {
                co_return unauthorized(AutoString8("You are not authorized to view roles granted to ") + *stmt.of);
            }
            if (!co_await read_role(schema, tx, *stmt.of)) {
                co_return invalid(AutoString8(*stmt.of) + " doesn't exist");
            }
            names = (co_await load_principal(schema, tx, *stmt.of, stmt.recursive)).roles;
        } else if (co_await has_permission(schema, tx, actor, permission::DESCRIBE, Resource{.kind = Kind::AllRoles})) {
            for (Role& role : co_await read_all_roles(schema, tx)) {
                push_back(names, move(role.name));
            }
        } else {
            names = (co_await load_principal(schema, tx, actor.name, stmt.recursive)).roles;
        }
        sort::sort<AutoString8, U64>(names, [](const AutoString8& a, const AutoString8& b) { return String8(a) < String8(b); });

        type::Type         text_type      = type::create_basic(type::Basic::text);
        type::Type         bool_type      = type::create_basic(type::Basic::boolean);
        const ResultColumn role_columns[] = {
            {.name = AutoString8("role"), .type = text_type},
            {.name = AutoString8("super"), .type = bool_type},
            {.name = AutoString8("login"), .type = bool_type},
            {.name = AutoString8("options"), .type = type::create_map(type::Basic::text, type::Basic::text)},
            {.name = AutoString8("datacenters"), .type = text_type},
        };
        const ResultColumn user_columns[] = {
            {       .name = AutoString8("name"), .type = text_type},
            {      .name = AutoString8("super"), .type = bool_type},
            {.name = AutoString8("datacenters"), .type = text_type},
        };
        sink.begin(sink.context, ResultSpec{
                                     .keyspace = "system_auth", .table = stmt.user_syntax ? String8("users") : String8("roles"), .columns = stmt.user_syntax ? TArrayView<const ResultColumn>{user_columns, 3}
                                                    : TArrayView<const ResultColumn>{role_columns, 5}
        });
        U64 count = 0;
        for (const AutoString8& name : names) {
            Optional<Role> role = co_await read_role(schema, tx, name);
            if (!role || (stmt.user_syntax && !role->can_login)) {
                continue;
            }
            if (stmt.user_syntax) {
                ColumnValue values[] = {text(name), flag(role->superuser), text("ALL")};
                sink.row(sink.context, TArrayView<const ColumnValue>{values, 3});
            } else {
                ColumnValue values[] = {text(name), flag(role->superuser), flag(role->can_login), ColumnValue{DynamicMap<NestedColumnValue, NestedColumnValue>{}}, text("ALL")};
                sink.row(sink.context, TArrayView<const ColumnValue>{values, 5});
            }
            count++;
        }
        co_return Rows{.count = count};
    }

    struct PermissionRow {
        AutoString8 role;
        AutoString8 resource_key;
        Resource    resource;
        U16         permission;
    };

    static bool permission_row_less(const PermissionRow& a, const PermissionRow& b) {
        if (String8(a.role) != String8(b.role)) {
            return String8(a.role) < String8(b.role);
        }
        if (String8(a.resource_key) != String8(b.resource_key)) {
            return String8(a.resource_key) < String8(b.resource_key);
        }
        return a.permission < b.permission;
    }

    static coroutine::Task<ExecutionResult> run(const schema::Schema& schema, pager::WriteHandle tx, const Principal& actor, bool, String8 keyspace, RowSink sink, const ListPermissions& stmt) {
        bool allowed = stmt.of ? co_await may_describe(schema, tx, actor, *stmt.of) : co_await has_permission(schema, tx, actor, permission::DESCRIBE, Resource{.kind = Kind::AllRoles});
        if (!allowed) {
            co_return unauthorized(stmt.of ? AutoString8("You are not authorized to view ") + *stmt.of + "'s permissions" : AutoString8("You are not authorized to view everyone's permissions"));
        }
        Optional<Resource> resource;
        if (stmt.resource) {
            resource = resolve_resource(*stmt.resource, keyspace);
            if (!resource) {
                co_return no_keyspace_specified();
            }
            if (!co_await resource_exists(schema, tx, *resource)) {
                co_return invalid(resource_display(*resource) + " doesn't exist");
            }
        }
        Optional<Principal> of;
        if (stmt.of) {
            if (!co_await read_role(schema, tx, *stmt.of)) {
                co_return invalid(AutoString8(*stmt.of) + " doesn't exist");
            }
            of = co_await load_principal(schema, tx, *stmt.of, stmt.recursive);
            if (!stmt.recursive) {
                of->roles = {};
                push_back(of->roles, AutoString8(*stmt.of));
            }
        }
        DynamicArray<AutoString8> resource_keys;
        for (Optional<Resource> r = resource; r; r = stmt.recursive ? parent(*r) : Optional<Resource>{}) {
            push_back(resource_keys, resource_key(*r));
        }
        U16 wanted = stmt.all ? U16((1 << permission::COUNT) - 1) : stmt.permissions;

        DynamicArray<row_store::Row> rows = co_await row_store::read_all(tx, schema::store::builtin_table(schema, P::TABLE));
        DynamicArray<PermissionRow>  out;
        for (row_store::Row& row : rows) {
            String8 role = get<AutoString8>(row[P::role]);
            String8 key  = get<AutoString8>(row[P::resource]);
            if (of && !holds(*of, role)) {
                continue;
            }
            if (resource && !contains(TArrayView<const AutoString8>{resource_keys.ptr, resource_keys.length}, key)) {
                continue;
            }
            Optional<Resource> parsed = parse_resource_key(key);
            if (!parsed) {
                continue;
            }
            DynamicArray<AutoString8> names = read_text_set(row[P::permissions]);
            U16                       bits  = permission_bits(TArrayView<const AutoString8>{names.ptr, names.length}) & wanted;
            for (U16 i = 0; i < permission::COUNT; i++) {
                if (bits & (1 << i)) {
                    push_back(out, PermissionRow{.role = AutoString8(role), .resource_key = AutoString8(key), .resource = *parsed, .permission = i});
                }
            }
        }
        sort::sort<PermissionRow, U64>(out, permission_row_less);
        type::Type         text_type = type::create_basic(type::Basic::text);
        const ResultColumn columns[] = {
            {      .name = AutoString8("role"), .type = text_type},
            {  .name = AutoString8("username"), .type = text_type},
            {  .name = AutoString8("resource"), .type = text_type},
            {.name = AutoString8("permission"), .type = text_type},
        };
        sink.begin(sink.context, ResultSpec{
                                     .keyspace = "system_auth", .table = "permissions", .columns = TArrayView<const ResultColumn>{columns, 4}
        });
        for (const PermissionRow& row : out) {
            ColumnValue values[] = {text(row.role), text(row.role), text(resource_display(row.resource)), text(PERMISSION_NAMES[row.permission])};
            sink.row(sink.context, TArrayView<const ColumnValue>{values, 4});
        }
        co_return Rows{.count = out.length};
    }

    coroutine::Task<ExecutionResult> execute_role_statement(const schema::Schema& schema, pager::WriteHandle tx, Optional<String8> user, String8 keyspace, RowSink sink, const Statement& statement) {
        Principal actor = co_await actor_of(schema, tx, user);
        co_return co_await visit(statement.value, [&]<typename T>(const T& stmt) -> coroutine::Task<ExecutionResult> {
            if constexpr (IsInTypeList<T, TypeList<CreateRole, AlterRole, DropRole, RoleGrant, PermissionGrant, ListRoles, ListPermissions>>) {
                co_return co_await run(schema, tx, actor, user.has_value(), keyspace, sink, stmt);
            } else {
                co_return server_error("not a role statement");
            }
        });
    }

    // ========================================================================
    // login
    // ========================================================================
    coroutine::Task<bool> authenticate(const schema::Schema& schema, pager::ReadHandle tx, String8 role, String8 pass) {
        Optional<Role>                                  r = co_await read_role(schema, tx, role);
        co_return r && r->can_login && r->salted_hash&& password::verify(pass, *r->salted_hash);
    }

    coroutine::Task<bool> create_superuser_if_missing(const schema::Schema& schema, pager::WriteHandle tx, String8 role, String8 pass) {
        if (co_await read_role(schema, tx, role)) {
            co_return false;
        }
        co_await write_role(schema, tx, Role{.name = AutoString8(role), .can_login = true, .superuser = true, .member_of = {}, .salted_hash = password::hash(pass)});
        co_return true;
    }
}
