export module cql.engine.plan.row_locator;

export import cql.engine.plan.relations;
export import cql.engine.storage.locator;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.engine.schema;

using namespace plexdb;

// relations that locate rows, and the keys they bind to
export namespace cql::planner {
    struct IndexLookup {
        const schema::Index* index;
        U64                  relation; // relation whose value is looked up
    };

    // by position in `relations`
    struct RowPlan {
        DynamicArray<PlannedRelation> relations;
        // fix the whole partition key, in key order, or empty
        DynamicArray<U64> partition;
        // fix the leading clustering columns, in key order
        DynamicArray<U64> clustering;
        // bound the next clustering column
        DynamicArray<U64> slices;
        // filters
        DynamicArray<U64>     filters;
        Optional<IndexLookup> index;

        bool names_rows           = true; // every clustering column is fixed
        bool restricts_clustering = false;
        // by IN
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
    // no filters: the keys are exactly the selected rows
    Expected<RowPlan, AutoString8> plan_mutated_rows(DynamicArray<PlannedRelation> relations, const schema::Table& tbl);

    enum class IndexUse : U8 {
        None, // no index, or an empty value, which is never indexed
        Lookup,
        NullValue, // @note null matches nothing, but only this case reports it
    };
    IndexUse index_use(const RowPlan& plan, const DynamicArray<ValueTuples>& values);

    // `values` comes from bind_relations
    // @invariant clustering ranges are disjoint and in stored order, none for an empty IN
    engine::RowLocator bind_locator(const RowPlan& plan, const DynamicArray<ValueTuples>& values, const schema::Table& tbl);
}
