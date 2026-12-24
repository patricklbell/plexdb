export module cql.engine.execute.generated_tables;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine.database;
import cql.engine.schema;
import cql.engine.storage.row_store;
import cql.engine.tracing;

using namespace plexdb;

export namespace cql::engine {
    // The rows of a generated built-in table, one value per column slot, in no particular order.
    DynamicArray<row_store::Row> generate_rows(const LocalNode& node, const RecentTraces& traces, const schema::Schema& schema, const schema::Table& tbl);
}
