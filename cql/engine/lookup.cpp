module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.lookup;

namespace cql::engine {
    bool is_system_keyspace(String8 ks) {
        return ks == "system" || ks == "system_schema" || ks == "system_virtual_schema" || ks == "system_auth" || ks == "system_distributed" || ks == "system_traces";
    }

    String8 resolve_ks_name(const Optional<AutoString8>& stmt_ks_name, String8 current_keyspace) {
        return stmt_ks_name ? String8(*stmt_ks_name) : current_keyspace;
    }

    KsResolution resolve_ks(schema::Schema& schema, String8 ks_name) {
        if (ks_name.length == 0) {
            return {nullptr, create_no_keyspace_specified(), false};
        }
        if (is_system_keyspace(ks_name)) {
            return {nullptr, create_system_keyspace_invalid(), false};
        }
        auto ks = schema::read_keyspace(schema, ks_name).value;
        if (ks == nullptr) {
            return {nullptr, create_keyspace_not_found(ks_name), true};
        }
        return {ks, {}, false};
    }
}
