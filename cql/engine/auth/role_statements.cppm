module;
#include <coroutine>

export module cql.engine.auth.role_statements;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager;

import cql.engine.auth.roles;
import cql.engine.result;
import cql.engine.row_sink;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

// statements that manage roles, run by the logged-in `actor`. Each checks the actor's permissions
export namespace cql::engine::auth {
    // the actor holds every permission on a role it creates
    coroutine::Task<ExecutionResult> create_role(
        const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, const Principal& actor, const CreateRole& stmt
    );
    coroutine::Task<ExecutionResult> alter_role(
        const schema::Schema& schema, pager::WriteHandle tx, RoleChanges& changes, const Principal& actor, const AlterRole& stmt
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
