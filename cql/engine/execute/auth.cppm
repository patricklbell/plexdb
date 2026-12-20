module;
#include <coroutine>

export module cql.engine.execute.auth;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager;

import cql.engine.result;
import cql.engine.row_sink;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

// ============================================================================
// roles and permissions
//   Roles live in system_auth.roles and their permissions in system_auth.role_permissions, as in
//   Cassandra's CassandraRoleManager and CassandraAuthorizer. `user` is the role a client logged
//   in as; it is absent when authentication is off, which permits everything.
// ============================================================================
export namespace cql::engine::auth {
    // Whether `role` exists, may log in, and has `password`.
    coroutine::Task<bool> authenticate(const schema::Schema& schema, pager::ReadHandle tx, String8 role, String8 password);

    // Creates `role` as a superuser that may log in with `password`, unless it exists. Returns
    // whether it wrote.
    coroutine::Task<bool> create_superuser_if_missing(const schema::Schema& schema, pager::WriteHandle tx, String8 role, String8 password);

    // The failure when `user` lacks a permission `statement` needs. Role statements check theirs
    // as they run.
    coroutine::Task<Optional<Failure>> authorize(const schema::Schema& schema, pager::ReadHandle tx, String8 user, String8 keyspace, const Statement& statement);

    // After a schema change, which `schema` predates: grants `user` every permission on what it
    // created, and removes every permission on what it dropped.
    coroutine::Task<void> update_permissions(const schema::Schema& schema, pager::WriteHandle tx, Optional<String8> user, String8 keyspace, const Statement& statement);

    // CREATE, ALTER and DROP of roles, GRANT, REVOKE and LIST.
    coroutine::Task<ExecutionResult> execute_role_statement(const schema::Schema& schema, pager::WriteHandle tx, Optional<String8> user, String8 keyspace, RowSink sink, const Statement& statement);
}
