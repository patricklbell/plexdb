module;
#include <coroutine>

export module cql.engine.auth.role_statements;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.auth.roles;
import cql.engine.result;
import cql.engine.row_sink;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

// statements that manage roles, run by the logged-in `actor`. Each checks the actor's permissions
export namespace cql::engine::auth {
    // the password that `options` set, to be hashed for the statements below
    Optional<AutoString8> plain_password(const DynamicArray<RoleOption>& options);

    // `salted_hash` is that of the statement's plain password, if it sets one.
    // The actor holds every permission on a role it creates
    coroutine::Task<ExecutionResult> create_role(
        const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, const Principal& actor, const CreateRole& stmt,
        Optional<AutoString8> salted_hash
    );
    coroutine::Task<ExecutionResult> alter_role(
        const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, const Principal& actor, const AlterRole& stmt,
        Optional<AutoString8> salted_hash
    );
    coroutine::Task<ExecutionResult> drop_role(
        const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, const Principal& actor, const DropRole& stmt
    );

    coroutine::Task<ExecutionResult> grant_or_revoke_role(
        const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, const Principals& principals,
        const Principal& actor, const RoleGrant& stmt
    );
    coroutine::Task<ExecutionResult> grant_or_revoke_permissions(
        const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, const Principal& actor,
        String8 session_keyspace, const PermissionGrant& stmt
    );

    coroutine::Task<ExecutionResult> list_roles(
        const schema::Schema& schema, pager::ReadHandle tx, const Principals& principals, const Principal& actor,
        RowSink sink, const ListRoles& stmt
    );
    coroutine::Task<ExecutionResult> list_permissions(
        const schema::Schema& schema, pager::ReadHandle tx, const Principals& principals, const Principal& actor,
        String8 session_keyspace, RowSink sink, const ListPermissions& stmt
    );
}
