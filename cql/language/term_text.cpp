module cql.language.term_text;

import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;
import plexdb.tagged_union;

import cql.column_types;

using namespace cql::column_types;

namespace cql {
    static AutoString8 constant_text(const Literal& constant) {
        return visit(constant.value, []<typename T>(const T& v) -> AutoString8 {
            if constexpr (SameAs<T, AutoString8>) {
                return AutoString8("'") + v + "'";
            } else if constexpr (SameAs<T, S64>) {
                return plexdb::to_str(v);
            } else if constexpr (SameAs<T, F64>) {
                AutoString8 text  = fmt("%g", v);
                bool        whole = v > -1e6 && v < 1e6 && v == F64(S64(v));
                return whole ? text + ".0" : move(text);
            } else if constexpr (SameAs<T, bool>) {
                return AutoString8(v ? "true" : "false");
            } else if constexpr (SameAs<T, Null>) {
                return AutoString8("null");
            } else if constexpr (SameAs<T, Unset>) {
                return AutoString8("<unset>");
            } else if constexpr (SameAs<T, UUID>) {
                return plexdb::to_str(ColumnValue{v}, Basic::uuid);
            } else if constexpr (SameAs<T, Hex> || SameAs<T, Blob>) {
                return AutoString8("0x") + bytes_to_hex(v.value.ptr, v.value.length);
            } else {
                return AutoString8("...");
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

    AutoString8 term_text(const Term& term) {
        return visit(term.value, []<typename T>(const T& v) -> AutoString8 {
            if constexpr (SameAs<T, Literal>) {
                return constant_text(v);
            } else if constexpr (SameAs<T, ListOrVectorLiteral>) {
                return AutoString8("[") + elements_text(v.elements) + "]";
            } else if constexpr (SameAs<T, SetLiteral>) {
                return AutoString8("{") + elements_text(v.keys) + "}";
            } else if constexpr (SameAs<T, TupleLiteral>) {
                return AutoString8("(") + elements_text(v.elements) + ")";
            } else if constexpr (SameAs<T, MapLiteral>) {
                DynamicArray<AutoString8> entries;
                for (const auto& entry : v.key_values) {
                    push_back(entries, term_text(entry.first) + ": " + term_text(entry.second));
                }
                return AutoString8("{") + join(entries, ", ") + "}";
            } else if constexpr (SameAs<T, UdtLiteral>) {
                DynamicArray<AutoString8> fields;
                for (const auto& field : v.identifier_values) {
                    push_back(fields, field.first + ": " + term_text(field.second));
                }
                return AutoString8("{") + join(fields, ", ") + "}";
            } else {
                return AutoString8("?");
            }
        });
    }
}
