module cql.engine.plan.values;

import plexdb.dynamic.tagged_union;
import plexdb.tagged_union;

import cql.engine.storage.io;
import cql.language.column_value;
import cql.language.statements;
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
