export module cql.engine.plan.row_locator;

export import cql.engine.storage.locator;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.engine.execute.evaluator;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

// Turns a WHERE clause that where_checks accepts into the keys and indexes that find its rows.
export namespace cql::planner {
    // The rows a SELECT reads: those `locator` finds that pass every one of `predicates`.
    struct SelectedRows {
        engine::RowLocator                  locator;
        DynamicArray<WhereClause::Relation> predicates;
        // Rows may be read only to be filtered out, which Cassandra does only when asked to.
        bool needs_allow_filtering = false;
        // Why the clustering restrictions select no slice of a partition, which ALLOW FILTERING
        // permits.
        Optional<AutoString8> clustering_error;
        // How many clustering columns, from the first, are each fixed to one value by the query's
        // text; `IN ?` fixes none, however many values are bound.
        U64 fixed_clustering_columns = 0;
    };

    SelectedRows select_rows(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx);

    // The rows a DELETE or UPDATE writes: exactly the clustering keys in `clustering`, one or more
    // disjoint ranges, of each partition.
    struct MutatedRows {
        DynamicArray<DynamicArray<U8>>  partitions;
        DynamicArray<engine::KeyBounds> clustering;
        // WHERE restricts a clustering column.
        bool restricts_clustering = false;
        // WHERE lists partition or clustering keys with IN.
        bool lists_partitions = false;
        bool lists_clustering = false;
    };

    Expected<MutatedRows, AutoString8> mutated_rows(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx);
}
