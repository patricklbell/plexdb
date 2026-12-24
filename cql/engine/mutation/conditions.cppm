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
    // One IF condition, its right-hand side resolved to the type of what it compares.
    struct ResolvedCondition {
        struct WholeColumn {};
        struct Element {
            ColumnValue key; // a list index or map key
        };
        struct Field {
            U64 position; // in the user type
        };

        U64                                      col_idx;
        Operator                                 op;
        TaggedUnion<WholeColumn, Element, Field> part;
        // The type of the compared part; for CONTAINS and CONTAINS KEY, of an element or key.
        type::Type type;
        // One value, or one per IN element. Null for a value stored as null.
        DynamicArray<ColumnValue> values;
    };

    struct IfRowExists {};
    struct IfRowNotExists {};
    using IfAllHold = DynamicArray<ResolvedCondition>;

    // What a conditional statement requires of the row it names.
    using RowCheck = TaggedUnion<IfRowExists, IfRowNotExists, IfAllHold>;

    Expected<RowCheck, Failure> resolve_check(const IfClause& clause, const schema::Table& tbl, const EvalContext& ctx);

    // Whether the condition holds for a row whose column `col_idx` holds `column_value`.
    bool condition_holds(const ResolvedCondition& condition, const ColumnValue& column_value);
}
