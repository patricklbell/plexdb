export module cql.engine.plan.row_locator;

export import cql.engine.storage.locator;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.engine.execute.evaluator;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

// turns a WHERE clause that where_checks accepts into the keys and indexes that find its rows
export namespace cql::planner {
    // the rows a SELECT reads: those `locator` finds that pass every one of `predicates`, which hold
    // only what the locator does not express
    struct SelectedRows {
        engine::RowLocator                  locator;
        DynamicArray<WhereClause::Relation> predicates;
        // rows may be read only to be filtered out
        bool needs_allow_filtering = false;
        // why the clustering restrictions are not a slice, permitted by ALLOW FILTERING
        Optional<AutoString8> clustering_error;
        // leading clustering columns fixed to one value, `IN ?` fixes none
        U64 fixed_clustering_columns = 0;
    };

    SelectedRows select_rows(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx);

    // every range in `clustering` of each partition: exactly the rows WHERE selects
    // @invariant ranges are disjoint, in stored order; an empty IN list leaves none
    struct MutatedRows {
        DynamicArray<DynamicArray<U8>>  partitions;
        DynamicArray<engine::KeyBounds> clustering;
        bool                            restricts_clustering = false;
        // named by IN
        bool lists_partitions = false;
        bool lists_clustering = false;
    };

    Expected<MutatedRows, AutoString8> mutated_rows(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx);
}
