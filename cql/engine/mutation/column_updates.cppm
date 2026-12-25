export module cql.engine.mutation.column_updates;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.engine.mutation.using_parameters;
import cql.engine.plan.mutation_plan;
import cql.engine.schema;
import cql.engine.storage.cells;
import cql.column_types;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    // whether the updates depend on the values the row holds
    bool reads_row(const schema::Table& tbl, const DynamicArray<planner::ColumnUpdate>& updates);

    // writes `value` as the whole of a column, over what `row` holds in its slot
    void assign_column(cells::Row& row, U64 slot, ColumnValue value, const type::Type& type, const CellStamp& stamp);

    // the cells `updates` write to a row that holds `current`, which is only read when reads_row()
    Expected<cells::Row, AutoString8> updated_cells(
        const schema::Table& tbl, const cells::Row& current, const DynamicArray<planner::ColumnUpdate>& updates,
        const CellStamp& stamp
    );
}
