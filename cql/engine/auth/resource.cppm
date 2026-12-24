export module cql.engine.auth.resource;

import plexdb.base;

import cql.language.statements;

using namespace plexdb;

export namespace cql::engine::auth {
    using ResourceKind = AuthResource::Kind;

    // What a permission is held on, fully qualified. Its stored key is Cassandra's name for it, such
    // as `data/ks/t`, `roles/r` or `functions/ks/f(int, text)`.
    struct Resource {
        ResourceKind kind;
        AutoString8  keyspace  = {};
        AutoString8  name      = {}; // the table, role or function
        AutoString8  arguments = {}; // a function's argument types
    };

    Resource all_keyspaces();
    Resource keyspace_resource(String8 keyspace);
    Resource table_resource(String8 keyspace, String8 table);
    Resource all_roles();
    Resource role_resource(String8 role);
    Resource keyspace_functions(String8 keyspace);

    // The resource a statement names, with an unqualified table or function in `session_keyspace`;
    // absent when it needs that and there is none.
    Optional<Resource> resolve_resource(const AuthResource& named, String8 session_keyspace);

    // The resource whose permissions `resource` inherits.
    Optional<Resource> parent(const Resource& resource);

    AutoString8        to_key(const Resource& resource);
    Optional<Resource> parse_key(String8 key);

    // As Cassandra shows a resource in messages and LIST PERMISSIONS.
    AutoString8 display_name(const Resource& resource);
    String8     type_name(ResourceKind kind);

    // The permission bits that can be granted on a resource of this kind.
    U16 applicable_permissions(ResourceKind kind);

    // The name of the permission at `bit`, below permission::COUNT.
    String8 permission_name(U16 bit);
}
