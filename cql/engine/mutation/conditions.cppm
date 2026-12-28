export module cql.engine.mutation.conditions;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.execute.evaluator;
import cql.engine.result;
import cql.engine.schema;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::engine {
    // one IF condition, its right-hand side resolved to the type of what it compares
    struct ResolvedCondition {
        struct WholeColumn {};
        struct Element {
            ColumnValue key; // a list index or map key
            type::Type  key_type;
        };
        struct Field {
            U64 position; // in the user type
        };

        U64                                      col_idx;
        Operator                                 op;
        TaggedUnion<WholeColumn, Element, Field> part;
        // the type of the compared part; for CONTAINS and CONTAINS KEY, of an element or key
        type::Type type;
        // one value, or one per IN element. Null for a value stored as null
        DynamicArray<ColumnValue> values;
    };

    // an IF condition whose values are not known yet
    // @note refers to the statement it was planned from
    struct PlannedCondition {
        struct Element {
            const Term* key;
            type::Type  key_type;
        };

        U64                                                                            col_idx;
        Operator                                                                       op;
        TaggedUnion<ResolvedCondition::WholeColumn, Element, ResolvedCondition::Field> part;
        type::Type                                                                     type;  // as in ResolvedCondition
        const Term*                                                                    value; // the list of an IN
    };

    struct IfRowExists {};
    struct IfRowNotExists {};
    using IfAllHold     = DynamicArray<ResolvedCondition>;
    using IfAllHoldPlan = DynamicArray<PlannedCondition>;

    // what a conditional statement requires of the row it names
    using RowCheck  = TaggedUnion<IfRowExists, IfRowNotExists, IfAllHold>;
    using CheckPlan = TaggedUnion<IfRowExists, IfRowNotExists, IfAllHoldPlan>;

    Expected<CheckPlan, Failure> plan_check(const IfClause& clause, const schema::Table& tbl);
    Expected<RowCheck, Failure>  bind_check(const CheckPlan& plan, const schema::Table& tbl, const EvalContext& ctx);

    // whether the condition holds for a row whose column `col_idx` holds `column_value`
    bool condition_holds(const ResolvedCondition& condition, const ColumnValue& column_value);
}
