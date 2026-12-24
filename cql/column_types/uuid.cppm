export module cql.column_types.uuid;

import plexdb.base;

import cql.column_types;

using namespace plexdb;

export namespace cql::column_types {
    UUID random_uuid();

    // A version-1 UUID of the current time, greater than every one this process made before.
    UUID now_timeuuid();

    // The least and greatest version-1 UUIDs of a millisecond.
    UUID min_timeuuid(S64 unix_ms);
    UUID max_timeuuid(S64 unix_ms);

    // When a version-1 UUID was made.
    S64 timeuuid_unix_ms(const UUID& uuid);
}
