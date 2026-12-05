module cql.engine.schema.name_resolution;

import cql.engine.schema.system_tables;

namespace cql::engine {
    String8 statement_keyspace(const Optional<AutoString8>& qualifier, String8 session_keyspace) {
        return qualifier ? String8(*qualifier) : session_keyspace;
    }

    ResolvedKeyspace resolve_keyspace(schema::Schema& schema, String8 name) {
        if (name.length == 0) {
            return {.keyspace = nullptr, .failure = no_keyspace_specified(), .not_found = false};
        }
        if (is_system_keyspace(name)) {
            return {.keyspace = nullptr, .failure = system_keyspace_invalid(), .not_found = false};
        }
        schema::Keyspace* keyspace = schema::read_keyspace(schema, name).value;
        if (keyspace == nullptr) {
            return {.keyspace = nullptr, .failure = keyspace_not_found(name), .not_found = true};
        }
        return {.keyspace = keyspace, .failure = {}, .not_found = false};
    }

    ResolvedTable resolve_table(schema::Schema& schema, const TableName& name, String8 session_keyspace) {
        String8          keyspace_name = statement_keyspace(name.keyspace_name, session_keyspace);
        ResolvedKeyspace keyspace      = resolve_keyspace(schema, keyspace_name);
        if (keyspace.failure) {
            return {.keyspace_name = keyspace_name, .keyspace = nullptr, .table = nullptr, .failure = move(keyspace.failure), .not_found = keyspace.not_found};
        }
        schema::Table* table = schema::read_table(*keyspace.keyspace, name.table_name).value;
        if (table == nullptr) {
            return {.keyspace_name = keyspace_name, .keyspace = keyspace.keyspace, .table = nullptr, .failure = table_not_found(keyspace_name, name.table_name), .not_found = true};
        }
        return {.keyspace_name = keyspace_name, .keyspace = keyspace.keyspace, .table = table, .failure = {}, .not_found = false};
    }
}
