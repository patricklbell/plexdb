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
import cql.engine.storage.key;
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

    // Look up a column by name and return its value as Evaluated.
    static Evaluated lookup_column_value(const AutoString8& col_name, const EvalContext& ctx) {
        if (!ctx.table || !ctx.row_values) {
            return Evaluated{Literal{Null{}}};
        }
        Optional<U64> ci = schema::find_column(*ctx.table, col_name);
        return ci ? Evaluated{ctx.row_values[*ci]} : Evaluated{Literal{Null{}}};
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
    // bind marker resolution
    // ========================================================================
    static const Literal* lookup_positional_binding(const AutoString8& identifier, const EvalContext& ctx) {
        if (identifier.length == 0) {
            return nullptr;
        }
        if (identifier.c_str[0] == ':') {
            return nullptr;
        }
        U64 index = 0;
        for (U64 i = 0; i < identifier.length; i++) {
            if (identifier.c_str[i] < '0' || identifier.c_str[i] > '9') {
                return nullptr;
            }
            index = index * 10_u64 + static_cast<U64>(identifier.c_str[i] - '0');
        }
        if (index >= ctx.positional_bindings.length) {
            return nullptr;
        }
        return &ctx.positional_bindings[index];
    }

    static const Literal* lookup_named_binding(const AutoString8& identifier, const EvalContext& ctx) {
        if (identifier.length == 0) {
            return nullptr;
        }
        AutoString8 key = identifier;
        if (key.c_str[0] == ':') {
            AutoString8 stripped{key.length - 1};
            for (U64 i = 0; i < stripped.length; i++) {
                stripped.c_str[i] = key.c_str[i + 1];
            }
            key = move(stripped);
        }
        to_lowercase_inplace(key);
        for (U64 i = 0; i < ctx.named_bindings.length; i++) {
            AutoString8 name = ctx.named_bindings[i].first;
            to_lowercase_inplace(name);
            if (name == key) {
                return &ctx.named_bindings[i].second;
            }
        }
        return nullptr;
    }

    // ========================================================================
    // term evaluation
    // ========================================================================
    static Evaluated evaluate_term(const Term& term, const EvalContext& ctx);
    static Evaluated evaluate_toi(const TermWithIdentifiers& twi, const EvalContext& ctx);
    static Evaluated evaluate_function_call(const FunctionCall& call, const EvalContext& ctx);
    static bool      as_s64(const Evaluated& e, S64& out);
    static bool      as_f64(const Evaluated& e, F64& out);
    static bool      eval_is_null(const Evaluated& e);

    static bool eval_is_float_like(const Evaluated& e) {
        return as_value<F64>(e) != nullptr || as_value<F32>(e) != nullptr;
    }

    static bool eval_is_unset(const Evaluated& e) {
        return as_value<Unset>(e) != nullptr;
    }

    static Evaluated evaluate_binary_arithmetic(const Evaluated& lhs, ArithmeticOperator op, const Evaluated& rhs) {
        if (eval_is_unset(lhs) || eval_is_unset(rhs)) {
            return Evaluated{Literal{Unset{}}};
        }
        if (eval_is_null(lhs) || eval_is_null(rhs)) {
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
        if (eval_is_unset(value)) {
            return Evaluated{Literal{Unset{}}};
        }
        if (eval_is_null(value)) {
            return Evaluated{Literal{Null{}}};
        }
        if (eval_is_float_like(value)) {
            F64 v;
            if (!as_f64(value, v)) {
                return Evaluated{Literal{Null{}}};
            }
            return Evaluated{Literal{-v}};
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
            if (const Literal* c = lookup_positional_binding(v.identifier, ctx)) {
                return {*c};
            }
            if (const Literal* c = lookup_named_binding(v.identifier, ctx)) {
                return {*c};
            }
            // @note markers are substituted before execution; an unbound one would silently read as null
            assert_true(false, "unbound bind marker reached evaluation");
            return Evaluated{Literal{Null{}}};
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
        Evaluated out   = visit(term.value, [&](const auto& v) -> Evaluated {
            return evaluate_term_content(v, ctx);
        });
        out.parentheses = term.parentheses;
        return out;
    }

    // A call's value and its type; empty when the call does not resolve or an argument does not
    // convert to its parameter's type.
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
        functions::Resolved resolved = functions::resolve(call.identifier, {args.ptr, args.length}, ctx.table);
        if (!resolved.resolution) {
            return {};
        }
        const functions::Resolution& r = *resolved.resolution;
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
        if (result.error && ctx.call_error != nullptr && !*ctx.call_error) {
            *ctx.call_error = move(*result.error);
        }
        return TypedValue{.value = move(result.value), .type = r.return_type};
    }

    static Evaluated evaluate_function_call(const FunctionCall& call, const EvalContext& ctx) {
        AutoString8 name = AutoString8(call.identifier);
        to_lowercase_inplace(name);
        if ((name == String8("fromjson") || name == String8("system.fromjson")) && call.arguments.length == 1) {
            Optional<ColumnValue> text = io::resolve_evaluated(evaluate_term(call.arguments[0], ctx), type::create_basic(type::Basic::text), ctx);
            return text && type_matches_tag<AutoString8>(*text) ? Evaluated{JsonText{.text = get<AutoString8>(*text)}} : Evaluated{Literal{Null{}}};
        }
        Optional<TypedValue> v = evaluate_typed_call(call, ctx);
        return v ? Evaluated{move(v->value)} : Evaluated{Literal{Null{}}};
    }

    static Evaluated evaluate_toi(const TermWithIdentifiers& twi, const EvalContext& ctx) {
        Evaluated out   = visit(twi.value, [&](const auto& v) -> Evaluated {
            using T = Decay<decltype(v)>;
            if constexpr (SameAs<T, AutoString8>) {
                return lookup_column_value(v, ctx);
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
        out.parentheses = twi.parentheses;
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

    static bool eval_is_null(const Evaluated& e) {
        return as_value<Null>(e) != nullptr;
    }

    static S64 compare_evaluated(const Evaluated& lhs, const Evaluated& rhs, bool& comparable) {
        comparable = true;
        if (eval_is_null(lhs) || eval_is_null(rhs)) {
            comparable = false;
            return 0;
        }

        S64 l_int, r_int;
        if (as_s64(lhs, l_int) && as_s64(rhs, r_int)) {
            return l_int < r_int ? -1 : (l_int > r_int ? 1 : 0);
        }

        F64 l_flt, r_flt;
        if (as_f64(lhs, l_flt) && as_f64(rhs, r_flt)) {
            return l_flt < r_flt ? -1 : (l_flt > r_flt ? 1 : 0);
        }

        const AutoString8* ls = as_value<AutoString8>(lhs);
        const AutoString8* rs = as_value<AutoString8>(rhs);
        if (ls && rs) {
            U64 min_len = ls->length < rs->length ? ls->length : rs->length;
            for (U64 i = 0; i < min_len; i++) {
                if (ls->c_str[i] != rs->c_str[i]) {
                    return static_cast<U8>(ls->c_str[i]) < static_cast<U8>(rs->c_str[i]) ? -1 : 1;
                }
            }
            return ls->length < rs->length ? -1 : (ls->length > rs->length ? 1 : 0);
        }

        const UUID* lu = as_value<UUID>(lhs);
        const UUID* ru = as_value<UUID>(rhs);
        if (lu && ru) {
            for (U64 i = 0; i < UUID::length; i++) {
                if (lu->value[i] != ru->value[i]) {
                    return lu->value[i] < ru->value[i] ? -1 : 1;
                }
            }
            return 0;
        }

        comparable = false;
        return 0;
    }

    // @todo `contains` / `contains_key` residual evaluation: return false today so unindexed
    static bool apply_operator(S64 cmp, Operator op) {
        switch (op) {
            case Operator::eq:
                return cmp == 0;
            case Operator::ne:
                return cmp != 0;
            case Operator::lt:
                return cmp < 0;
            case Operator::le:
                return cmp <= 0;
            case Operator::gt:
                return cmp > 0;
            case Operator::ge:
                return cmp >= 0;
            case Operator::in:
                assert_not_implemented("apply_operator reached with IN; should be dispatched earlier");
                return false;
            case Operator::contains:
            case Operator::contains_key:
            case Operator::is_not:
            case Operator::like:
                return false;
        }
        assert_true(false, "unhandled Operator in apply_operator");
        return false;
    }

    // @note CONTAINS scans element values; CONTAINS KEY scans only the key half of a map.
    static bool evaluate_contains(const Evaluated& lhs, const Evaluated& rhs, bool match_keys) {
        if (!type_matches_tag<ColumnValue>(lhs.value)) {
            return false;
        }
        const ColumnValue& cv = get<ColumnValue>(lhs.value);
        return visit(cv, [&](const auto& col) -> bool {
            using T = RemoveCVRef<decltype(col)>;
            if constexpr (SameAs<T, DynamicArray<NestedColumnValue>>) {
                if (match_keys) {
                    return false; // CONTAINS KEY is invalid on list/vector
                }
                for (const auto& e : col) {
                    bool comparable = false;
                    S64  cmp        = compare_evaluated(Evaluated{e.value}, rhs, comparable);
                    if (comparable && cmp == 0) {
                        return true;
                    }
                }
                return false;
            } else if constexpr (SameAs<T, DynamicSet<NestedColumnValue>>) {
                if (match_keys) {
                    return false;
                }
                for (auto it = col.begin(); it != col.end(); ++it) {
                    bool comparable = false;
                    S64  cmp        = compare_evaluated(Evaluated{(*it).value}, rhs, comparable);
                    if (comparable && cmp == 0) {
                        return true;
                    }
                }
                return false;
            } else if constexpr (SameAs<T, DynamicMap<NestedColumnValue, NestedColumnValue>>) {
                for (auto it = col.begin(); it != col.end(); ++it) {
                    const NestedColumnValue& side       = match_keys ? (*it).first : (*it).second;
                    bool                     comparable = false;
                    S64                      cmp        = compare_evaluated(Evaluated{side.value}, rhs, comparable);
                    if (comparable && cmp == 0) {
                        return true;
                    }
                }
                return false;
            } else {
                return false; // CONTAINS on non-collection column type — caller already rejected at plan time.
            }
        });
    }

    // The type CONTAINS (or CONTAINS KEY) searches a collection of type `t` for, or null when `t` is not one.
    static const type::Type* contained_type(const type::Type& t, bool match_keys) {
        if (type_matches_tag<type::List>(t.value) && !match_keys) {
            return &get<type::List>(t.value).element;
        }
        if (type_matches_tag<type::Set>(t.value) && !match_keys) {
            return &get<type::Set>(t.value).key;
        }
        if (type_matches_tag<type::Map>(t.value)) {
            return match_keys ? &get<type::Map>(t.value).key : &get<type::Map>(t.value).value;
        }
        return nullptr;
    }

    // CONTAINS with the searched value resolved to the collection's element (or key) type.
    static bool evaluate_typed_contains(const ColumnValue& collection, const Evaluated& rhs, const type::Type& searched, bool match_keys, const EvalContext& ctx) {
        Optional<ColumnValue> wanted = io::resolve_evaluated(rhs, searched, ctx);
        if (!wanted || type_matches_tag<Null>(*wanted)) {
            return false;
        }
        auto matches = [&](const NestedColumnValue& e) {
            return compare_typed_values(e.value, *wanted, searched) == 0;
        };
        return visit(collection, [&](const auto& col) -> bool {
            using T = RemoveCVRef<decltype(col)>;
            if constexpr (SameAs<T, DynamicArray<NestedColumnValue>> || SameAs<T, DynamicSet<NestedColumnValue>>) {
                for (const auto& e : col) {
                    if (matches(e)) {
                        return true;
                    }
                }
                return false;
            } else if constexpr (SameAs<T, DynamicMap<NestedColumnValue, NestedColumnValue>>) {
                for (const auto& kv : col) {
                    if (matches(match_keys ? kv.first : kv.second)) {
                        return true;
                    }
                }
                return false;
            } else {
                return false;
            }
        });
    }

    // Composite (collection, tuple, UDT) columns: the right-hand side is materialized as the
    // column's own type and compared with Cassandra's ordering.
    static Optional<S32> compare_composite_relation(const ColumnValue& lhs, const Evaluated& rhs, const type::Type& col_type, const EvalContext& ctx) {
        Optional<ColumnValue> rhs_cv = io::resolve_evaluated(rhs, col_type, ctx);
        if (!rhs_cv || type_matches_tag<Null>(*rhs_cv)) {
            return {};
        }
        return compare_typed_values(lhs, *rhs_cv, col_type);
    }

    // Compares a non-null row value with the right-hand side by the column's type, when the
    // right-hand side resolves to it; otherwise callers fall back to the untyped comparison, which
    // misorders uuid, timeuuid, varint and decimal and cannot compare blobs.
    // @note duration is unordered, so its result is only equal or not; the planner rejects slices on it
    static Optional<S32> compare_basic_relation(const ColumnValue& lhs, const Evaluated& rhs, type::Basic dtype) {
        if (type_matches_tag<Null>(lhs)) {
            return {};
        }
        Optional<ColumnValue> rhs_cv;
        if (type_matches_tag<Literal>(rhs.value)) {
            rhs_cv = io::resolve_literal_scalar(get<Literal>(rhs.value), type::Type{dtype});
        } else if (type_matches_tag<ColumnValue>(rhs.value)) {
            rhs_cv = get<ColumnValue>(rhs.value);
        }
        if (!rhs_cv.has_value() || type_matches_tag<Null>(*rhs_cv)) {
            return {};
        }
        if (dtype == type::Basic::duration) {
            return S32(!(get<Duration>(lhs) == get<Duration>(*rhs_cv)));
        }
        return compare_column_value(lhs, *rhs_cv, dtype);
    }

    static bool evaluate_column_relation(const WhereClause::ColumnExpressionRelation& cer, const EvalContext& ctx) {
        Optional<U64> col_ci = ctx.table ? schema::find_column(*ctx.table, cer.column.identifier) : Optional<U64>{};
        Evaluated     lhs    = (col_ci && ctx.row_values) ? Evaluated{ctx.row_values[*col_ci]} : Evaluated{Literal{Null{}}};

        if (cer.operator_ == Operator::contains || cer.operator_ == Operator::contains_key) {
            if (eval_is_null(lhs)) {
                return false;
            }
            Evaluated rhs = evaluate_term(cer.value, ctx);
            if (eval_is_null(rhs)) {
                return false;
            }
            bool match_keys = cer.operator_ == Operator::contains_key;
            if (const type::Type* searched = col_ci ? contained_type(ctx.table->cols[*col_ci].type, match_keys) : nullptr) {
                return evaluate_typed_contains(get<ColumnValue>(lhs.value), rhs, *searched, match_keys, ctx);
            }
            return evaluate_contains(lhs, rhs, match_keys);
        }

        const bool composite_col = col_ci && !type_matches_tag<type::Basic>(ctx.table->cols[*col_ci].type.value);
        if (composite_col && type_matches_tag<ColumnValue>(lhs.value) && type_matches_tag<Null>(get<ColumnValue>(lhs.value))) {
            return false;
        }

        if (cer.operator_ == Operator::in) {
            // Check membership: rhs is a TupleLiteral or ListOrVectorLiteral.
            Evaluated rhs     = evaluate_term(cer.value, ctx);
            bool      matched = visit(rhs.value, [&](const auto& list) -> bool {
                using LT = RemoveCVRef<decltype(list)>;
                if constexpr (SameAs<LT, TupleLiteral> || SameAs<LT, ListOrVectorLiteral>) {
                    const bool typed = col_ci && type_matches_tag<ColumnValue>(lhs.value) && !type_matches_tag<Null>(get<ColumnValue>(lhs.value));
                    for (const Term& elem : list.elements) {
                        Evaluated elem_val = evaluate_term(elem, ctx);
                        if (typed) {
                            Optional<S32> c = compare_composite_relation(get<ColumnValue>(lhs.value), elem_val, ctx.table->cols[*col_ci].type, ctx);
                            if (c && *c == 0) {
                                return true;
                            }
                            if (c || composite_col) {
                                continue;
                            }
                        }
                        bool comparable;
                        S64  cmp = compare_evaluated(lhs, elem_val, comparable);
                        if (comparable && cmp == 0) {
                            return true;
                        }
                    }
                    return false;
                }
                // Single bound value (e.g. IN ?)
                bool comparable;
                S64  cmp = compare_evaluated(lhs, rhs, comparable);
                return comparable && cmp == 0;
            });
            return matched;
        }

        Evaluated rhs = evaluate_term(cer.value, ctx);

        if (composite_col && type_matches_tag<ColumnValue>(lhs.value)) {
            Optional<S32> c = compare_composite_relation(get<ColumnValue>(lhs.value), rhs, ctx.table->cols[*col_ci].type, ctx);
            return c.has_value() && apply_operator(*c, cer.operator_);
        }

        if (type_matches_tag<ColumnValue>(lhs.value) && type_matches_tag<type::Basic>(ctx.table->cols[*col_ci].type.value)) {
            if (Optional<S32> cmp = compare_basic_relation(get<ColumnValue>(lhs.value), rhs, get<type::Basic>(ctx.table->cols[*col_ci].type.value))) {
                return apply_operator(*cmp, cer.operator_);
            }
        }

        bool comparable;
        S64  cmp = compare_evaluated(lhs, rhs, comparable);
        if (!comparable) {
            return false;
        }
        return apply_operator(cmp, cer.operator_);
    }

    // Compares the named column of the current row with `rhs`, resolving `rhs` to the column's type
    // when that type is a collection, tuple or UDT.
    static S64 compare_row_column(const AutoString8& col_name, const Evaluated& rhs, const EvalContext& ctx, bool& comparable) {
        Optional<U64> ci = ctx.table ? schema::find_column(*ctx.table, col_name) : Optional<U64>{};
        if (ci && ctx.row_values && !type_matches_tag<type::Basic>(ctx.table->cols[*ci].type.value)) {
            const ColumnValue& cv = ctx.row_values[*ci];
            if (type_matches_tag<Null>(cv)) {
                comparable = false;
                return 0;
            }
            Optional<S32> c = compare_composite_relation(cv, rhs, ctx.table->cols[*ci].type, ctx);
            comparable      = c.has_value();
            return c ? *c : 0;
        }
        if (ci && ctx.row_values) {
            if (Optional<S32> c = compare_basic_relation(ctx.row_values[*ci], rhs, get<type::Basic>(ctx.table->cols[*ci].type.value))) {
                comparable = true;
                return *c;
            }
        }
        return compare_evaluated(lookup_column_value(col_name, ctx), rhs, comparable);
    }

    static bool is_unset_eval(const Evaluated& e) {
        return type_matches_tag<Literal>(e.value) && type_matches_tag<Unset>(get<Literal>(e.value).value);
    }

    Optional<AutoString8> nested_literal_error(const Evaluated& value, const type::Type& type, const EvalContext& ctx) {
        const char* kind   = type_matches_tag<type::Vector>(type.value) ? "vector" : type_matches_tag<type::Set>(type.value) ? "set"
                                                                               : type_matches_tag<type::Map>(type.value)     ? "map"
                                                                                                                             : "list";
        auto        nested = [&](const Term& t, const type::Type* sub) -> Optional<AutoString8> {
            Optional<type::Basic> hint = outer_type_hint_basic(t);
            if (hint && sub && type_matches_tag<type::Basic>(sub->value) && !type_compatible_for_assignment(*hint, get<type::Basic>(sub->value))) {
                return AutoString8("Invalid ") + kind + " literal: value of type " + to_str(*hint) + " is not of type " + to_str(get<type::Basic>(sub->value));
            }
            Evaluated e = evaluate_term(t, ctx);
            if (is_unset_eval(e)) {
                return AutoString8("Unset values are not allowed inside collections, tuples or user types");
            }
            if (eval_is_null(e)) {
                return AutoString8("null is not supported inside collections");
            }
            return sub ? nested_literal_error(e, *sub, ctx) : Optional<AutoString8>{};
        };
        if (const TupleLiteral* tl = type_matches_tag<TupleLiteral>(value.value) ? &get<TupleLiteral>(value.value) : nullptr) {
            const type::Tuple* tt = type_matches_tag<type::Tuple>(type.value) ? &get<type::Tuple>(type.value) : nullptr;
            for (U64 i = 0; i < tl->elements.length; i++) {
                Evaluated e = evaluate_term(tl->elements[i], ctx);
                if (is_unset_eval(e)) {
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
                if (is_unset_eval(e)) {
                    return AutoString8("Invalid unset value for field '") + field.first + "' of user defined type " + (udt ? String8(udt->name) : String8(""));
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
                    return AutoString8("Unknown field '") + field.first + "' in value of user defined type " + udt->name;
                }
            }
            return {};
        }
        const type::Type* element = type_matches_tag<type::List>(type.value)   ? &get<type::List>(type.value).element
                                  : type_matches_tag<type::Vector>(type.value) ? &get<type::Vector>(type.value).element
                                  : type_matches_tag<type::Set>(type.value)    ? &get<type::Set>(type.value).key
                                                                               : nullptr;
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

    bool evaluate_where(TArrayView<const WhereClause::Relation> predicates, const EvalContext& ctx) {
        for (U64 i = 0; i < predicates.length; i++) {
            bool passes = visit(predicates[i].value, [&](const auto& value) -> bool {
                using T = Decay<decltype(value)>;
                if constexpr (SameAs<T, WhereClause::ColumnExpressionRelation>) {
                    return evaluate_column_relation(value, ctx);
                } else if constexpr (SameAs<T, WhereClause::TupleExpressionRelation>) {
                    if (value.operator_ == Operator::in) {
                        // (col1 [, col2]) IN ((v0a [, v0b]), (v1a [, v1b]))
                        // Each value-tuple in value.values must be compared against row columns.
                        for (const Term& val_term : value.values) {
                            bool tuple_matches = visit(val_term.value, [&](const auto& v) -> bool {
                                using VT = RemoveCVRef<decltype(v)>;
                                if constexpr (SameAs<VT, TupleLiteral>) {
                                    for (U64 ci = 0; ci < v.elements.length && ci < value.columns.length; ci++) {
                                        bool comp = false;
                                        if (compare_row_column(value.columns[ci].identifier, evaluate_term(v.elements[ci], ctx), ctx, comp) != 0 || !comp) {
                                            return false;
                                        }
                                    }
                                    return true;
                                } else {
                                    if (value.columns.length == 0) {
                                        return false;
                                    }
                                    bool comp = false;
                                    return compare_row_column(value.columns[0].identifier, evaluate_term(val_term, ctx), ctx, comp) == 0 && comp;
                                }
                            });
                            if (tuple_matches) {
                                return true;
                            }
                        }
                        return false;
                    }
                    if (!tuple_rhs_is_compatible(value)) {
                        return true;
                    }
                    if (value.operator_ == Operator::eq) {
                        for (U64 ci = 0; ci < value.columns.length; ci++) {
                            bool comp = false;
                            if (compare_row_column(value.columns[ci].identifier, evaluate_term(tuple_value_at(value, ci), ctx), ctx, comp) != 0 || !comp) {
                                return false;
                            }
                        }
                        return true;
                    }
                    if (is_inequality(value.operator_)) {
                        for (U64 ci = 0; ci < value.columns.length; ci++) {
                            bool comparable = false;
                            S64  cmp        = compare_row_column(value.columns[ci].identifier, evaluate_term(tuple_value_at(value, ci), ctx), ctx, comparable);
                            if (!comparable) {
                                return false;
                            }
                            if (cmp == 0) {
                                continue;
                            }
                            return apply_operator(cmp, value.operator_);
                        }
                        // all components equal: pass on le/ge, fail on lt/gt
                        return value.operator_ == Operator::le || value.operator_ == Operator::ge;
                    }
                    return true;
                } else if constexpr (SameAs<T, WhereClause::TokenRelation>) {
                    if (!ctx.table || !ctx.row_values) {
                        return true;
                    }
                    TArrayView<const ColumnValue, U64> row_view{ctx.row_values, ctx.table->cols.length};
                    S64                                lhs_tok = key::compute_partition_token(*ctx.table, row_view);
                    Evaluated                          lhs{Literal{lhs_tok}};
                    Evaluated                          rhs        = evaluate_term(value.value, ctx);
                    bool                               comparable = false;
                    S64                                cmp        = compare_evaluated(lhs, rhs, comparable);
                    if (!comparable) {
                        return false;
                    }
                    return apply_operator(cmp, value.operator_);
                } else if constexpr (SameAs<T, WhereClause::SubscriptedRelation>) {
                    // Look up the map column, fetch m[k], compare to v.
                    Evaluated map_eval = lookup_column_value(value.column.identifier, ctx);
                    if (!type_matches_tag<ColumnValue>(map_eval.value)) {
                        return false;
                    }
                    const ColumnValue& cv = get<ColumnValue>(map_eval.value);
                    if (!type_matches_tag<DynamicMap<NestedColumnValue, NestedColumnValue>>(cv)) {
                        return false;
                    }
                    const auto& dm       = get<DynamicMap<NestedColumnValue, NestedColumnValue>>(cv);
                    Evaluated   key_eval = evaluate_term(value.subscript, ctx);
                    Evaluated   rhs      = evaluate_term(value.value, ctx);
                    for (auto it = dm.begin(); it != dm.end(); ++it) {
                        const auto& entry     = *it;
                        Evaluated   entry_key = Evaluated{ColumnValue{entry.first.value}};
                        bool        key_comp  = false;
                        if (compare_evaluated(entry_key, key_eval, key_comp) == 0 && key_comp) {
                            Evaluated entry_val = Evaluated{ColumnValue{entry.second.value}};
                            bool      cmp_ok    = false;
                            S64       cmp       = compare_evaluated(entry_val, rhs, cmp_ok);
                            if (!cmp_ok) {
                                return false;
                            }
                            return apply_operator(cmp, value.operator_);
                        }
                    }
                    return false;
                } else {
                    static_assert(!SameAs<T, T>, "missing WHERE relation type");
                    return false;
                }
            });
            if (!passes) {
                return false;
            }
        }
        return true;
    }
}
