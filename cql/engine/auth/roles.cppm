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

    // replaces any role of the same name
    coroutine::Task<void> write_role(const schema::Schema& schema, pager::WriteHandle tx, const Role& role);

    // deletes the role, its memberships, the permissions it holds and those held on it
    coroutine::Task<void> delete_role(const schema::Schema& schema, pager::WriteHandle tx, String8 name);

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
        const schema::Schema& schema, pager::WriteHandle tx, String8 role, const Resource& resource, U16 permissions
    );

    // removes every permission any role holds on `resource` or on a resource within it
    coroutine::Task<void> remove_permissions_within(const schema::Schema& schema, pager::WriteHandle tx, const Resource& resource);

    // a role with every role granted to it, directly or through others
    struct Principal {
        AutoString8               name;
        DynamicArray<AutoString8> roles; // `name` first
        bool                      superuser = false;
    };

    enum class Membership : U8 {
        Direct,
        Transitive,
    };

    // roles that no longer exist are left out, so `roles` is empty when `name` is one
    coroutine::Task<Principal> load_principal(
        const schema::Schema& schema, pager::ReadHandle tx, String8 name, Membership membership = Membership::Transitive
    );
}
