module;
#include <coroutine>

export module cql.engine.auth.authorize;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager;

import cql.engine.auth.resource;
import cql.engine.auth.roles;
import cql.engine.result;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

export namespace cql::engine::auth {
    Failure unauthorized(AutoString8 message);

    // whether the principal is a superuser, or one of its roles holds `permission` on `resource` or
    // one of its parents
    coroutine::Task<bool> has_permission(
        const schema::Schema& schema, pager::ReadHandle tx, const Principal& principal, U16 permission,
        const Resource& resource
    );

    // the failure, naming the permission, when the principal does not have it
    coroutine::Task<Optional<Failure>> require_permission(
        const schema::Schema& schema, pager::ReadHandle tx, const Principal& principal, U16 permission,
        const Resource& resource
    );

    // the failure when `user` lacks a permission `statement` needs. Statements about roles are not
    // covered: what they need depends on what they find, so they check it as they run
    coroutine::Task<Optional<Failure>> authorize(
        const schema::Schema& schema, pager::ReadHandle tx, String8 user, String8 session_keyspace,
        const Statement& statement
    );
}
