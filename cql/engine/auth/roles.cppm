module;
#include <coroutine>

export module cql.engine.auth.roles;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.auth.resource;
import cql.engine.schema;

using namespace plexdb;

// roles live in system_auth.roles and their permissions in system_auth.role_permissions, as in
// Cassandra's CassandraRoleManager and CassandraAuthorizer
export namespace cql::engine::auth {
    struct Role {
        AutoString8               name;
        bool                      can_login = false;
        bool                      superuser = false;
        DynamicArray<AutoString8> member_of;
        Optional<AutoString8>     salted_hash; // absent for a role without a password
    };

    coroutine::Task<Optional<Role>>     read_role(const schema::Schema& schema, pager::ReadHandle tx, String8 name);
    coroutine::Task<DynamicArray<Role>> read_all_roles(const schema::Schema& schema, pager::ReadHandle tx);

    // whether a transaction wrote roles or permissions, so that its commit publishes new principals
    struct RoleChanges {
        bool any = false;
    };

    // replaces any role of the same name
    coroutine::Task<void> write_role(const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, const Role& role);

    // deletes the role, its memberships, the permissions it holds and those held on it
    coroutine::Task<void> delete_role(const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, String8 name);

    // whether `role` exists, may log in, and has `password`
    coroutine::Task<bool> authenticate(const schema::Schema& schema, pager::ReadHandle tx, String8 role, String8 password);

    // the permissions a role holds on one resource, not counting those on the resource's parents
    struct PermissionEntry {
        AutoString8 role;
        AutoString8 resource_key;
        U16         permissions;
    };

    coroutine::Task<DynamicArray<PermissionEntry>> read_all_permissions(const schema::Schema& schema, pager::ReadHandle tx);

    coroutine::Task<U16>  read_permissions(const schema::Schema& schema, pager::ReadHandle tx, String8 role, const Resource& resource);
    coroutine::Task<void> write_permissions(
        const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, String8 role, const Resource& resource,
        U16 permissions
    );

    // removes every permission any role holds on `resource` or on a resource within it
    coroutine::Task<void> remove_permissions_within(
        const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, const Resource& resource
    );

    // a role and what it may do, with every role granted to it directly or through others
    struct Principal {
        AutoString8                  name;
        bool                         superuser = false;
        DynamicArray<AutoString8>    roles;       // `name` first
        DynamicMap<AutoString8, U16> permissions; // of all of `roles`, by resource key
    };

    // every role by name
    using Principals = DynamicMap<AutoString8, Principal>;

    coroutine::Task<Principals> load_principals(const schema::Schema& schema, pager::ReadHandle tx);

    // one without roles or permissions when no role has this name
    Principal principal_named(const Principals& principals, String8 name);
}
