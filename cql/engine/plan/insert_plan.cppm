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
    // columns named by an INSERT and their values
    struct InsertPlan {
        struct Column {
            U64          col_idx;
            PlannedValue value;
        };
        DynamicArray<Column> columns;
        // false for partition key and static columns only
        bool writes_clustering_row;
    };

    Expected<InsertPlan, AutoString8> plan_insert(const Insert::NamesValues& columns, const schema::Table& tbl);

    // by table column, empty when not named or unset
    using InsertedValues = DynamicArray<Optional<ColumnValue>>;
    Expected<InsertedValues, AutoString8> bind_insert(const InsertPlan& plan, const schema::Table& tbl, const EvalContext& ctx);
    // from the bound JSON text
    struct InsertedJson {
        InsertedValues values;
        bool           writes_clustering_row;
    };
    Expected<InsertedJson, AutoString8> bind_insert_json(const Insert::JsonClause& clause, const schema::Table& tbl, const EvalContext& ctx);

    // @note reports Cassandra's limit if exceeded, otherwise the storage's
    Optional<AutoString8> key_length_error(U64 length, U64 stored_limit);
}
