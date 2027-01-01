module cql.engine.plan.values;

import plexdb.dynamic.tagged_union;
import plexdb.tagged_union;

import cql.engine.storage.io;
import cql.language.column_value;
import cql.language.term_text;

namespace cql::planner {
    // Cassandra's name for the kind of a constant
    static String8 constant_kind(const Literal& lit) {
        return visit(lit.value, [](const auto& v) -> String8 {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, S64> || SameAs<T, VarInt>) {
                return "INTEGER";
            } else if constexpr (SameAs<T, F64>) {
                return "FLOAT";
            } else if constexpr (SameAs<T, AutoString8>) {
                return "STRING";
            } else if constexpr (SameAs<T, bool>) {
                return "BOOLEAN";
            } else if constexpr (SameAs<T, UUID>) {
                return "UUID";
            } else if constexpr (SameAs<T, Duration>) {
                return "DURATION";
            } else {
                return "HEX";
            }
        });
    }

    Expected<ColumnValue, AutoString8> resolve_value(const Evaluated& value, String8 name, const type::Type& type, const EvalContext& ctx) {
        if (Optional<AutoString8> error = nested_literal_error(value, type, ctx)) {
            return Unexpected<AutoString8>{move(*error)};
        }
        if (Optional<ColumnValue> resolved = io::resolve_evaluated(value, type, ctx)) {
            return move(*resolved);
        }
        AutoString8 receiver = " for \""_as + name + "\" of type " + to_str(type);
        if (type_matches_tag<Literal>(value.value)) {
            const Literal& lit  = get<Literal>(value.value);
            AutoString8    text = type_matches_tag<AutoString8>(lit.value) ? get<AutoString8>(lit.value) : term_text(Term{.value = lit});
            return Unexpected<AutoString8>{"Invalid "_as + constant_kind(lit) + " constant (" + text + ")" + receiver};
        }
        if (type_matches_tag<type::Vector>(type.value)) {
            return Unexpected<AutoString8>{"Invalid vector literal for "_as + name + " of type " + to_str(type)};
        }
        return Unexpected<AutoString8>{"Invalid value"_as + receiver};
    }

    static Expected<PlannedValue, AutoString8> plan_term(const auto& term, AutoString8 name, type::Type type) {
        if (!is_constant(term)) {
            return PlannedValue{.name = move(name), .type = move(type), .source = &term};
        }
        auto value = resolve_value(evaluate(term, EvalContext{}), name, type, EvalContext{});
        if (!value) {
            return Unexpected<AutoString8>{move(value.error())};
        }
        return PlannedValue{.name = move(name), .type = move(type), .source = move(*value)};
    }

    Expected<PlannedValue, AutoString8> plan_value(const Term& term, AutoString8 name, type::Type type) {
        return plan_term(term, move(name), move(type));
    }

    Expected<PlannedValue, AutoString8> plan_value(const TermWithIdentifiers& term, AutoString8 name, type::Type type) {
        return plan_term(term, move(name), move(type));
    }

    Expected<Optional<ColumnValue>, AutoString8> bind_value(const PlannedValue& value, const EvalContext& ctx) {
        return visit(value.source, [&]<typename T>(const T& source) -> Expected<Optional<ColumnValue>, AutoString8> {
            if constexpr (SameAs<T, ColumnValue>) {
                return Optional<ColumnValue>{source};
            } else {
                Evaluated evaluated = evaluate(*source, ctx);
                if (is_unset(evaluated)) {
                    return Optional<ColumnValue>{};
                }
                auto resolved = resolve_value(evaluated, value.name, value.type, ctx);
                if (!resolved) {
                    return Unexpected<AutoString8>{move(resolved.error())};
                }
                return Optional<ColumnValue>{move(*resolved)};
            }
        });
    }

    Expected<Optional<S64>, AutoString8> bind_integer(const TaggedUnion<S64, BindMarker>& value, String8 name, const EvalContext& ctx) {
        if (type_matches_tag<S64>(value)) {
            return Optional<S64>{get<S64>(value)};
        }
        if (!type_matches_tag<BindMarker>(value)) {
            return Optional<S64>{};
        }
        Evaluated bound = evaluate(Term{.value = get<BindMarker>(value)}, ctx);
        if (is_unset(bound)) {
            return Optional<S64>{};
        }
        if (!type_matches_tag<Literal>(bound.value) || !type_matches_tag<S64>(get<Literal>(bound.value).value)) {
            return Unexpected<AutoString8>{"Invalid null value of "_as + name};
        }
        return Optional<S64>{get<S64>(get<Literal>(bound.value).value)};
    }

    Optional<AutoString8> type_hint_error(Optional<type::Basic> hint, const schema::Column& col) {
        Optional<type::Basic> receiver = type::as_basic(col.type);
        if (!hint || !receiver || type_compatible_for_assignment(*hint, *receiver)) {
            return {};
        }
        return "Cannot assign value of type "_as + to_str(*hint) + " to column " + col.name + " of type " + to_str(*receiver);
    }

    Optional<AutoString8> key_value_error(const schema::Column& col, const ColumnValue& value) {
        if (type_matches_tag<Null>(value)) {
            return "Invalid null value in condition for column "_as + col.name;
        }
        if (type_matches_tag<Empty>(value)) {
            return col.key_kind == schema::KeyKind::PartitionKey ? "Key may not be empty"_as : "Invalid empty value for clustering column "_as + col.name;
        }
        return {};
    }
}
