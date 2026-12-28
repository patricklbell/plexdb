export module cql.engine.plan.insert_plan;

export import cql.engine.plan.values;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.column_types;
import cql.engine.execute.evaluator;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::planner {
    // the columns an INSERT names and what it gives them
    // @note refers to the statement it was planned from
    struct InsertPlan {
        struct Column {
            U64          col_idx;
            PlannedValue value;
        };
        DynamicArray<Column> columns;
        // false when only the partition key and static columns are named
        bool writes_clustering_row;
    };

    Expected<InsertPlan, AutoString8> plan_insert(const Insert::NamesValues& columns, const schema::Table& tbl);

    // the value given to each table column; empty for one the statement does not name or leaves
    // unset
    using InsertedValues = DynamicArray<Optional<ColumnValue>>;
    Expected<InsertedValues, AutoString8> bind_insert(const InsertPlan& plan, const schema::Table& tbl, const EvalContext& ctx);
    // the columns and values are those of the JSON text the request gives
    struct InsertedJson {
        InsertedValues values;
        bool           writes_clustering_row;
    };
    Expected<InsertedJson, AutoString8> bind_insert_json(const Insert::JsonClause& clause, const schema::Table& tbl, const EvalContext& ctx);

    // @note names Cassandra's limit when the key exceeds it, and the storage's otherwise
    Optional<AutoString8> key_length_error(U64 length, U64 stored_limit);
}
