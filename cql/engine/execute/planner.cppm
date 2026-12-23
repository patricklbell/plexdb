export module cql.engine.execute.planner;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.language.column_value;
import cql.engine.execute.evaluator;
import cql.engine.execute.functions;
import cql.engine.storage.key;
import cql.engine.result;
import cql.engine.schema;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::planner {
    // Bound description for partition and clustering keys, as encoded key bytes.
    // `is_partial` is meaningful only for clustering keys where the bound covers a prefix
    // shorter than the full CK column count.
    template<typename T>
    struct BoundsT {
        T    begin{};
        T    end{};
        bool has_begin        = false;
        bool has_end          = false;
        bool begin_inclusive  = true;
        bool end_inclusive    = true;
        bool is_equality      = false;
        bool begin_is_partial = false;
        bool end_is_partial   = false;
        bool has_in           = false;
        // Non-empty when WHERE uses IN; each entry is a fully serialized key.
        DynamicArray<T> in_values{};
    };
    using KeyBounds = BoundsT<DynamicArray<U8>>;

    struct RowLocator {
        // Equality and IN hold full partition keys (key::encode_partition_key); a token range
        // holds token prefixes (key::encode_token_prefix), which compare equal to every key
        // with their token.
        KeyBounds pk;
        KeyBounds ck;

        bool reverse_clustering = false;

        // @note number of clustering positions, starting from 0, restricted by equality (or
        // single-value IN). ORDER BY may begin at the first non-equality CK position.
        U64 ck_eq_prefix_len = 0;

        // Set when a WHERE equality predicate matches an indexed non-key column.
        Optional<U64>     index_col_idx; // column index in tbl.cols
        schema::IndexKind index_kind = schema::IndexKind::Values;
        DynamicArray<U8>  index_key_prefix; // encoded column value for index prefix scan
    };

    enum class PlanError : U8 {
        None,
        RequiresAllowFiltering,
        MissingPartitionKey,
        MissingClusteringKey,
        OrderByOnNonClusteringColumn,
        ColumnNotFound,
        TypeMismatch,
        StaticOnlyUpdateWithCK,
        StaticOnlyDeleteWithCK,
        RangeDeletionOnSpecificColumns,
        TokenFunctionInMutation,
        DuplicateColumnInMutation,
        NonKeyColumnInMutationWhere,
        NonEqInOnPartitionKeyMutation,
        CounterOperationOnNonCounter,
        CounterAssignmentNotIncrement,
        NullValueForCounter,
        SliceOnDuration,
        DistinctRestrictionInvalid,
        InvalidCollectionMutation,
        InvalidSubscriptTarget,
        UnsetSubscriptValue,
        UnsetValueInWhere,
        InvalidTtlArgument,
        InvalidWritetimeArgument,
        // @note these errors set context to the full message
        ClusteringRestrictedAfterNonEq,
        ClusteringRestrictedWithoutPrefix,
        Invalid,
    };

    struct FilterPlan {
        DynamicArray<WhereClause::Relation> predicates;
        bool                                needs_allow_filtering = false;

        // @note populated when the CK restriction chain is broken in a way Cassandra rejects
        PlanError   chain_violation         = PlanError::None;
        AutoString8 chain_violation_message = {};
    };

    // A node of a SELECT clause's expression tree; a node's operands are nodes before it.
    struct SelectNode {
        struct Column {
            U64 col_idx;
        };
        struct Constant {
            ColumnValue value;
        };
        enum class Meta : U8 {
            Ttl,
            Writetime,
        };
        // @note column must be a non-key, non-static regular column.
        struct CellMeta {
            U64  col_idx;
            Meta meta;
        };
        struct Call {
            functions::FunctionId    function;
            DynamicArray<type::Type> parameters;
            DynamicArray<U32>        args;
        };
        struct AggregateCall {
            functions::Aggregate kind;
            U32                  slot;
            Optional<U32>        arg;
        };
        struct Field {
            U32 base;
            U64 field;
        };
        // An element of a set or map, or with `slice` the elements between two bounds.
        struct Element {
            U32           base;
            Optional<U32> from;
            Optional<U32> to;
            bool          slice;
        };
        struct Cast {
            U32         base;
            type::Basic from;
            type::Basic to;
        };
        TaggedUnion<Column, Constant, CellMeta, Call, AggregateCall, Field, Element, Cast> value;
        type::Type                                                                         type;
    };

    struct ProjectionPlan {
        DynamicArray<SelectNode>  nodes;
        DynamicArray<U32>         outputs; // the root node of each result column
        DynamicArray<AutoString8> labels;  // each result column's name, unless aliased
        // @note de-duplicated set of columns the executor must materialize per row
        DynamicArray<U64> needed_cols;
        U32               aggregate_slots = 0;
        bool              is_aggregate    = false;
    };

    // @note `key` is the list index or map key for Subscript* and the field's position in its
    // user type for Field*; `value` is the RHS collection for compound ops and the scalar element
    // for SubscriptSet and FieldSet.
    struct CollectionPatch {
        enum class Op : U8 {
            Append,
            Prepend,
            Subtract,
            SubscriptSet,
            SubscriptDelete,
            FieldSet,
            FieldDelete,
        };
        Op        op;
        Evaluated key{};
        Evaluated value{};
    };

    struct ColumnUpdate {
        U64                                                          col_idx;
        TaggedUnion<Evaluated, TermWithIdentifiers, CollectionPatch> new_value;
    };

    // @note matches `c OP X` or `X OP c` where `c` is the target column name
    // and the other operand contains no further column references.
    struct CompoundForm {
        ArithmeticOperator         op;
        bool                       col_on_left;
        const TermWithIdentifiers* other;
    };
    Optional<CompoundForm> match_compound_form(const TermWithIdentifiers& twi, const String8& target_col);

    struct MutationSpec {
        DynamicArray<ColumnUpdate> updates;
        bool                       is_full_delete = false;
    };

    struct PlanResult {
        PlanError   error   = PlanError::None;
        AutoString8 context = {};
    };

    struct SelectPlan {
        RowLocator     locator;
        FilterPlan     filter;
        ProjectionPlan projection;
        // GROUP BY's primary key prefix: rows with equal values in these columns form one group
        DynamicArray<U64> group_by;
        PlanResult        result;
    };

    struct MutationPlan {
        RowLocator   locator;
        FilterPlan   filter;
        MutationSpec spec;
        PlanResult   result;
    };

    // ── Planner functions ─────────────────────────────────────────────────────
    // @note CK predicates go to filter.predicates but never set needs_allow_filtering.
    // Non-key predicates go to filter.predicates and set needs_allow_filtering.
    Pair<RowLocator, FilterPlan> build_row_locator(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx);

    SelectPlan plan_select(const Select& stmt, const schema::Table& tbl, const EvalContext& ctx);
    // The selection alone; empty when it is invalid or cannot be lowered without bind values.
    Optional<ProjectionPlan> plan_projection(const Select& stmt, const schema::Table& tbl, const EvalContext& ctx);
    MutationPlan             plan_update(const Update& stmt, const schema::Table& tbl, const EvalContext& ctx);
    MutationPlan             plan_delete(const Delete& stmt, const schema::Table& tbl, const EvalContext& ctx);

    bool table_has_counter(const schema::Table& tbl);

    // The failure to report for a plan that cannot run, or empty when it can.
    Optional<engine::Failure> plan_failure(const PlanResult& result);
}
