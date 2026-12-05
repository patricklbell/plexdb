module;

export module cql.engine.lookup;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine.result;
import cql.engine.schema;

using namespace plexdb;

export namespace cql::engine {
    struct KsResolution {
        schema::Keyspace* ks = nullptr;
        Optional<Failure> error;
        bool              not_found = false; // true only when error is specifically "keyspace not found"
    };

    bool is_system_keyspace(String8 ks);

    String8 resolve_ks_name(const Optional<AutoString8>& stmt_ks_name, String8 current_keyspace);

    // Validates ks_name (non-empty, non-system) and looks it up; on failure `error` is set
    // and `ks` is null. `not_found` distinguishes the IF EXISTS-suppressible case from the
    // empty-name/system-keyspace validation errors, which are not suppressible.
    KsResolution resolve_ks(schema::Schema& schema, String8 ks_name);
}
