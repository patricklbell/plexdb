export module cql.engine.plan.row_locator;

export import cql.engine.plan.relations;
export import cql.engine.storage.locator;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.engine.schema;

using namespace plexdb;

// which of a WHERE clause's relations find its rows, and the keys their values then give
export namespace cql::planner {
    struct IndexLookup {
        const schema::Index* index;
        U64                  relation; // whose value is looked up
    };

    // relations are named by their position in `relations`
    // @note refers to the statement and the schema it was planned from
    struct RowPlan {
        DynamicArray<PlannedRelation> relations;
        // those that fix the whole partition key, in key order; none when it is not fixed
        DynamicArray<U64> partition;
        // those that fix the leading clustering columns, in key order
        DynamicArray<U64> clustering;
        // those that bound the clustering column after the fixed ones
        DynamicArray<U64> slices;
        // those a row must still pass once it is found
        DynamicArray<U64>     filters;
        Optional<IndexLookup> index;

        bool names_rows           = true; // every clustering column is fixed
        bool restricts_clustering = false;
        // named by IN
        bool lists_partitions = false;
        bool lists_clustering = false;
    };

    struct SelectedRows {
        RowPlan plan;
        // rows may be read only to be filtered out
        bool needs_allow_filtering = false;
        // why the clustering restrictions are not a slice, permitted by ALLOW FILTERING
        Optional<AutoString8> clustering_error = {};
        // leading clustering columns fixed to one value, `IN ?` fixes none
        U64 fixed_clustering_columns = 0;
    };

    SelectedRows plan_selected_rows(DynamicArray<PlannedRelation> relations, const schema::Table& tbl);
    // the plan has no filters: its keys are exactly the rows WHERE selects
    Expected<RowPlan, AutoString8> plan_mutated_rows(DynamicArray<PlannedRelation> relations, const schema::Table& tbl);

    enum class IndexUse : U8 {
        None, // no index, or an empty value, which none holds
        Lookup,
        NullValue, // a null matches nothing, but no index says so
    };
    IndexUse index_use(const RowPlan& plan, const DynamicArray<ValueTuples>& values);

    // `values` is what bind_relations gives for `plan.relations`
    // @invariant clustering ranges are disjoint, in stored order; an empty IN list leaves none
    engine::RowLocator bind_locator(const RowPlan& plan, const DynamicArray<ValueTuples>& values, const schema::Table& tbl);
}
