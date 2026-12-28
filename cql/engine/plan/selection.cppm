export module cql.engine.plan.selection;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.execute.evaluator;
import cql.engine.execute.functions;
import cql.engine.row_sink;
import cql.engine.schema;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::planner {
    // a node of a SELECT clause's expression tree; a node's operands are nodes before it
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
        // @note column must be a non-key, non-static regular column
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
        // an element of a set or map, or with `slice` the elements between two bounds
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
        struct Tuple {
            DynamicArray<U32> elements;
        };
        struct Negation {
            U32         operand;
            type::Basic operand_type;
        };
        struct Arithmetic {
            ArithmeticOperator op;
            U32                lhs;
            U32                rhs;
            type::Basic        lhs_type;
            type::Basic        rhs_type;
        };
        TaggedUnion<Column, Constant, CellMeta, Call, AggregateCall, Field, Element, Cast, Tuple, Negation, Arithmetic> value;
        type::Type                                                                                                      type;
    };

    struct ProjectionPlan {
        DynamicArray<SelectNode>           nodes;
        DynamicArray<U32>                  outputs; // the root node of each result column
        DynamicArray<engine::ResultColumn> columns;
        U32                                aggregate_slots = 0;
        bool                               is_aggregate    = false;
    };

    // types a SELECT clause and gives its nodes; an empty clause (SELECT *) selects the table's
    // columns. The result is empty when the clause holds a term whose value depends on the request
    Expected<Optional<ProjectionPlan>, AutoString8> plan_projection(const Select::SelectClause& select, const schema::Table& tbl);
    Expected<ProjectionPlan, AutoString8>           bind_projection(const Select::SelectClause& select, const schema::Table& tbl, const EvalContext& ctx);
}
