module;
#include <string.h>

module cql.engine.execute.evaluator;

import plexdb.base;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.language.column_value;
import cql.engine.storage.io.evaluator;
import cql.engine.execute.literal_widen;
import cql.engine.execute.functions;
import cql.engine.schema;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

namespace cql {
    // ========================================================================
    // value extraction helpers
    // ========================================================================

    // Extract a typed value from the inner union of an Evaluated (searches both Literal.value
    // and ColumnValue). Returns nullptr if not found.
    template<typename T>
    static const T* as_value(const Evaluated& e) {
        const T* result = nullptr;
        visit(e.value, [&](const auto& top) {
            using TT = Decay<decltype(top)>;
            if constexpr (SameAs<TT, Literal>) {
                visit(top.value, [&](const auto& v) {
                    if constexpr (SameAs<Decay<decltype(v)>, T>) {
                        result = &v;
                    }
                });
            } else if constexpr (SameAs<TT, ColumnValue>) {
                visit(top, [&](const auto& v) {
                    if constexpr (SameAs<Decay<decltype(v)>, T>) {
                        result = &v;
                    }
                });
            }
        });
        return result;
    }

    template<typename T>
    static Optional<type::Basic> outer_type_hint_basic_impl(const T& term) {
        return visit(term.value, [](const auto& v) -> Optional<type::Basic> {
            using TT = Decay<decltype(v)>;
            if constexpr (SameAs<TT, TypeHint>) {
                if (type_matches_tag<type::Basic>(v.type.value)) {
                    return Optional<type::Basic>{get<type::Basic>(v.type.value)};
                }
            }
            return Optional<type::Basic>{};
        });
    }

    Optional<type::Basic> outer_type_hint_basic(const Term& term) {
        return outer_type_hint_basic_impl(term);
    }
    Optional<type::Basic> outer_type_hint_basic(const TermWithIdentifiers& twi) {
        return outer_type_hint_basic_impl(twi);
    }

    // ========================================================================
    // bind markers
    // ========================================================================
    const Term& bound_term(const Term& term, const EvalContext& ctx) {
        if (!type_matches_tag<BindMarker>(term.value)) {
            return term;
        }
        U32 index = get<BindMarker>(term.value).index;
        assert_true(index < ctx.values.length, "a marker has a value in every request");
        return ctx.values[index];
    }

    static bool holds_unset(const Term& term, const EvalContext& ctx) {
        const Term& bound = bound_term(term, ctx);
        return (type_matches_tag<Literal>(bound.value) && type_matches_tag<Unset>(get<Literal>(bound.value).value))
            || any_operand(bound, [&](const Term& operand) { return holds_unset(operand, ctx); });
    }

    template<typename T>
    static bool is_constant_term(const T& term) {
        if (type_matches_tag<Literal>(term.value)) {
            return get<Literal>(term.value).invalid == nullptr;
        }
        if (type_matches_tag<BindMarker>(term.value) || type_matches_tag<FunctionCall>(term.value)) {
            return false;
        }
        return !any_operand(term, [](const auto& operand) { return !is_constant_term(operand); });
    }

    bool is_constant(const Term& term) {
        return is_constant_term(term);
    }

    bool is_constant(const TermWithIdentifiers& twi) {
        return is_constant_term(twi);
    }

    // ========================================================================
    // term evaluation
    // ========================================================================
    static Evaluated evaluate_term(const Term& term, const EvalContext& ctx);
    static Evaluated evaluate_toi(const TermWithIdentifiers& twi, const EvalContext& ctx);
    static Evaluated evaluate_function_call(const FunctionCall& call, const EvalContext& ctx);
    static bool      as_s64(const Evaluated& e, S64& out);
    static bool      as_f64(const Evaluated& e, F64& out);

    static bool eval_is_float_like(const Evaluated& e) {
        return as_value<F64>(e) != nullptr || as_value<F32>(e) != nullptr;
    }

    bool is_unset(const Evaluated& value) {
        return as_value<Unset>(value) != nullptr;
    }

    bool is_null(const Evaluated& value) {
        return as_value<Null>(value) != nullptr;
    }

    static Evaluated evaluate_binary_arithmetic(const Evaluated& lhs, ArithmeticOperator op, const Evaluated& rhs) {
        if (is_unset(lhs) || is_unset(rhs)) {
            return Evaluated{Literal{Unset{}}};
        }
        if (is_null(lhs) || is_null(rhs)) {
            return Evaluated{Literal{Null{}}};
        }

        const AutoString8* ls = as_value<AutoString8>(lhs);
        const AutoString8* rs = as_value<AutoString8>(rhs);
        if (ls && rs) {
            if (op != ArithmeticOperator::plus) {
                return Evaluated{Literal{Null{}}};
            }
            return Evaluated{Literal{*ls + *rs}};
        }

        if (eval_is_float_like(lhs) || eval_is_float_like(rhs)) {
            if (op == ArithmeticOperator::mod) {
                return Evaluated{Literal{Null{}}};
            }
            F64 l, r;
            if (!as_f64(lhs, l) || !as_f64(rhs, r)) {
                return Evaluated{Literal{Null{}}};
            }
            switch (op) {
                case ArithmeticOperator::plus:
                    return Evaluated{Literal{l + r}};
                case ArithmeticOperator::minus:
                    return Evaluated{Literal{l - r}};
                case ArithmeticOperator::times:
                    return Evaluated{Literal{l * r}};
                case ArithmeticOperator::divide:
                    return Evaluated{Literal{l / r}};
                case ArithmeticOperator::mod:
                    break;
            }
            return Evaluated{Literal{Null{}}};
        }

        S64 l, r;
        if (!as_s64(lhs, l) || !as_s64(rhs, r)) {
            return Evaluated{Literal{Null{}}};
        }
        if ((op == ArithmeticOperator::divide || op == ArithmeticOperator::mod) && r == 0) {
            return Evaluated{Literal{Null{}}};
        }
        switch (op) {
            case ArithmeticOperator::plus:
                return Evaluated{Literal{l + r}};
            case ArithmeticOperator::minus:
                return Evaluated{Literal{l - r}};
            case ArithmeticOperator::times:
                return Evaluated{Literal{l * r}};
            case ArithmeticOperator::divide:
                return Evaluated{Literal{l / r}};
            case ArithmeticOperator::mod:
                return Evaluated{Literal{l % r}};
        }
        return Evaluated{Literal{Null{}}};
    }

    static Evaluated evaluate_unary_minus(const Evaluated& value) {
        if (is_unset(value)) {
            return Evaluated{Literal{Unset{}}};
        }
        if (is_null(value)) {
            return Evaluated{Literal{Null{}}};
        }
        if (eval_is_float_like(value)) {
            F64 v;
            if (!as_f64(value, v)) {
                return Evaluated{Literal{Null{}}};
            }
            Literal negated{.value = -v};
            if (const Literal& operand = get<Literal>(value.value); operand.digits.length > 0) {
                bool negative  = operand.digits.c_str[0] == '-';
                negated.digits = negative ? AutoString8(slice(operand.digits, 1, operand.digits.length)) : "-"_as + operand.digits;
            }
            return Evaluated{move(negated)};
        }
        // A VarInt operand happens whenever the unsigned literal overflowed S64 by exactly one
        // magnitude bit (e.g. `-9223372036854775808` parses as unary-minus of the positive
        // literal 9223372036854775808 = 2^63, one past S64::MAX) — negating can bring it back
        // in range, so re-narrow rather than falling through to as_s64 (which doesn't know
        // VarInt and would silently produce NULL).
        if (const VarInt* vi = as_value<VarInt>(value)) {
            VarInt negated   = *vi;
            negated.negative = !vi->negative;
            if (Optional<S64> narrowed = try_s64_from_varint(negated)) {
                return Evaluated{Literal{*narrowed}};
            }
            return Evaluated{Literal{move(negated)}};
        }
        if (const Duration* d = as_value<Duration>(value)) {
            return Evaluated{Literal{Duration{.months = -d->months, .days = -d->days, .nanoseconds = -d->nanoseconds}}};
        }
        S64 v;
        if (!as_s64(value, v)) {
            return Evaluated{Literal{Null{}}};
        }
        return Evaluated{Literal{-v}};
    }

    // Shared handler for all term variants that are identical between Term and TermWithIdentifiers.
    // Delegates arithmetic/function-call recursion through evaluate_term (TWI operands are always Term).
    template<typename V>
    static Evaluated evaluate_term_content(const V& v, const EvalContext& ctx) {
        using T = Decay<V>;
        if constexpr (SameAs<T, Literal>) {
            if (v.invalid != nullptr) {
                if (ctx.call_error != nullptr && !*ctx.call_error) {
                    *ctx.call_error = AutoString8(v.invalid);
                }
                return Evaluated{Literal{Null{}}};
            }
            return {v};
        } else if constexpr (SameAs<T, BindMarker>) {
            assert_true(v.index < ctx.values.length, "a marker has a value in every request");
            return evaluate_term(ctx.values[v.index], ctx);
        } else if constexpr (SameAs<T, MapLiteral> || SameAs<T, SetLiteral> || SameAs<T, ListOrVectorLiteral> || SameAs<T, UdtLiteral> || SameAs<T, TupleLiteral>) {
            return {v};
        } else if constexpr (SameAs<T, FunctionCall>) {
            return evaluate_function_call(v, ctx);
        } else if constexpr (SameAs<T, ArithmeticOperation>) {
            return visit(v.value, [&](const auto& arith_v) -> Evaluated {
                using AT = Decay<decltype(arith_v)>;
                if constexpr (SameAs<AT, UnaryMinusArithmeticOperation>) {
                    return evaluate_unary_minus(evaluate_term(arith_v.operand, ctx));
                } else if constexpr (SameAs<AT, BinaryArithmeticOperation>) {
                    return evaluate_binary_arithmetic(evaluate_term(arith_v.lhs, ctx), arith_v.op, evaluate_term(arith_v.rhs, ctx));
                } else {
                    static_assert(!SameAs<AT, AT>, "missing ArithmeticOperation case");
                    return Evaluated{Literal{Null{}}};
                }
            });
        } else if constexpr (SameAs<T, TypeHint>) {
            return evaluate_term(v.operand, ctx);
        } else if constexpr (SameAs<T, ColumnValue>) {
            return Evaluated{v};
        } else {
            static_assert(!SameAs<T, T>, "evaluate_term_content missing Term variant case");
            return Evaluated{Literal{Null{}}};
        }
    }

    static Evaluated evaluate_term(const Term& term, const EvalContext& ctx) {
        Evaluated out = visit(term.value, [&](const auto& v) -> Evaluated {
            return evaluate_term_content(v, ctx);
        });
        // @note a bound value has no parentheses, whatever encloses its marker
        out.parentheses = type_matches_tag<BindMarker>(term.value) ? U8(0) : term.parentheses;
        return out;
    }

    // a call's value and its type; empty when the call does not resolve or an argument does not
    // convert to its parameter's type
    struct TypedValue {
        ColumnValue value;
        type::Type  type;
    };

    static Optional<TypedValue> evaluate_typed_call(const FunctionCall& call, const EvalContext& ctx) {
        U64                                n = call.arguments.length;
        DynamicArray<Optional<TypedValue>> nested;
        DynamicArray<Evaluated>            evaluated;
        DynamicArray<functions::Argument>  args;
        resize(nested, n);
        reserve(evaluated, n);
        for (U64 i = 0; i < n; i++) {
            const Term& arg = call.arguments[i];
            if (type_matches_tag<FunctionCall>(arg.value)) {
                nested[i] = evaluate_typed_call(get<FunctionCall>(arg.value), ctx);
                if (!nested[i]) {
                    return {};
                }
                push_back(evaluated, Evaluated{Literal{Null{}}});
                push_back(args, functions::Argument{.type = nested[i]->type, .literal = nullptr, .text = {}});
                continue;
            }
            push_back(evaluated, evaluate_term(arg, ctx));
            const Evaluated&      e      = evaluated[i];
            Optional<type::Basic> hinted = outer_type_hint_basic(arg);
            push_back(args, functions::Argument{
                                .type    = hinted ? Optional<type::Type>{type::create_basic(*hinted)} : Optional<type::Type>{},
                                .literal = type_matches_tag<Literal>(e.value) ? &get<Literal>(e.value) : nullptr,
                                .text    = {},
                            });
        }
        auto resolved = functions::resolve(call.identifier, {args.ptr, args.length}, ctx.table);
        if (!resolved) {
            return {};
        }
        const functions::Resolution& r = *resolved;
        DynamicArray<ColumnValue>    values;
        for (U64 i = 0; i < n; i++) {
            if (nested[i]) {
                push_back(values, move(nested[i]->value));
                continue;
            }
            Optional<ColumnValue> v = io::resolve_evaluated(evaluated[i], r.parameters[i], ctx);
            if (!v) {
                return {};
            }
            push_back(values, move(*v));
        }
        functions::CallResult result = functions::call(r.id, {
                                                                 values.ptr, values.length
        },
                                                       functions::CallContext{.parameters = {r.parameters.ptr, r.parameters.length}, .table = ctx.table});
        if (!result && ctx.call_error != nullptr && !*ctx.call_error) {
            *ctx.call_error = move(result.error());
        }
        return TypedValue{.value = result ? move(*result) : ColumnValue{Null{}}, .type = r.return_type};
    }

    static Evaluated evaluate_function_call(const FunctionCall& call, const EvalContext& ctx) {
        for (const Term& argument : call.arguments) {
            if (holds_unset(argument, ctx)) {
                return Evaluated{Literal{Unset{}}};
            }
        }
        AutoString8 name = AutoString8(call.identifier);
        to_lowercase_inplace(name);
        if (functions::is_from_json(name) && call.arguments.length == 1) {
            Optional<ColumnValue> text = io::resolve_evaluated(
                evaluate_term(call.arguments[0], ctx), type::create_basic(type::Basic::text), ctx
            );
            return text && type_matches_tag<AutoString8>(*text) ? Evaluated{JsonText{.text = get<AutoString8>(*text)}} : Evaluated{Literal{Null{}}};
        }
        Optional<TypedValue> v = evaluate_typed_call(call, ctx);
        return v ? Evaluated{move(v->value)} : Evaluated{Literal{Null{}}};
    }

    static Evaluated evaluate_toi(const TermWithIdentifiers& twi, const EvalContext& ctx) {
        Evaluated out   = visit(twi.value, [&](const auto& v) -> Evaluated {
            using T = Decay<decltype(v)>;
            if constexpr (SameAs<T, AutoString8>) {
                assert_true(false, "planning rejects assignments that read a column");
                return Evaluated{Literal{Null{}}};
            } else if constexpr (SameAs<T, TOIArithmeticOperation>) {
                return visit(v.value, [&](const auto& arith_v) -> Evaluated {
                    using AT = Decay<decltype(arith_v)>;
                    if constexpr (SameAs<AT, TOIUnaryMinus>) {
                        return evaluate_unary_minus(evaluate_toi(arith_v.operand, ctx));
                    } else if constexpr (SameAs<AT, TOIBinaryArithmetic>) {
                        return evaluate_binary_arithmetic(evaluate_toi(arith_v.lhs, ctx), arith_v.op, evaluate_toi(arith_v.rhs, ctx));
                    } else {
                        static_assert(!SameAs<AT, AT>, "missing TOIArithmeticOperation case");
                        return Evaluated{Literal{Null{}}};
                    }
                });
            } else {
                return evaluate_term_content(v, ctx);
            }
        });
        out.parentheses = type_matches_tag<BindMarker>(twi.value) ? U8(0) : twi.parentheses;
        return out;
    }

    Evaluated evaluate(const Term& term, const EvalContext& ctx) {
        return evaluate_term(term, ctx);
    }
    Evaluated evaluate(const Term& term) {
        return evaluate_term(term, EvalContext{});
    }
    Evaluated evaluate(const TermWithIdentifiers& twi, const EvalContext& ctx) {
        return evaluate_toi(twi, ctx);
    }

    // ========================================================================
    // predicate helpers
    // ========================================================================
    static bool as_s64(const Evaluated& e, S64& out) {
        bool found = false;
        visit(e.value, [&](const auto& top) {
            using T = Decay<decltype(top)>;
            if constexpr (SameAs<T, Literal>) {
                visit(top.value, [&](const auto& v) {
                    using V = Decay<decltype(v)>;
                    if constexpr (SameAs<V, S64>) {
                        out   = v;
                        found = true;
                    } else if constexpr (SameAs<V, bool>) {
                        out   = v ? 1 : 0;
                        found = true;
                    }
                });
            } else if constexpr (SameAs<T, ColumnValue>) {
                visit(top, [&](const auto& cv) {
                    using V = Decay<decltype(cv)>;
                    if constexpr (SameAs<V, S64>) {
                        out   = cv;
                        found = true;
                    } else if constexpr (SameAs<V, S32>) {
                        out   = S64(cv);
                        found = true;
                    } else if constexpr (SameAs<V, S16>) {
                        out   = S64(cv);
                        found = true;
                    } else if constexpr (SameAs<V, U8>) {
                        out   = S64(cv);
                        found = true;
                    }
                });
            }
        });
        return found;
    }

    static bool as_f64(const Evaluated& e, F64& out) {
        bool found = false;
        visit(e.value, [&](const auto& top) {
            using T = Decay<decltype(top)>;
            if constexpr (SameAs<T, Literal>) {
                visit(top.value, [&](const auto& v) {
                    using V = Decay<decltype(v)>;
                    if constexpr (SameAs<V, F64>) {
                        out   = v;
                        found = true;
                    } else if constexpr (SameAs<V, S64>) {
                        out   = static_cast<F64>(v);
                        found = true;
                    }
                });
            } else if constexpr (SameAs<T, ColumnValue>) {
                visit(top, [&](const auto& cv) {
                    using V = Decay<decltype(cv)>;
                    if constexpr (SameAs<V, F64>) {
                        out   = cv;
                        found = true;
                    } else if constexpr (SameAs<V, F32>) {
                        out   = F64(cv);
                        found = true;
                    } else if constexpr (SameAs<V, S64>) {
                        out   = static_cast<F64>(cv);
                        found = true;
                    } else if constexpr (SameAs<V, S32>) {
                        out   = static_cast<F64>(cv);
                        found = true;
                    }
                });
            }
        });
        return found;
    }

    Optional<AutoString8> nested_literal_error(const Evaluated& value, const type::Type& type, const EvalContext& ctx) {
        const char* kind = "list";
        if (type_matches_tag<type::Vector>(type.value)) {
            kind = "vector";
        } else if (type_matches_tag<type::Set>(type.value)) {
            kind = "set";
        } else if (type_matches_tag<type::Map>(type.value)) {
            kind = "map";
        }
        auto nested = [&](const Term& t, const type::Type* sub) -> Optional<AutoString8> {
            Optional<type::Basic> hint = outer_type_hint_basic(t);
            if (hint && sub && type_matches_tag<type::Basic>(sub->value) && !type_compatible_for_assignment(*hint, get<type::Basic>(sub->value))) {
                return "Invalid "_as + kind + " literal: value of type " + to_str(*hint) + " is not of type " + to_str(get<type::Basic>(sub->value));
            }
            Evaluated e = evaluate_term(t, ctx);
            if (is_unset(e)) {
                return "Unset values are not allowed inside collections, tuples or user types"_as;
            }
            if (is_null(e)) {
                return "null is not supported inside collections"_as;
            }
            return sub ? nested_literal_error(e, *sub, ctx) : Optional<AutoString8>{};
        };
        if (const TupleLiteral* tl = type_matches_tag<TupleLiteral>(value.value) ? &get<TupleLiteral>(value.value) : nullptr) {
            const type::Tuple* tt = type_matches_tag<type::Tuple>(type.value) ? &get<type::Tuple>(type.value) : nullptr;
            for (U64 i = 0; i < tl->elements.length; i++) {
                Evaluated e = evaluate_term(tl->elements[i], ctx);
                if (is_unset(e)) {
                    return fmt("Invalid unset value for tuple field number %llu", (unsigned long long)i);
                }
                if (tt && i < tt->elements.length) {
                    if (Optional<AutoString8> err = nested_literal_error(e, tt->elements[i], ctx)) {
                        return err;
                    }
                }
            }
            return {};
        }
        if (const UdtLiteral* ul = type_matches_tag<UdtLiteral>(value.value) ? &get<UdtLiteral>(value.value) : nullptr) {
            const type::UDT* udt = type_matches_tag<type::UdtRef>(type.value) ? get<type::UdtRef>(type.value).udt : nullptr;
            for (const auto& field : ul->identifier_values) {
                Evaluated e = evaluate_term(field.second, ctx);
                if (is_unset(e)) {
                    return "Invalid unset value for field '"_as + field.first + "' of user defined type " + (udt ? String8(udt->name) : String8(""));
                }
                bool known = udt == nullptr;
                for (U64 i = 0; udt && i < udt->field_names.length; i++) {
                    if (udt->field_names[i] == String8(field.first)) {
                        known = true;
                        if (Optional<AutoString8> err = nested_literal_error(e, udt->field_types[i], ctx)) {
                            return err;
                        }
                    }
                }
                if (!known) {
                    return "Unknown field '"_as + field.first + "' in value of user defined type " + udt->name;
                }
            }
            return {};
        }
        const type::Type* element = type_matches_tag<type::Map>(type.value) ? nullptr : type::contained_type(type, false);
        if (type_matches_tag<ListOrVectorLiteral>(value.value)) {
            for (const Term& t : get<ListOrVectorLiteral>(value.value).elements) {
                if (Optional<AutoString8> err = nested(t, element)) {
                    return err;
                }
            }
        } else if (type_matches_tag<SetLiteral>(value.value)) {
            for (const Term& t : get<SetLiteral>(value.value).keys) {
                if (Optional<AutoString8> err = nested(t, element)) {
                    return err;
                }
            }
        } else if (type_matches_tag<MapLiteral>(value.value)) {
            const type::Map* mt = type_matches_tag<type::Map>(type.value) ? &get<type::Map>(type.value) : nullptr;
            for (const auto& kv : get<MapLiteral>(value.value).key_values) {
                if (Optional<AutoString8> err = nested(kv.first, mt ? &mt->key : nullptr)) {
                    return err;
                }
                if (Optional<AutoString8> err = nested(kv.second, mt ? &mt->value : nullptr)) {
                    return err;
                }
            }
        }
        return {};
    }
}
