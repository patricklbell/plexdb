export module cql.engine.schema.types;

import plexdb.base;

import cql.language.types;
import cql.engine.schema;

using namespace plexdb;

export namespace cql::schema {
    // The `type::Type` the parser's `ast::Type` names. A user type resolves in `types`, the
    // types of keyspace `keyspace`; one named in another keyspace is rejected, as Cassandra
    // rejects it. `types` may be null when the keyspace has none.
    Result<type::Type> resolve_type_ast(const UserTypes* types, String8 keyspace, const type::ast::Type& ast);
    // Resolves against the types of keyspace `keyspace` in `schema`.
    Result<type::Type> resolve_type_ast(const Schema& schema, String8 keyspace, const type::ast::Type& ast);

    // The type CQL type text names, as stored in system_schema.
    Result<type::Type> resolve_type_text(const UserTypes* types, String8 keyspace, String8 text);
}
