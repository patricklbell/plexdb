export module cql.engine.mutation.batch_size;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine.mutation.write;

using namespace plexdb;

export namespace cql::engine {
    // Cassandra's default batch_size_fail_threshold and batch_size_warn_threshold.
    constexpr U64 MAX_BATCH_BYTES  = 50_u64 * 1024_u64;
    constexpr U64 WARN_BATCH_BYTES = 5_u64 * 1024_u64;

    // The bytes of the keys and values the writes store. A row's key, and a cell the batch assigns
    // more than once, count once.
    U64 batch_bytes(const DynamicArray<PlannedWrite>& writes);

    AutoString8 batch_size_warning(const DynamicArray<PlannedWrite>& writes, U64 bytes);
}
