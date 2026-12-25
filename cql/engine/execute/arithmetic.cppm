export module cql.engine.execute.arithmetic;

import plexdb.base;
import plexdb.expected;

import cql.column_types;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

// Cassandra's operators on typed values: numbers widen to the larger operand, integers wrap, text
// concatenates, and a duration moves a date or timestamp
export namespace cql::arithmetic {
    // the native function Cassandra names in the operator's errors
    String8 function_name(ArithmeticOperator op);

    // the type of `a op b`; empty when there is no such operation
    Optional<type::Basic> result_type(ArithmeticOperator op, type::Basic a, type::Basic b);

    // a value and its type
    struct Operand {
        ColumnValue value;
        type::Basic type;
    };
    // null when an operand is
    // @precondition result_type() gives a type
    Expected<ColumnValue, AutoString8> calculate(ArithmeticOperator op, const Operand& a, const Operand& b);

    // @precondition the type is numeric
    ColumnValue negate(const Operand& operand);
}
