export module cql.engine.mutation.using_parameters;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine.result;
import cql.engine.schema;
import cql.engine.storage.cells;
import cql.language.statements;

using namespace plexdb;

// USING TTL and USING TIMESTAMP.
export namespace cql::engine {
    using UsingParameters = DynamicArray<UpdateParameter>;

    bool has_timestamp(const UsingParameters& params);

    Optional<AutoString8> ttl_error(const UsingParameters& params);
    Optional<AutoString8> timestamp_error(const schema::Table& tbl, const UsingParameters& params);

    // What a statement writes into the header of each cell.
    struct CellStamp {
        S64 ts_us     = 0;
        S64 now_ms    = 0;
        S64 expiry_ms = 0; // 0: never
    };

    // `default_ttl_ms` applies without a USING TTL; USING TTL 0 disables it.
    CellStamp cell_stamp(const UsingParameters& params, S64 default_ttl_ms, WriteTime time);

    // The cell `stamp` gives a value: a live one, or a tombstone for a value stored as null.
    cells::CellHeader stamped_cell(const CellStamp& stamp, bool is_null);
    cells::Deletion   stamped_deletion(const CellStamp& stamp);
}
