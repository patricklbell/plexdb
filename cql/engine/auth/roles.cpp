module;
#include <coroutine>

module cql.engine.auth.roles;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;
import plexdb.pager;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.auth.resource;
import cql.engine.schema;
import cql.engine.schema.builtin;
import cql.engine.schema.store;
import cql.engine.storage.row_store;
import cql.language.statements;
import cql.password;

using namespace cql::column_types;

namespace cql::engine::auth {
    using R = schema::builtin::system_auth::roles;
    using P = schema::builtin::system_auth::role_permissions;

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

    static ColumnValue text_set(const DynamicArray<AutoString8>& values) {
        if (values.length == 0) {
            return ColumnValue{Null{}};
        }
        DynamicSet<NestedColumnValue> set{};
        for (const AutoString8& v : values) {
            insert(set, NestedColumnValue{text(v)});
        }
        return ColumnValue{move(set)};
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

    coroutine::Task<Optional<Role>> read_role(const schema::Schema& schema, pager::ReadHandle tx, String8 name) {
        const schema::Table& tbl          = schema::store::builtin_table(schema, R::TABLE);
        row_store::Row       key          = row_store::empty_row(tbl);
        key[R::role]                      = text(name);
        DynamicArray<row_store::Row> rows = co_await row_store::read_rows(tx, tbl, key);
        if (rows.length == 0) {
            co_return Optional<Role>{};
        }
        co_return role_from_row(rows[0]);
    }

    coroutine::Task<DynamicArray<Role>> read_all_roles(const schema::Schema& schema, pager::ReadHandle tx) {
        DynamicArray<row_store::Row> rows = co_await row_store::read_all(tx, schema::store::builtin_table(schema, R::TABLE));
        DynamicArray<Role>           out;
        for (row_store::Row& row : rows) {
            push_back(out, role_from_row(row));
        }
        co_return out;
    }

    coroutine::Task<void> write_role(const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, const Role& role) {
        changes.any              = true;
        const schema::Table& tbl = schema::store::builtin_table(schema, R::TABLE);
        row_store::Row       row = row_store::empty_row(tbl);
        row[R::role]             = text(role.name);
        row[R::can_login]        = flag(role.can_login);
        row[R::is_superuser]     = flag(role.superuser);
        row[R::member_of]        = text_set(role.member_of);
        row[R::salted_hash]      = role.salted_hash ? text(*role.salted_hash) : ColumnValue{Null{}};
        co_await row_store::put_row(tx, tbl, row);
    }

    coroutine::Task<void> delete_role(const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, String8 name) {
        changes.any                = true;
        const schema::Table& roles = schema::store::builtin_table(schema, R::TABLE);
        row_store::Row       role  = row_store::empty_row(roles);
        role[R::role]              = text(name);
        co_await row_store::delete_rows(tx, roles, role);
        for (Role& other : co_await read_all_roles(schema, tx)) {
            if (contains(other.member_of, name)) {
                remove_value(other.member_of, name);
                co_await write_role(schema, tx, changes, other);
            }
        }
        const schema::Table& permissions = schema::store::builtin_table(schema, P::TABLE);
        row_store::Row       held        = row_store::empty_row(permissions);
        held[P::role]                    = text(name);
        co_await row_store::delete_rows(tx, permissions, held);
        co_await remove_permissions_within(schema, tx, changes, role_resource(name));
    }

    coroutine::Task<bool> authenticate(const schema::Schema& schema, pager::ReadHandle tx, String8 role, String8 password) {
        Optional<Role>                                  r = co_await read_role(schema, tx, role);
        co_return r && r->can_login && r->salted_hash&& password::verify(password, *r->salted_hash);
    }

    static U16 read_permission_set(ColumnValue& v) {
        DynamicArray<AutoString8> names = read_text_set(v);
        U16                       bits  = 0;
        for (U16 i = 0; i < permission::COUNT; i++) {
            bits |= U16(contains(names, permission_name(i))) << i;
        }
        return bits;
    }

    coroutine::Task<DynamicArray<PermissionEntry>> read_all_permissions(const schema::Schema& schema, pager::ReadHandle tx) {
        DynamicArray<row_store::Row>  rows = co_await row_store::read_all(tx, schema::store::builtin_table(schema, P::TABLE));
        DynamicArray<PermissionEntry> out;
        for (row_store::Row& row : rows) {
            push_back(out, PermissionEntry{
                               .role         = AutoString8(get<AutoString8>(row[P::role])),
                               .resource_key = AutoString8(get<AutoString8>(row[P::resource])),
                               .permissions  = read_permission_set(row[P::permissions]),
                           });
        }
        co_return out;
    }

    coroutine::Task<U16> read_permissions(const schema::Schema& schema, pager::ReadHandle tx, String8 role, const Resource& resource) {
        const schema::Table& tbl          = schema::store::builtin_table(schema, P::TABLE);
        row_store::Row       key          = row_store::empty_row(tbl);
        key[P::role]                      = text(role);
        key[P::resource]                  = text(to_key(resource));
        DynamicArray<row_store::Row> rows = co_await row_store::read_rows(tx, tbl, key, 1);
        co_return rows.length == 0 ? U16(0) : read_permission_set(rows[0][P::permissions]);
    }

    coroutine::Task<void> write_permissions(
        const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, String8 role, const Resource& resource,
        U16 permissions
    ) {
        changes.any              = true;
        const schema::Table& tbl = schema::store::builtin_table(schema, P::TABLE);
        row_store::Row       row = row_store::empty_row(tbl);
        row[P::role]             = text(role);
        row[P::resource]         = text(to_key(resource));
        if (permissions == 0) {
            co_await row_store::delete_rows(tx, tbl, row, 1);
            co_return;
        }
        DynamicArray<AutoString8> names;
        for (U16 i = 0; i < permission::COUNT; i++) {
            if (permissions & (1 << i)) {
                push_back(names, AutoString8(permission_name(i)));
            }
        }
        row[P::permissions] = text_set(names);
        co_await row_store::put_row(tx, tbl, row);
    }

    coroutine::Task<void> remove_permissions_within(
        const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, const Resource& resource
    ) {
        const schema::Table& tbl    = schema::store::builtin_table(schema, P::TABLE);
        AutoString8          key    = to_key(resource);
        AutoString8          prefix = key + "/";
        for (row_store::Row& row : co_await row_store::read_all(tx, tbl)) {
            String8 held_on = get<AutoString8>(row[P::resource]);
            if (held_on == key || starts_with(held_on, prefix)) {
                changes.any = true;
                co_await row_store::delete_rows(tx, tbl, row, 1);
            }
        }
    }

    coroutine::Task<Principals> load_principals(const schema::Schema& schema, pager::ReadHandle tx) {
        DynamicMap<AutoString8, Role> roles;
        for (Role& role : co_await read_all_roles(schema, tx)) {
            AutoString8 name = role.name;
            insert(roles, move(name), move(role));
        }
        DynamicMap<AutoString8, DynamicArray<PermissionEntry>> held;
        for (PermissionEntry& entry : co_await read_all_permissions(schema, tx)) {
            AutoString8 role = entry.role;
            push_back(find_or_insert(held, role), move(entry));
        }

        Principals out;
        for (const auto& named : roles) {
            Principal p{.name = named.first, .roles = {named.first}, .permissions = {}};
            for (U64 i = 0; i < p.roles.length; i++) {
                const Role& role = *find(roles, p.roles[i]);
                p.superuser      = p.superuser || role.superuser;
                if (const auto* entries = find(held, role.name)) {
                    for (const PermissionEntry& entry : *entries) {
                        find_or_insert(p.permissions, entry.resource_key) |= entry.permissions;
                    }
                }
                for (const AutoString8& granted : role.member_of) {
                    if (find(roles, granted) != nullptr && !contains(p.roles, granted)) {
                        push_back(p.roles, granted);
                    }
                }
            }
            insert(out, named.first, move(p));
        }
        co_return out;
    }

    Principal principal_named(const Principals& principals, String8 name) {
        const Principal* found = find(principals, AutoString8(name));
        return found != nullptr ? *found : Principal{.name = AutoString8(name), .roles = {}, .permissions = {}};
    }
}
