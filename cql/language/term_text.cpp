module cql.language.term_text;

import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;
import plexdb.tagged_union;

import cql.column_types;
import cql.column_types.big_int;
import cql.language.types;

using namespace cql::column_types;

namespace cql {
    static AutoString8 constant_text(const Literal& constant) {
        return visit(constant.value, [&]<typename T>(const T& v) -> AutoString8 {
            if constexpr (SameAs<T, AutoString8>) {
                return "'"_as + v + "'";
            } else if constexpr (SameAs<T, S64>) {
                return plexdb::to_str(v);
            } else if constexpr (SameAs<T, F64>) {
                if (constant.digits.length > 0) {
                    return constant.digits;
                }
                if (__builtin_isnan(v)) {
                    return "NaN"_as;
                }
                if (!__builtin_isfinite(v)) {
                    return AutoString8(v < 0 ? "-Infinity" : "Infinity");
                }
                AutoString8 text  = fmt("%g", v);
                bool        whole = v > -1e6 && v < 1e6 && v == F64(S64(v));
                return whole ? text + ".0" : move(text);
            } else if constexpr (SameAs<T, bool>) {
                return AutoString8(v ? "true" : "false");
            } else if constexpr (SameAs<T, Null>) {
                return "NULL"_as;
            } else if constexpr (SameAs<T, VarInt>) {
                return AutoString8(v.negative ? "-" : "") + big_digits(big_from_varint(v));
            } else if constexpr (SameAs<T, Duration>) {
                return plexdb::to_str(v);
            } else if constexpr (SameAs<T, Unset>) {
                return "<unset>"_as;
            } else if constexpr (SameAs<T, UUID>) {
                return plexdb::to_str(ColumnValue{v}, Basic::uuid);
            } else if constexpr (SameAs<T, Hex> || SameAs<T, Blob>) {
                return "0x"_as + bytes_to_hex(v.value.ptr, v.value.length);
            } else {
                return "..."_as;
            }
        });
    }

    static AutoString8 elements_text(const DynamicArray<Term>& elements) {
        DynamicArray<AutoString8> texts;
        for (const Term& element : elements) {
            push_back(texts, term_text(element));
        }
        return join(texts, ", ");
    }

    static AutoString8 unparenthesized_text(const Term& term) {
        return visit(term.value, []<typename T>(const T& v) -> AutoString8 {
            if constexpr (SameAs<T, Literal>) {
                return constant_text(v);
            } else if constexpr (SameAs<T, ListOrVectorLiteral>) {
                return "["_as + elements_text(v.elements) + "]";
            } else if constexpr (SameAs<T, SetLiteral>) {
                return "{"_as + elements_text(v.keys) + "}";
            } else if constexpr (SameAs<T, TupleLiteral>) {
                return "("_as + elements_text(v.elements) + ")";
            } else if constexpr (SameAs<T, MapLiteral>) {
                DynamicArray<AutoString8> entries;
                for (const auto& entry : v.key_values) {
                    push_back(entries, term_text(entry.first) + ": " + term_text(entry.second));
                }
                return "{"_as + join(entries, ", ") + "}";
            } else if constexpr (SameAs<T, UdtLiteral>) {
                DynamicArray<AutoString8> fields;
                for (const auto& field : v.identifier_values) {
                    push_back(fields, field.first + ": " + term_text(field.second));
                }
                return "{"_as + join(fields, ", ") + "}";
            } else if constexpr (SameAs<T, ArithmeticOperation>) {
                if (type_matches_tag<UnaryMinusArithmeticOperation>(v.value)) {
                    return "-"_as + term_text(get<UnaryMinusArithmeticOperation>(v.value).operand);
                }
                const auto& operation = get<BinaryArithmeticOperation>(v.value);
                return term_text(operation.lhs) + " " + operator_text(operation.op) + " " + term_text(operation.rhs);
            } else if constexpr (SameAs<T, TypeHint>) {
                return "("_as + to_str(v.type) + ")" + term_text(v.operand);
            } else {
                return "?"_as;
            }
        });
    }

    AutoString8 term_text(const Term& term) {
        AutoString8 text = term.bound ? "?"_as : unparenthesized_text(term);
        for (U8 i = 0; i < term.parentheses; i++) {
            text = "("_as + text + ")";
        }
        return text;
    }
}
