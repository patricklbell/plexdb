module cql.language.statements;

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.language.types;
import cql.language.column_value;

using namespace plexdb;
using namespace cql::column_types;

namespace cql {
    String8 operator_text(ArithmeticOperator op) {
        switch (op) {
            case ArithmeticOperator::plus:
                return "+";
            case ArithmeticOperator::minus:
                return "-";
            case ArithmeticOperator::times:
                return "*";
            case ArithmeticOperator::divide:
                return "/";
            case ArithmeticOperator::mod:
                return "%";
        }
        return "?";
    }

    String8 operator_text(Operator op) {
        switch (op) {
            case Operator::eq:
                return "=";
            case Operator::lt:
                return "<";
            case Operator::gt:
                return ">";
            case Operator::le:
                return "<=";
            case Operator::ge:
                return ">=";
            case Operator::ne:
                return "!=";
            case Operator::in:
                return "IN";
            case Operator::contains:
                return "CONTAINS";
            case Operator::contains_key:
                return "CONTAINS KEY";
            case Operator::is_not:
                return "IS NOT";
            case Operator::like:
                return "LIKE";
        }
        return "";
    }

    bool is_inequality(Operator op) {
        return op == Operator::lt || op == Operator::le || op == Operator::gt || op == Operator::ge;
    }

    bool tuple_rhs_is_single_value(const WhereClause::TupleExpressionRelation& r) {
        return r.values.length == 1
            && r.columns.length > 1
            && type_matches_tag<TupleLiteral>(r.values[0].value)
            && get<TupleLiteral>(r.values[0].value).elements.length == r.columns.length;
    }

    bool tuple_rhs_is_compatible(const WhereClause::TupleExpressionRelation& r) {
        return (r.columns.length > 0 && r.columns.length == r.values.length) || tuple_rhs_is_single_value(r);
    }

    const Term& tuple_value_at(const WhereClause::TupleExpressionRelation& r, U64 i) {
        if (r.values.length == r.columns.length) {
            return r.values[i];
        }
        return get<TupleLiteral>(r.values[0].value).elements[i];
    }
}
