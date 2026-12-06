module cql.engine.schema.name_resolution;

namespace cql::engine {
    String8 statement_keyspace(const Optional<AutoString8>& qualifier, String8 session_keyspace) {
        return qualifier ? String8(*qualifier) : session_keyspace;
    }

    static ResolvedKeyspace resolve(const schema::Schema& schema, String8 name, bool builtin) {
        if (name.length == 0) {
            return {.keyspace = nullptr, .failure = no_keyspace_specified(), .not_found = false};
        }
        if (!builtin && schema::is_reserved_keyspace(name)) {
            return {.keyspace = nullptr, .failure = system_keyspace_invalid(), .not_found = false};
        }
        schema::Keyspace* keyspace = schema::read_keyspace(schema, name).value;
        if (keyspace == nullptr) {
            return {.keyspace = nullptr, .failure = keyspace_not_found(name), .not_found = true};
        }
        return {.keyspace = keyspace, .failure = {}, .not_found = false};
    }

    static ResolvedTable resolve_table(const schema::Schema& schema, const TableName& name, String8 session_keyspace, bool builtin) {
        String8          keyspace_name = statement_keyspace(name.keyspace_name, session_keyspace);
        ResolvedKeyspace keyspace      = resolve(schema, keyspace_name, builtin);
        if (keyspace.failure) {
            return {.keyspace_name = keyspace_name, .keyspace = nullptr, .table = nullptr, .failure = move(keyspace.failure), .not_found = keyspace.not_found};
        }
        schema::Table* table = schema::read_table(*keyspace.keyspace, name.table_name).value;
        if (table == nullptr) {
            return {.keyspace_name = keyspace_name, .keyspace = keyspace.keyspace, .table = nullptr, .failure = table_not_found(keyspace_name, name.table_name), .not_found = true};
        }
        return {.keyspace_name = keyspace_name, .keyspace = keyspace.keyspace, .table = table, .failure = {}, .not_found = false};
    }

    ResolvedKeyspace resolve_keyspace(const schema::Schema& schema, String8 name) {
        return resolve(schema, name, false);
    }

    ResolvedTable resolve_table(const schema::Schema& schema, const TableName& name, String8 session_keyspace) {
        return resolve_table(schema, name, session_keyspace, false);
    }

    ResolvedTable resolve_readable_table(const schema::Schema& schema, const TableName& name, String8 session_keyspace) {
        return resolve_table(schema, name, session_keyspace, true);
    }
}
