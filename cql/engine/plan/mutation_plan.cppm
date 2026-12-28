export module cql.engine.plan.mutation_plan;

export import cql.engine.plan.row_locator;
export import cql.engine.plan.values;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.execute.evaluator;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::planner {
    // changes to a column. Every value is of the type its column gives it
    struct Assign {
        ColumnValue value; // Null clears the column
    };
    // DELETE of a column. Unlike an Assign of null, it removes elements written with its timestamp
    struct ClearColumn {};
    struct AddToCounter {
        S64 amount;
    };
    struct Append {
        ColumnValue elements;
    };
    struct Prepend {
        ColumnValue elements;
    };
    struct Remove {
        ColumnValue elements; // a set of keys for a map
    };
    // an element of a list, by index, or of a map
    struct SetElement {
        ColumnValue key;
        ColumnValue value; // Null removes the element
    };
    struct RemoveElement {
        ColumnValue key;
    };
    struct SetField {
        U64         field; // its position in the user type
        ColumnValue value;
    };

    struct ColumnUpdate {
        U64                                                                                                          col_idx;
        TaggedUnion<Assign, ClearColumn, AddToCounter, Append, Prepend, Remove, SetElement, RemoveElement, SetField> change;
    };

    // a ColumnUpdate whose values are not known yet
    struct PlannedUpdate {
        enum class Kind : U8 {
            Assign,
            ClearColumn,
            AddToCounter,
            SubtractFromCounter,
            Append,
            Prepend,
            Remove,
            SetElement,
            RemoveElement,
            SetField,
            ClearField,
        };
        U64                    col_idx;
        Kind                   kind;
        U64                    field = 0;
        Optional<PlannedValue> key   = {};
        Optional<PlannedValue> value = {};
    };

    struct DeleteRows {};

    // what an UPDATE or DELETE does to each of `rows`
    // @note refers to the statement and the schema it was planned from
    struct MutationPlan {
        RowPlan                                              rows;
        TaggedUnion<DynamicArray<PlannedUpdate>, DeleteRows> change;
    };

    Expected<MutationPlan, AutoString8> plan_update(const Update& stmt, const schema::Table& tbl);
    Expected<MutationPlan, AutoString8> plan_delete(const Delete& stmt, const schema::Table& tbl);

    // a mutation with the values of one request
    struct BoundMutation {
        engine::RowLocator                                  locator; // whose partitions are fixed
        TaggedUnion<DynamicArray<ColumnUpdate>, DeleteRows> change;
    };

    Expected<BoundMutation, AutoString8> bind_mutation(const MutationPlan& plan, const schema::Table& tbl, const EvalContext& ctx);

    // `c OP x` or `x OP c`, where `c` is the assigned column and `x` names no column
    struct CompoundForm {
        ArithmeticOperator         op;
        bool                       col_on_left;
        const TermWithIdentifiers* other;
    };
    Optional<CompoundForm> match_compound_form(const TermWithIdentifiers& twi, String8 column);
}
