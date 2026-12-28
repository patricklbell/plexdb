export module cql.engine.mutation.using_parameters;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.engine.execute.evaluator;
import cql.engine.result;
import cql.engine.schema;
import cql.engine.storage.cells;
import cql.language.statements;

using namespace plexdb;

// USING TTL and USING TIMESTAMP
export namespace cql::engine {
    using UsingParameters = DynamicArray<UpdateParameter>;

    bool has_timestamp(const UsingParameters& params);

    // empty where the request gives none
    struct WriteParameters {
        Optional<S64> ttl_seconds;
        Optional<S64> timestamp_us;
    };

    Expected<WriteParameters, AutoString8> bind_parameters(const UsingParameters& params, const EvalContext& ctx);

    // why `params` cannot apply to a write to `tbl`
    Optional<AutoString8> parameters_error(const schema::Table& tbl, const WriteParameters& params);

    // what a statement writes into the header of each cell
    struct CellStamp {
        S64 ts_us     = 0;
        S64 now_ms    = 0;
        S64 expiry_ms = 0; // 0: never
    };

    // `default_ttl_ms` applies without a USING TTL; USING TTL 0 disables it
    CellStamp cell_stamp(const WriteParameters& params, S64 default_ttl_ms, WriteTime time);

    // the cell `stamp` gives a value: a live one, or a tombstone for a value stored as null
    cells::CellHeader stamped_cell(const CellStamp& stamp, bool is_null);
    cells::Deletion   stamped_deletion(const CellStamp& stamp);
}
