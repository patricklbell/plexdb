module cql.engine.storage.io.evaluator;

import plexdb.base;
import plexdb.tagged_union;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.language.column_value;
import cql.engine.execute.evaluator;
import cql.engine.storage.io.codec;
import cql.language.codec;
import cql.engine.execute.literal_widen;
import cql.language.types;
import cql.language.statements;
import cql.engine.execute.json;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;
using namespace cql::io;

namespace cql::io {
    bool evaluated_exceeds_max_key_size(const Evaluated& eval) {
        if (!type_matches_tag<Literal>(eval.value)) {
            return false;
        }
        return visit(get<Literal>(eval.value).value, [](const auto& v) -> bool {
            using T = Decay<decltype(v)>;
            if constexpr (SameAs<T, AutoString8>) {
                return v.length > MAX_CQL_KEY_VALUE_BYTES;
            } else if constexpr (SameAs<T, Blob> || SameAs<T, Hex>) {
                return v.value.length > MAX_CQL_KEY_VALUE_BYTES;
            } else {
                return false;
            }
        });
    }

    static bool is_integer(type::Basic b) {
        return b == type::Basic::tinyint || b == type::Basic::smallint || b == type::Basic::int_ || b == type::Basic::date || b == type::Basic::bigint || b == type::Basic::timestamp || b == type::Basic::counter || b == type::Basic::time;
    }

    static bool is_floating(type::Basic b) {
        return b == type::Basic::float_ || b == type::Basic::double_;
    }

    // @note narrowing truncates, as Cassandra does for an out-of-range literal
    static ColumnValue narrow_integer(S64 v, type::Basic b) {
        switch (b) {
            case type::Basic::tinyint:
                return ColumnValue{U8(S8(v))};
            case type::Basic::smallint:
                return ColumnValue{S16(v)};
            case type::Basic::int_:
            case type::Basic::date:
                return ColumnValue{S32(v)};
            default:
                return ColumnValue{v};
        }
    }

    // @note every NaN is stored as the canonical quiet NaN, so NaN and -NaN are one key
    static ColumnValue narrow_floating(F64 v, type::Basic b) {
        F64 canonical = v != v ? __builtin_nan("") : v;
        return b == type::Basic::float_ ? ColumnValue{F32(canonical)} : ColumnValue{canonical};
    }

    // whether a literal held as T can be written to a column of type `b`
    template<typename T>
    static bool literal_fits(type::Basic b) {
        if constexpr (SameAs<T, S64>) {
            return is_integer(b);
        } else if constexpr (SameAs<T, F64>) {
            return is_floating(b);
        } else if constexpr (SameAs<T, bool>) {
            return b == type::Basic::boolean;
        } else if constexpr (SameAs<T, Null>) {
            return true;
        } else if constexpr (SameAs<T, Unset>) {
            return false;
        } else if constexpr (SameAs<T, Hex>) {
            return b == type::Basic::hex;
        } else if constexpr (SameAs<T, AutoString8>) {
            return b == type::Basic::text || b == type::Basic::varchar || b == type::Basic::ascii;
        } else if constexpr (SameAs<T, Blob>) {
            return b == type::Basic::blob || b == type::Basic::hex;
        } else if constexpr (SameAs<T, UUID>) {
            return b == type::Basic::uuid || b == type::Basic::timeuuid;
        } else if constexpr (SameAs<T, Duration>) {
            return b == type::Basic::duration;
        } else if constexpr (SameAs<T, VarInt>) {
            return b == type::Basic::varint;
        } else {
            static_assert(!SameAs<T, T>, "missing literal case");
            return false;
        }
    }

    // whether `v` fits an integer type of narrower range than S64
    static bool integer_in_range(S64 v, type::Basic b) {
        switch (b) {
            case type::Basic::tinyint:
                return v >= -128 && v <= 127;
            case type::Basic::smallint:
                return v >= -32768 && v <= 32767;
            case type::Basic::int_:
                return v >= S64(MIN_S32) && v <= S64(MAX_S32);
            case type::Basic::date:
                return v >= 0 && v <= S64(MAX_U32);
            case type::Basic::time:
                return v >= 0 && v < 86'400'000'000'000LL;
            default:
                return true;
        }
    }

    Optional<ColumnValue> resolve_literal_scalar(const Literal& lit, const type::Type& cdtype) {
        if (type_matches_tag<Null>(lit.value)) {
            return ColumnValue{Null{}};
        }
        if (!type_matches_tag<type::Basic>(cdtype.value)) {
            return {};
        }
        type::Basic b = get<type::Basic>(cdtype.value);
        return visit(lit.value, [&](const auto& c) -> Optional<ColumnValue> {
            using T = Decay<decltype(c)>;

            // Cassandra has no dedicated varint/decimal/inet literal syntax — the grammar
            // reuses the generic integer/float/string constants and the target column's
            // declared type decides how they widen (cassandra.apache.org/doc/4.1/cassandra/
            // cql/types.html "Constants supported"), so these widenings come before literal_fits.
            if constexpr (SameAs<T, VarInt>) {
                if (b == type::Basic::varint) {
                    return ColumnValue{c};
                }
                if (b == type::Basic::decimal) {
                    return ColumnValue{
                        Decimal{0, c}
                    };
                }
                // @note a varint literal is one that does not fit S64, so no narrower integer
                return {};
            }
            if constexpr (SameAs<T, F64>) {
                if (b == type::Basic::decimal) {
                    return ColumnValue{decimal_from_f64(c)};
                }
            }
            if constexpr (SameAs<T, S64>) {
                if (is_floating(b)) {
                    return narrow_floating(F64(c), b);
                }
                if (b == type::Basic::varint) {
                    return ColumnValue{varint_from_s64(c)};
                }
                if (b == type::Basic::decimal) {
                    return ColumnValue{
                        Decimal{0, varint_from_s64(c)}
                    };
                }
            }
            if constexpr (SameAs<T, AutoString8>) {
                if (b == type::Basic::date) {
                    Optional<S32> d = date_from_string(String8(c));
                    return d ? Optional<ColumnValue>{ColumnValue{*d}} : Optional<ColumnValue>{};
                }
                if (b == type::Basic::time) {
                    Optional<S64> t = time_from_string(String8(c));
                    return t ? Optional<ColumnValue>{ColumnValue{*t}} : Optional<ColumnValue>{};
                }
                if (b == type::Basic::timestamp) {
                    Optional<S64> t = timestamp_from_string(String8(c));
                    return t ? Optional<ColumnValue>{ColumnValue{*t}} : Optional<ColumnValue>{};
                }
                if (b == type::Basic::inet) {
                    Optional<Inet> parsed = inet_from_string(String8(c));
                    if (!parsed.has_value()) {
                        return {};
                    }
                    return ColumnValue{*parsed};
                }
            }

            if (!literal_fits<T>(b)) {
                return {};
            }
            if constexpr (SameAs<T, Null>) {
                // @note A null scalar carries no width; it is written via the column mask
                return ColumnValue{Null{}};
            } else if constexpr (SameAs<T, S64>) {
                if (!integer_in_range(c, b)) {
                    return {};
                }
                return narrow_integer(c, b);
            } else if constexpr (SameAs<T, bool>) {
                return ColumnValue{static_cast<U8>(c ? 1 : 0)};
            } else if constexpr (SameAs<T, F64>) {
                return narrow_floating(c, b);
            } else if constexpr (SameAs<T, AutoString8>) {
                return ColumnValue{AutoString8{c}}; // text/ascii/varchar are wire-identical
            } else if constexpr (SameAs<T, UUID>) {
                // @note a timeuuid is a version 1 uuid
                if (b == type::Basic::timeuuid && (c.value[6] >> 4) != 1) {
                    return {};
                }
                return ColumnValue{c};
            } else if constexpr (SameAs<T, Blob>) {
                return ColumnValue{c};
            } else if constexpr (SameAs<T, Hex>) {
                // hex columns read back as Blob; carry the raw bytes across.
                Blob out{};
                out.value = c.value;
                return ColumnValue{move(out)};
            } else if constexpr (SameAs<T, Duration>) {
                return ColumnValue{c};
            } else {
                return {}; // Unset — already rejected by the compatibility check above
            }
        });
    }

    // The type whose values a ColumnValue arm holds, for a value whose own type is not known.
    static Optional<type::Basic> representative_type(const ColumnValue& v) {
        return visit(v, [](const auto& x) -> Optional<type::Basic> {
            using X = Decay<decltype(x)>;
            if constexpr (SameAs<X, S64>) {
                return type::Basic::bigint;
            } else if constexpr (SameAs<X, S32>) {
                return type::Basic::int_;
            } else if constexpr (SameAs<X, S16>) {
                return type::Basic::smallint;
            } else if constexpr (SameAs<X, U8>) {
                return type::Basic::tinyint;
            } else if constexpr (SameAs<X, F64>) {
                return type::Basic::double_;
            } else if constexpr (SameAs<X, F32>) {
                return type::Basic::float_;
            } else if constexpr (SameAs<X, AutoString8>) {
                return type::Basic::text;
            } else if constexpr (SameAs<X, UUID>) {
                return type::Basic::uuid;
            } else if constexpr (SameAs<X, Inet>) {
                return type::Basic::inet;
            } else if constexpr (SameAs<X, VarInt>) {
                return type::Basic::varint;
            } else if constexpr (SameAs<X, Decimal>) {
                return type::Basic::decimal;
            } else if constexpr (SameAs<X, Duration>) {
                return type::Basic::duration;
            } else {
                return {};
            }
        });
    }

    // A function's result in the arm of a receiver whose values share its serialization: any value
    // as a blob's bytes, an integer as another integer type.
    static Optional<ColumnValue> in_receiver_arm(const ColumnValue& v, type::Basic to) {
        if (to == type::Basic::blob) {
            Optional<type::Basic> from = representative_type(v);
            if (!from) {
                return {};
            }
            Blob out{};
            codec::append_body(out.value, v, type::create_basic(*from));
            return ColumnValue{move(out)};
        }
        if (to == type::Basic::uuid && type_matches_tag<UUID>(v)) {
            return v;
        }
        if (to == type::Basic::varint) {
            Optional<type::Basic> from = representative_type(v);
            if (from && (*from == type::Basic::bigint || *from == type::Basic::int_ || *from == type::Basic::smallint)) {
                S64 i = type_matches_tag<S64>(v) ? get<S64>(v) : type_matches_tag<S32>(v) ? S64(get<S32>(v))
                                                                                          : S64(get<S16>(v));
                return ColumnValue{varint_from_s64(i)};
            }
        }
        return {};
    }

    // `(x)` for a tuple receiver: the tuple whose first element is `x`, the rest null.
    static Optional<ColumnValue> resolve_one_element_tuple(const Evaluated& eval, const type::Tuple& tup, const EvalContext& ctx) {
        if (tup.elements.length == 0) {
            return {};
        }
        Evaluated element           = eval;
        element.parentheses         = U8(eval.parentheses - 1);
        Optional<ColumnValue> first = resolve_evaluated(element, tup.elements[0], ctx);
        if (!first) {
            return {};
        }
        DynamicArray<NestedColumnValue> arr{};
        push_back(arr, NestedColumnValue{move(*first)});
        for (U64 i = 1; i < tup.elements.length; i++) {
            push_back(arr, NestedColumnValue{ColumnValue{Null{}}});
        }
        return ColumnValue{move(arr)};
    }

    Optional<ColumnValue> resolve_evaluated(const Evaluated& eval, const type::Type& cdtype, const EvalContext& ctx) {
        // @note a value that is already typed, such as a bound one, has no parentheses of its own
        if (eval.parentheses > 0 && type_matches_tag<type::Tuple>(cdtype.value) && !type_matches_tag<ColumnValue>(eval.value)) {
            return resolve_one_element_tuple(eval, get<type::Tuple>(cdtype.value), ctx);
        }
        return visit(eval.value, [&](const auto& cv) -> Optional<ColumnValue> {
            using T = Decay<decltype(cv)>;
            if constexpr (SameAs<T, JsonText>) {
                json::Converted term = json::term_from_json(cv.text, cdtype);
                return term.term ? resolve_evaluated(evaluate(*term.term, ctx), cdtype, ctx) : Optional<ColumnValue>{};
            } else if constexpr (SameAs<T, ColumnValue>) {
                if (type_matches_tag<Empty>(cv)) {
                    return type_matches_tag<type::Basic>(cdtype.value) ? Optional<ColumnValue>{cv} : Optional<ColumnValue>{};
                }
                if (!type_matches_tag<type::Basic>(cdtype.value) || type_matches_tag<Null>(cv) || codec::holds(cv, get<type::Basic>(cdtype.value))) {
                    return cv;
                }
                return in_receiver_arm(cv, get<type::Basic>(cdtype.value));
            } else if constexpr (SameAs<T, Literal>) {
                return resolve_literal_scalar(cv, cdtype);
            } else if constexpr (SameAs<T, ListOrVectorLiteral>) {
                const type::Type* el_type = nullptr;
                if (type_matches_tag<type::List>(cdtype.value)) {
                    el_type = &get<type::List>(cdtype.value).element;
                } else if (type_matches_tag<type::Vector>(cdtype.value)) {
                    if (cv.elements.length != get<type::Vector>(cdtype.value).count) {
                        return {};
                    }
                    el_type = &get<type::Vector>(cdtype.value).element;
                } else {
                    return {};
                }
                DynamicArray<NestedColumnValue> arr{};
                for (U64 i = 0; i < cv.elements.length; i++) {
                    Optional<ColumnValue> ev = resolve_evaluated(evaluate(cv.elements[i], ctx), *el_type, ctx);
                    if (!ev.has_value()) {
                        return {};
                    }
                    push_back(arr, NestedColumnValue{move(*ev)});
                }
                return ColumnValue{move(arr)};
            } else if constexpr (SameAs<T, SetLiteral>) {
                if (cv.keys.length == 0 && type_matches_tag<type::Map>(cdtype.value)) {
                    return ColumnValue{DynamicMap<NestedColumnValue, NestedColumnValue>{}};
                }
                if (!type_matches_tag<type::Set>(cdtype.value)) {
                    return {};
                }
                const type::Type&             key_type = get<type::Set>(cdtype.value).key;
                DynamicSet<NestedColumnValue> s{};
                for (U64 i = 0; i < cv.keys.length; i++) {
                    Optional<ColumnValue> ev = resolve_evaluated(evaluate(cv.keys[i], ctx), key_type, ctx);
                    if (!ev.has_value()) {
                        return {};
                    }
                    insert(s, NestedColumnValue{move(*ev)});
                }
                return ColumnValue{move(s)};
            } else if constexpr (SameAs<T, MapLiteral>) {
                if (!type_matches_tag<type::Map>(cdtype.value)) {
                    return {};
                }
                const auto&                                      m = get<type::Map>(cdtype.value);
                DynamicMap<NestedColumnValue, NestedColumnValue> out{};
                for (U64 i = 0; i < cv.key_values.length; i++) {
                    Optional<ColumnValue> k = resolve_evaluated(evaluate(cv.key_values[i].first, ctx), m.key, ctx);
                    Optional<ColumnValue> v = resolve_evaluated(evaluate(cv.key_values[i].second, ctx), m.value, ctx);
                    if (!k.has_value() || !v.has_value()) {
                        return {};
                    }
                    insert(out, NestedColumnValue{move(*k)}, NestedColumnValue{move(*v)});
                }
                return ColumnValue{move(out)};
            } else if constexpr (SameAs<T, TupleLiteral>) {
                if (!type_matches_tag<type::Tuple>(cdtype.value)) {
                    return {};
                }
                const auto& tup = get<type::Tuple>(cdtype.value);
                if (cv.elements.length > tup.elements.length) {
                    return {};
                }
                DynamicArray<NestedColumnValue> arr{};
                for (U64 i = 0; i < tup.elements.length; i++) {
                    if (i < cv.elements.length) {
                        Optional<ColumnValue> ev = resolve_evaluated(evaluate(cv.elements[i], ctx), tup.elements[i], ctx);
                        if (!ev.has_value()) {
                            return {};
                        }
                        push_back(arr, NestedColumnValue{move(*ev)});
                    } else {
                        push_back(arr, NestedColumnValue{ColumnValue{Null{}}});
                    }
                }
                return ColumnValue{move(arr)};
            } else if constexpr (SameAs<T, UdtLiteral>) {
                if (!type_matches_tag<type::UdtRef>(cdtype.value)) {
                    return {};
                }
                type::UDT* u = get<type::UdtRef>(cdtype.value).udt;
                for (const auto& field : cv.identifier_values) {
                    bool known = false;
                    for (U64 j = 0; j < u->field_names.length; j++) {
                        known = known || String8(field.first) == u->field_names[j];
                    }
                    if (!known) {
                        return {};
                    }
                }
                DynamicArray<NestedColumnValue> arr{};
                for (U64 j = 0; j < u->field_types.length; j++) {
                    const Term* term = nullptr;
                    for (U64 i = 0; i < cv.identifier_values.length; i++) {
                        if (String8(cv.identifier_values[i].first) == u->field_names[j]) {
                            term = &cv.identifier_values[i].second;
                            break;
                        }
                    }
                    if (term == nullptr) {
                        push_back(arr, NestedColumnValue{ColumnValue{Null{}}});
                        continue;
                    }
                    Optional<ColumnValue> ev = resolve_evaluated(evaluate(*term, ctx), u->field_types[j], ctx);
                    if (!ev.has_value()) {
                        return {};
                    }
                    push_back(arr, NestedColumnValue{move(*ev)});
                }
                return ColumnValue{move(arr)};
            } else {
                static_assert(!SameAs<T, T>, "resolve_evaluated: unhandled Evaluated arm");
                return {};
            }
        });
    }

    bool can_write_evaluated_as_column_value(const Evaluated& evaluated, const type::Type& cdtype, const EvalContext& ctx) {
        return resolve_evaluated(evaluated, cdtype, ctx).has_value();
    }

    void write_evaluated_as_column_value(DynamicArray<U8>& out, const Evaluated& evaluated, const type::Type& cdtype, const EvalContext& ctx) {
        Optional<ColumnValue> cv = resolve_evaluated(evaluated, cdtype, ctx);
        assert_true(cv.has_value(), "invalid evaluated value for write");
        write_column_value(out, *cv, cdtype);
    }
}
