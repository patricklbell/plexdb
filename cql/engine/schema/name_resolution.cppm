export module cql.engine.schema.name_resolution;

import plexdb.base;

import cql.engine.result;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

// ============================================================================
// name resolution
//   Resolves the keyspace and table a statement names, possibly unqualified, against the schema.
//   A statement that changes data or schema resolves only user keyspaces; a read also resolves
//   the built-in ones.
// ============================================================================
export namespace cql::engine {
    // The statement's own keyspace qualifier, else the session keyspace.
    String8 statement_keyspace(const Optional<AutoString8>& qualifier, String8 session_keyspace);

    struct ResolvedKeyspace {
        schema::Keyspace* keyspace = nullptr;
        Optional<Failure> failure;
        // The failure is that the keyspace does not exist, which IF EXISTS suppresses.
        bool not_found = false;
    };

    ResolvedKeyspace resolve_keyspace(const schema::Schema& schema, String8 name);

    struct ResolvedTable {
        String8           keyspace_name;
        schema::Keyspace* keyspace = nullptr;
        schema::Table*    table    = nullptr;
        Optional<Failure> failure;
        // The failure is that the keyspace or table does not exist, which IF EXISTS suppresses.
        bool not_found = false;
    };

    ResolvedTable resolve_table(const schema::Schema& schema, const TableName& name, String8 session_keyspace);
    // Also resolves a table of a built-in keyspace.
    ResolvedTable resolve_readable_table(const schema::Schema& schema, const TableName& name, String8 session_keyspace);
}
