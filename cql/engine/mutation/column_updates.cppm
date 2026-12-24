export module cql.engine.mutation.column_updates;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.engine.mutation.using_parameters;
import cql.engine.plan.mutation_plan;
import cql.engine.schema;
import cql.engine.storage.cells;

using namespace plexdb;

export namespace cql::engine {
    // whether the updates depend on the values the row holds
    bool reads_row(const DynamicArray<planner::ColumnUpdate>& updates);

    // the cells `updates` write to a row whose live values are `current`: one per column they name
    Expected<cells::Row, AutoString8> updated_cells(
        const schema::Table& tbl, cells::Row current, const DynamicArray<planner::ColumnUpdate>& updates,
        const CellStamp& stamp
    );
}
