module cql.engine.auth.resource;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine.execute.name_resolution;
import cql.language.statements;
import cql.language.types;

namespace cql::engine::auth {
    static const String8 PERMISSION_NAMES[permission::COUNT] = {
        "CREATE", "ALTER", "DROP", "SELECT", "MODIFY", "AUTHORIZE", "DESCRIBE", "EXECUTE", "UNMASK", "SELECT_MASKED"
    };

    constexpr U16 DATA_PERMISSIONS          = permission::CREATE | permission::ALTER | permission::DROP | permission::SELECT | permission::MODIFY | permission::AUTHORIZE | permission::UNMASK | permission::SELECT_MASKED;
    constexpr U16 TABLE_PERMISSIONS         = DATA_PERMISSIONS & ~permission::CREATE;
    constexpr U16 ALL_ROLES_PERMISSIONS     = permission::CREATE | permission::ALTER | permission::DROP | permission::AUTHORIZE | permission::DESCRIBE;
    constexpr U16 ROLE_PERMISSIONS          = ALL_ROLES_PERMISSIONS & ~permission::CREATE;
    constexpr U16 ALL_FUNCTIONS_PERMISSIONS = permission::CREATE | permission::ALTER | permission::DROP | permission::AUTHORIZE | permission::EXECUTE;
    constexpr U16 FUNCTION_PERMISSIONS      = ALL_FUNCTIONS_PERMISSIONS & ~permission::CREATE;

    Resource all_keyspaces() {
        return {.kind = ResourceKind::AllKeyspaces};
    }

    Resource keyspace_resource(String8 keyspace) {
        return {.kind = ResourceKind::Keyspace, .keyspace = AutoString8(keyspace)};
    }

    Resource table_resource(String8 keyspace, String8 table) {
        return {.kind = ResourceKind::Table, .keyspace = AutoString8(keyspace), .name = AutoString8(table)};
    }

    Resource all_roles() {
        return {.kind = ResourceKind::AllRoles};
    }

    Resource role_resource(String8 role) {
        return {.kind = ResourceKind::Role, .name = AutoString8(role)};
    }

    Resource keyspace_functions(String8 keyspace) {
        return {.kind = ResourceKind::KeyspaceFunctions, .keyspace = AutoString8(keyspace)};
    }

    String8 permission_name(U16 bit) {
        assert_true(bit < permission::COUNT, "a permission's bit");
        return PERMISSION_NAMES[bit];
    }

    Optional<Resource> resolve_resource(const AuthResource& r, String8 session_keyspace) {
        String8 ks = statement_keyspace(r.name.keyspace_name, session_keyspace);
        switch (r.kind) {
            case ResourceKind::AllKeyspaces:
            case ResourceKind::AllRoles:
            case ResourceKind::AllFunctions:
                return Resource{.kind = r.kind};
            case ResourceKind::Keyspace:
            case ResourceKind::KeyspaceFunctions:
                return Resource{.kind = r.kind, .keyspace = AutoString8(ks)};
            case ResourceKind::Role:
                return Resource{.kind = r.kind, .name = AutoString8(r.name.table_name)};
            case ResourceKind::Table:
            case ResourceKind::Function: {
                if (ks.length == 0) {
                    return {};
                }
                Resource out{.kind = r.kind, .keyspace = AutoString8(ks), .name = AutoString8(r.name.table_name)};
                for (U64 i = 0; i < r.arguments.length; i++) {
                    out.arguments += i > 0 ? ", " : "";
                    out.arguments += plexdb::to_str(r.arguments[i]);
                }
                return out;
            }
        }
        return {};
    }

    U16 applicable_permissions(ResourceKind kind) {
        switch (kind) {
            case ResourceKind::AllKeyspaces:
            case ResourceKind::Keyspace:
                return DATA_PERMISSIONS;
            case ResourceKind::Table:
                return TABLE_PERMISSIONS;
            case ResourceKind::AllRoles:
                return ALL_ROLES_PERMISSIONS;
            case ResourceKind::Role:
                return ROLE_PERMISSIONS;
            case ResourceKind::AllFunctions:
            case ResourceKind::KeyspaceFunctions:
                return ALL_FUNCTIONS_PERMISSIONS;
            case ResourceKind::Function:
                return FUNCTION_PERMISSIONS;
        }
        return 0;
    }

    String8 type_name(ResourceKind kind) {
        switch (kind) {
            case ResourceKind::AllKeyspaces:
            case ResourceKind::Keyspace:
            case ResourceKind::Table:
                return "DataResource";
            case ResourceKind::AllRoles:
            case ResourceKind::Role:
                return "RoleResource";
            case ResourceKind::AllFunctions:
            case ResourceKind::KeyspaceFunctions:
            case ResourceKind::Function:
                return "FunctionResource";
        }
        return "";
    }

    AutoString8 to_key(const Resource& r) {
        switch (r.kind) {
            case ResourceKind::AllKeyspaces:
                return AutoString8("data");
            case ResourceKind::Keyspace:
                return AutoString8("data/") + r.keyspace;
            case ResourceKind::Table:
                return AutoString8("data/") + r.keyspace + "/" + r.name;
            case ResourceKind::AllRoles:
                return AutoString8("roles");
            case ResourceKind::Role:
                return AutoString8("roles/") + r.name;
            case ResourceKind::AllFunctions:
                return AutoString8("functions");
            case ResourceKind::KeyspaceFunctions:
                return AutoString8("functions/") + r.keyspace;
            case ResourceKind::Function:
                return AutoString8("functions/") + r.keyspace + "/" + r.name + "(" + r.arguments + ")";
        }
        return {};
    }

    Optional<Resource> parse_key(String8 key) {
        Optional<U64> first = find(key, '/');
        String8       head  = first ? slice(key, 0, *first) : key;
        if (head == String8("roles")) {
            return first ? Resource{.kind = ResourceKind::Role, .name = AutoString8(slice(key, *first + 1, key.length))} : Resource{.kind = ResourceKind::AllRoles};
        }
        bool data = head == String8("data");
        if (!data && head != String8("functions")) {
            return {};
        }
        if (!first) {
            return Resource{.kind = data ? ResourceKind::AllKeyspaces : ResourceKind::AllFunctions};
        }
        Optional<U64> second = find(key, '/', *first + 1);
        if (!second) {
            return Resource{.kind = data ? ResourceKind::Keyspace : ResourceKind::KeyspaceFunctions, .keyspace = AutoString8(slice(key, *first + 1, key.length))};
        }
        Resource r{.kind = ResourceKind::Table, .keyspace = AutoString8(slice(key, *first + 1, *second))};
        String8  rest = slice(key, *second + 1, key.length);
        if (data) {
            r.name = AutoString8(rest);
            return r;
        }
        Optional<U64> open = find(rest, '(');
        if (!open || rest.length == 0 || rest.data[rest.length - 1] != ')') {
            return {};
        }
        r.kind      = ResourceKind::Function;
        r.name      = AutoString8(slice(rest, 0, *open));
        r.arguments = AutoString8(slice(rest, *open + 1, rest.length - 1));
        return r;
    }

    AutoString8 display_name(const Resource& r) {
        switch (r.kind) {
            case ResourceKind::AllKeyspaces:
                return AutoString8("<all keyspaces>");
            case ResourceKind::Keyspace:
                return AutoString8("<keyspace ") + r.keyspace + ">";
            case ResourceKind::Table:
                return AutoString8("<table ") + r.keyspace + "." + r.name + ">";
            case ResourceKind::AllRoles:
                return AutoString8("<all roles>");
            case ResourceKind::Role:
                return AutoString8("<role ") + r.name + ">";
            case ResourceKind::AllFunctions:
                return AutoString8("<all functions>");
            case ResourceKind::KeyspaceFunctions:
                return AutoString8("<all functions in ") + r.keyspace + ">";
            case ResourceKind::Function:
                return AutoString8("<function ") + r.keyspace + "." + r.name + "(" + r.arguments + ")>";
        }
        return {};
    }

    Optional<Resource> parent(const Resource& r) {
        switch (r.kind) {
            case ResourceKind::Keyspace:
                return Resource{.kind = ResourceKind::AllKeyspaces};
            case ResourceKind::Table:
                return Resource{.kind = ResourceKind::Keyspace, .keyspace = AutoString8(r.keyspace)};
            case ResourceKind::Role:
                return Resource{.kind = ResourceKind::AllRoles};
            case ResourceKind::KeyspaceFunctions:
                return Resource{.kind = ResourceKind::AllFunctions};
            case ResourceKind::Function:
                return Resource{.kind = ResourceKind::KeyspaceFunctions, .keyspace = AutoString8(r.keyspace)};
            case ResourceKind::AllKeyspaces:
            case ResourceKind::AllRoles:
            case ResourceKind::AllFunctions:
                return {};
        }
        return {};
    }
}
