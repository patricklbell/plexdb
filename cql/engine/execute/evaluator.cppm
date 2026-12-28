export module cql.engine.execute.evaluator;

import plexdb.base;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.language.column_value;
import cql.engine.schema;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql {
    struct EvalContext {
        // the request's values, by the index of their marker
        TArrayView<const Term> values{};
        const schema::Table*   table = nullptr; // whose partition key token() hashes
        // where a function call that fails records its error, the first one only; the call itself
        // evaluates to null. Null: errors are not kept
        Optional<AutoString8>* call_error = nullptr;
    };

    // fromJson()'s argument, which takes its type from the receiver it is written to
    struct JsonText {
        AutoString8 text;
    };

    using EvaluatedTypes = TypeList<
        Literal, MapLiteral, SetLiteral, ListOrVectorLiteral, UdtLiteral, TupleLiteral, ColumnValue, JsonText>;

    struct Evaluated {
        // @note @warn DO NOT modify without also checking TermWithIdentifier
        ExpandTaggedUnion<EvaluatedTypes> value;
        // the term's parentheses, which make a one-element tuple of it for a tuple receiver
        U8 parentheses = 0;
    };

    bool is_null(const Evaluated& value);
    bool is_unset(const Evaluated& value);

    // the value bound to `term` when it is a marker, otherwise `term` itself
    const Term& bound_term(const Term& term, const EvalContext& ctx);

    // whether `term` has the same value in every request: it holds no marker and no function call
    bool is_constant(const Term& term);
    bool is_constant(const TermWithIdentifiers& twi);

    // @note arithmetic and calls on an unset value are unset
    Evaluated evaluate(const Term& term, const EvalContext& ctx);
    Evaluated evaluate(const Term& term);
    Evaluated evaluate(const TermWithIdentifiers& twi, const EvalContext& ctx);

    // the error for an unset value, a null collection element or an unknown user type field inside
    // a tuple, user type or collection literal written as `type`; empty when there is none
    Optional<AutoString8> nested_literal_error(const Evaluated& value, const type::Type& type, const EvalContext& ctx);

    // Extract the outermost TypeHint's asserted basic type from a Term or
    // TermWithIdentifiers. Empty when the outermost node is not a TypeHint or
    // its asserted type is not a basic type.
    Optional<type::Basic> outer_type_hint_basic(const Term& term);
    Optional<type::Basic> outer_type_hint_basic(const TermWithIdentifiers& twi);
}
