module;
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

module cql.engine.execute.functions;

import plexdb.base;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.column_types.vint;
import cql.language.codec;
import cql.language.column_value;
import cql.engine.execute.literal_widen;
import cql.engine.storage.key;

using namespace plexdb;
using namespace cql::column_types;

namespace cql::functions {
    // ========================================================================
    // unbounded integers, as little-endian 32-bit limbs of a magnitude
    // ========================================================================
    struct BigInt {
        bool              negative = false;
        DynamicArray<U32> limbs;
    };

    static void trim(BigInt& v) {
        while (v.limbs.length > 0 && v.limbs[v.limbs.length - 1] == 0) {
            pop_back(v.limbs);
        }
        v.negative &= v.limbs.length > 0;
    }

    static BigInt big_from_varint(const VarInt& v) {
        BigInt out{.negative = v.negative, .limbs = {}};
        U64    n = v.magnitude.length;
        resize(out.limbs, (n + 3) / 4);
        for (U64 i = 0; i < n; i++) {
            U64 shift = i % 4 * 8;
            out.limbs[i / 4] |= U32(v.magnitude.ptr[n - 1 - i]) << shift;
        }
        trim(out);
        return out;
    }

    static VarInt varint_from_big(const BigInt& v) {
        VarInt out{.negative = v.negative, .magnitude = {}};
        U64    n = v.limbs.length * 4;
        while (n > 0 && ((v.limbs[(n - 1) / 4] >> ((n - 1) % 4 * 8)) & 0xff) == 0) {
            n--;
        }
        resize(out.magnitude, n);
        for (U64 i = 0; i < n; i++) {
            out.magnitude.ptr[n - 1 - i] = U8(v.limbs[i / 4] >> (i % 4 * 8));
        }
        out.negative &= n > 0;
        return out;
    }

    static BigInt big_from_s128(__int128 v) {
        BigInt            out{.negative = v < 0, .limbs = {}};
        unsigned __int128 mag = v < 0 ? (unsigned __int128)(-(v + 1)) + 1 : (unsigned __int128)v;
        while (mag != 0) {
            push_back(out.limbs, U32(mag));
            mag >>= 32;
        }
        return out;
    }

    static S32 compare_magnitude(const BigInt& a, const BigInt& b) {
        if (a.limbs.length != b.limbs.length) {
            return a.limbs.length < b.limbs.length ? -1 : 1;
        }
        for (U64 i = a.limbs.length; i-- > 0;) {
            if (a.limbs[i] != b.limbs[i]) {
                return a.limbs[i] < b.limbs[i] ? -1 : 1;
            }
        }
        return 0;
    }

    static BigInt add_magnitude(const BigInt& a, const BigInt& b) {
        BigInt out{};
        U64    n     = max(a.limbs.length, b.limbs.length);
        U64    carry = 0;
        for (U64 i = 0; i < n; i++) {
            U64 sum = carry + (i < a.limbs.length ? a.limbs[i] : 0) + (i < b.limbs.length ? b.limbs[i] : 0);
            push_back(out.limbs, U32(sum));
            carry = sum >> 32;
        }
        if (carry != 0) {
            push_back(out.limbs, U32(carry));
        }
        return out;
    }

    // @note |a| >= |b|
    static BigInt subtract_magnitude(const BigInt& a, const BigInt& b) {
        BigInt out{};
        S64    borrow = 0;
        for (U64 i = 0; i < a.limbs.length; i++) {
            S64 diff = S64(a.limbs[i]) - borrow - S64(i < b.limbs.length ? b.limbs[i] : 0);
            borrow   = diff < 0;
            push_back(out.limbs, U32(diff + (borrow << 32)));
        }
        trim(out);
        return out;
    }

    static BigInt big_add(const BigInt& a, const BigInt& b) {
        if (a.negative == b.negative) {
            BigInt out   = add_magnitude(a, b);
            out.negative = a.negative;
            trim(out);
            return out;
        }
        bool   a_larger = compare_magnitude(a, b) >= 0;
        BigInt out      = a_larger ? subtract_magnitude(a, b) : subtract_magnitude(b, a);
        out.negative    = a_larger ? a.negative : b.negative;
        trim(out);
        return out;
    }

    static BigInt big_multiply_small(const BigInt& a, U32 m) {
        BigInt out{.negative = a.negative, .limbs = {}};
        U64    carry = 0;
        for (U32 limb : a.limbs) {
            U64 product = U64(limb) * m + carry;
            push_back(out.limbs, U32(product));
            carry = product >> 32;
        }
        if (carry != 0) {
            push_back(out.limbs, U32(carry));
        }
        trim(out);
        return out;
    }

    // Truncates toward zero; the remainder is of the magnitude.
    static BigInt big_divide_small(const BigInt& a, U32 d, U32& remainder) {
        BigInt out{.negative = a.negative, .limbs = {}};
        resize(out.limbs, a.limbs.length);
        U64 rem = 0;
        for (U64 i = a.limbs.length; i-- > 0;) {
            U64 cur      = (rem << 32) | a.limbs[i];
            out.limbs[i] = U32(cur / d);
            rem          = cur % d;
        }
        remainder = U32(rem);
        trim(out);
        return out;
    }

    static BigInt big_scale_up(BigInt v, S32 digits) {
        for (S32 i = 0; i < digits; i++) {
            v = big_multiply_small(v, 10);
        }
        return v;
    }

    static AutoString8 big_digits(const BigInt& v) {
        if (v.limbs.length == 0) {
            return AutoString8("0");
        }
        DynamicArray<char> reversed;
        BigInt             cur = v;
        cur.negative           = false;
        while (cur.limbs.length > 0) {
            U32 rem = 0;
            cur     = big_divide_small(cur, 1000000000, rem);
            for (U32 i = 0; i < 9 && (cur.limbs.length > 0 || rem != 0); i++) {
                push_back(reversed, char('0' + rem % 10));
                rem /= 10;
            }
        }
        AutoString8 out(reversed.length);
        for (U64 i = 0; i < reversed.length; i++) {
            out.c_str[i] = reversed[reversed.length - 1 - i];
        }
        return out;
    }

    // ========================================================================
    // values
    // ========================================================================
    static Optional<__int128> integer_of(const ColumnValue& v, type::Basic t) {
        switch (t) {
            case type::Basic::tinyint:
                return __int128(S8(get<U8>(v)));
            case type::Basic::smallint:
                return __int128(get<S16>(v));
            case type::Basic::int_:
                return __int128(get<S32>(v));
            case type::Basic::bigint:
            case type::Basic::counter:
                return __int128(get<S64>(v));
            default:
                return {};
        }
    }

    static ColumnValue integer_value(__int128 v, type::Basic t) {
        switch (t) {
            case type::Basic::tinyint:
                return ColumnValue{U8(S8(v))};
            case type::Basic::smallint:
                return ColumnValue{S16(v)};
            case type::Basic::int_:
                return ColumnValue{S32(v)};
            case type::Basic::varint:
                return ColumnValue{varint_from_big(big_from_s128(v))};
            default:
                return ColumnValue{S64(v)};
        }
    }

    static bool is_integer(type::Basic t) {
        return t == type::Basic::tinyint || t == type::Basic::smallint || t == type::Basic::int_ || t == type::Basic::bigint || t == type::Basic::counter;
    }

    static bool is_numeric(type::Basic t) {
        return is_integer(t) || t == type::Basic::varint || t == type::Basic::float_ || t == type::Basic::double_ || t == type::Basic::decimal;
    }

    static bool is_text(type::Basic t) {
        return t == type::Basic::text || t == type::Basic::varchar || t == type::Basic::ascii;
    }

    static Optional<type::Basic> basic_of(const type::Type& t) {
        return type_matches_tag<type::Basic>(t.value) ? Optional<type::Basic>{get<type::Basic>(t.value)} : Optional<type::Basic>{};
    }

    // ========================================================================
    // text forms
    // ========================================================================
    // The fewest significant digits that read back as `v`, and the decimal exponent of the first.
    static void shortest_digits(F64 v, bool single, char (&digits)[32], S32& exponent) {
        char buf[64];
        for (S32 precision = 1; precision <= 17; precision++) {
            snprintf(buf, sizeof(buf), "%.*e", precision - 1, v);
            bool round_trips = single ? strtof(buf, nullptr) == F32(v) : strtod(buf, nullptr) == v;
            if (round_trips) {
                break;
            }
        }
        U64 d = 0;
        U64 i = buf[0] == '-' ? 1 : 0;
        for (; buf[i] != 'e'; i++) {
            if (buf[i] != '.') {
                digits[d++] = buf[i];
            }
        }
        while (d > 1 && digits[d - 1] == '0') {
            d--;
        }
        digits[d] = 0;
        exponent  = S32(strtol(buf + i + 1, nullptr, 10));
    }

    // Java's Float.toString / Double.toString.
    static AutoString8 java_float_text(F64 v, bool single) {
        if (isnan(v)) {
            return AutoString8("NaN");
        }
        if (isinf(v)) {
            return AutoString8(v < 0 ? "-Infinity" : "Infinity");
        }
        if (v == 0) {
            return AutoString8(signbit(v) ? "-0.0" : "0.0");
        }
        char digits[32];
        S32  exponent = 0;
        shortest_digits(v, single, digits, exponent);
        U64         n   = strlen(digits);
        AutoString8 out = AutoString8(v < 0 ? "-" : "");
        F64         mag = fabs(v);
        if (mag >= 1e-3 && mag < 1e7) {
            if (exponent >= 0) {
                for (S32 i = 0; i <= exponent; i++) {
                    char c[2] = {U64(i) < n ? digits[i] : '0', 0};
                    out       = out + c;
                }
                out = out + ".";
                if (U64(exponent + 1) >= n) {
                    return out + "0";
                }
                return out + AutoString8(String8(digits + exponent + 1, n - U64(exponent + 1)));
            }
            out = out + "0.";
            for (S32 i = -1; i > exponent; i--) {
                out = out + "0";
            }
            return out + AutoString8(String8(digits, n));
        }
        char first[2] = {digits[0], 0};
        out           = out + first + ".";
        out           = out + (n > 1 ? AutoString8(String8(digits + 1, n - 1)) : AutoString8("0"));
        return out + "E" + to_str(S64(exponent));
    }

    // Java's BigDecimal.toString.
    static AutoString8 decimal_text(const Decimal& d) {
        BigInt      unscaled = big_from_varint(d.unscaled);
        AutoString8 digits   = big_digits(unscaled);
        AutoString8 sign     = AutoString8(unscaled.negative ? "-" : "");
        S64         n        = S64(digits.length);
        S64         adjusted = -S64(d.scale) + (n - 1);
        if (d.scale >= 0 && adjusted >= -6) {
            if (d.scale == 0) {
                return sign + digits;
            }
            if (n > d.scale) {
                return sign + AutoString8(String8(digits.c_str, U64(n - d.scale))) + "." + AutoString8(String8(digits.c_str + n - d.scale, U64(d.scale)));
            }
            AutoString8 out = sign + "0.";
            for (S64 i = n; i < d.scale; i++) {
                out = out + "0";
            }
            return out + digits;
        }
        AutoString8 out = sign + AutoString8(String8(digits.c_str, 1));
        if (n > 1) {
            out = out + "." + AutoString8(String8(digits.c_str + 1, U64(n - 1)));
        }
        return out + "E" + (adjusted >= 0 ? "+" : "") + to_str(adjusted);
    }

    static AutoString8 padded(S64 v, U32 width) {
        AutoString8 digits = to_str(v);
        AutoString8 out{};
        for (U64 i = digits.length; i < width; i++) {
            out = out + "0";
        }
        return out + digits;
    }

    static S64 floor_divide(S64 a, S64 b) {
        S64 q = a / b;
        return q - S64((a % b != 0) && ((a < 0) != (b < 0)));
    }

    static AutoString8 date_text(S64 days) {
        S64 year  = 0;
        U32 month = 0;
        U32 day   = 0;
        civil_from_days(days, year, month, day);
        return padded(year, 4) + "-" + padded(month, 2) + "-" + padded(day, 2);
    }

    static AutoString8 time_text(S64 ns) {
        return padded(ns / 3600000000000LL, 2) + ":" + padded(ns / 60000000000LL % 60, 2) + ":" + padded(ns / 1000000000LL % 60, 2) + "." + padded(ns % 1000000000LL, 9);
    }

    static AutoString8 timestamp_text(S64 ms) {
        S64 days = floor_divide(ms, 86400000LL);
        S64 rem  = ms - days * 86400000LL;
        return date_text(days) + "T" + padded(rem / 3600000, 2) + ":" + padded(rem / 60000 % 60, 2) + ":" + padded(rem / 1000 % 60, 2) + "." + padded(rem % 1000, 3) + "Z";
    }

    static AutoString8 inet_text(const Inet& v) {
        if (!v.is_v6) {
            return to_str(S64(v.v4[0])) + "." + to_str(S64(v.v4[1])) + "." + to_str(S64(v.v4[2])) + "." + to_str(S64(v.v4[3]));
        }
        AutoString8 out{};
        for (U64 i = 0; i < 8; i++) {
            char group[8];
            int  n = snprintf(group, sizeof(group), "%x", (unsigned)(U32(v.v6[i * 2]) << 8 | v.v6[i * 2 + 1]));
            out    = out + (i > 0 ? ":" : "") + String8(group, U64(n));
        }
        return out;
    }

    static AutoString8 duration_text(const Duration& d) {
        bool        negative = d.months < 0 || d.days < 0 || d.nanoseconds < 0;
        AutoString8 out      = AutoString8(negative ? "-" : "");
        S64         months   = d.months < 0 ? -S64(d.months) : d.months;
        S64         days     = d.days < 0 ? -S64(d.days) : d.days;
        S64         ns       = d.nanoseconds < 0 ? -d.nanoseconds : d.nanoseconds;
        auto        part     = [&](S64 value, const char* unit) {
            if (value != 0) {
                out = out + to_str(value) + unit;
            }
        };
        part(months / 12, "y");
        part(months % 12, "mo");
        part(days / 7 * 0 + days, "d");
        part(ns / 3600000000000LL, "h");
        part(ns / 60000000000LL % 60, "m");
        part(ns / 1000000000LL % 60, "s");
        part(ns / 1000000LL % 1000, "ms");
        part(ns / 1000LL % 1000, "us");
        part(ns % 1000, "ns");
        return out.length == U64(negative) ? out + "0s" : out;
    }

    AutoString8 value_text(const ColumnValue& v, type::Basic t) {
        switch (t) {
            case type::Basic::tinyint:
            case type::Basic::smallint:
            case type::Basic::int_:
            case type::Basic::bigint:
            case type::Basic::counter:
                return big_digits(big_from_s128(*integer_of(v, t))).length > 0 && *integer_of(v, t) < 0 ? AutoString8("-") + big_digits(big_from_s128(*integer_of(v, t))) : big_digits(big_from_s128(*integer_of(v, t)));
            case type::Basic::varint: {
                BigInt b = big_from_varint(get<VarInt>(v));
                return AutoString8(b.negative ? "-" : "") + big_digits(b);
            }
            case type::Basic::float_:
                return java_float_text(F64(get<F32>(v)), true);
            case type::Basic::double_:
                return java_float_text(get<F64>(v), false);
            case type::Basic::decimal:
                return decimal_text(get<Decimal>(v));
            case type::Basic::boolean:
                return AutoString8(get<U8>(v) != 0 ? "true" : "false");
            case type::Basic::ascii:
            case type::Basic::text:
            case type::Basic::varchar:
                return get<AutoString8>(v);
            case type::Basic::timestamp:
                return timestamp_text(get<S64>(v));
            case type::Basic::date:
                return date_text(days_from_date(get<S32>(v)));
            case type::Basic::time:
                return time_text(get<S64>(v));
            case type::Basic::uuid:
            case type::Basic::timeuuid:
                return to_str(v, t);
            case type::Basic::inet:
                return inet_text(get<Inet>(v));
            case type::Basic::duration:
                return duration_text(get<Duration>(v));
            case type::Basic::blob:
            case type::Basic::hex:
                return to_str(v, t);
            case type::Basic::COUNT:
                break;
        }
        return AutoString8{};
    }

    // ========================================================================
    // JSON
    // ========================================================================
    AutoString8 json_quote(String8 s) {
        AutoString8 out = AutoString8("\"");
        for (U64 i = 0; i < s.length; i++) {
            U8 c = U8(s.data[i]);
            if (c == '"' || c == '\\') {
                out = out + (c == '"' ? "\\\"" : "\\\\");
            } else if (c == '\n') {
                out = out + "\\n";
            } else if (c == '\r') {
                out = out + "\\r";
            } else if (c == '\t') {
                out = out + "\\t";
            } else if (c < 0x20) {
                char escaped[8];
                int  n = snprintf(escaped, sizeof(escaped), "\\u%04x", unsigned(c));
                out    = out + String8(escaped, U64(n));
            } else {
                out = out + String8(s.data + i, 1);
            }
        }
        return out + "\"";
    }

    AutoString8 json_name(String8 name) {
        bool lower = true;
        for (U64 i = 0; i < name.length; i++) {
            lower = lower && !(name.data[i] >= 'A' && name.data[i] <= 'Z');
        }
        return lower ? AutoString8(name) : AutoString8("\"") + name + "\"";
    }

    static AutoString8 basic_json(const ColumnValue& v, type::Basic t) {
        switch (t) {
            case type::Basic::tinyint:
            case type::Basic::smallint:
            case type::Basic::int_:
            case type::Basic::bigint:
            case type::Basic::counter:
            case type::Basic::varint:
            case type::Basic::decimal:
            case type::Basic::boolean:
                return value_text(v, t);
            case type::Basic::float_:
            case type::Basic::double_: {
                // JSON has no NaN or infinities
                F64 f = t == type::Basic::float_ ? F64(get<F32>(v)) : get<F64>(v);
                return isnan(f) || isinf(f) ? AutoString8("null") : value_text(v, t);
            }
            case type::Basic::timestamp: {
                AutoString8 text = timestamp_text(get<S64>(v));
                for (U64 i = 0; i < text.length; i++) {
                    if (text.c_str[i] == 'T') {
                        return json_quote(String8(text.c_str, i) + " " + String8(text.c_str + i + 1, text.length - i - 1));
                    }
                }
                return json_quote(text);
            }
            default:
                return json_quote(value_text(v, t));
        }
    }

    AutoString8 to_json(const ColumnValue& v, const type::Type& t) {
        if (type_matches_tag<Null>(v)) {
            return AutoString8("null");
        }
        if (type_matches_tag<Empty>(v)) {
            return AutoString8("\"\"");
        }
        return visit(t.value, [&](const auto& ty) -> AutoString8 {
            using T = RemoveCVRef<decltype(ty)>;
            AutoString8 out{};
            auto        join = [&](String8 item) {
                out = out + (out.length > 1 ? ", " : "") + item;
            };
            if constexpr (SameAs<T, type::Basic>) {
                return basic_json(v, ty);
            } else if constexpr (SameAs<T, type::List> || SameAs<T, type::Vector>) {
                out = AutoString8("[");
                for (const auto& e : get<DynamicArray<NestedColumnValue>>(v)) {
                    join(to_json(e.value, ty.element));
                }
                return out + "]";
            } else if constexpr (SameAs<T, type::Set>) {
                out = AutoString8("[");
                for (const auto* e : sorted_set_elements(get<DynamicSet<NestedColumnValue>>(v), ty.key)) {
                    join(to_json(e->value, ty.key));
                }
                return out + "]";
            } else if constexpr (SameAs<T, type::Map>) {
                // JSON keys are strings, so a key that is not text is its JSON text, quoted
                bool text_key = type_matches_tag<type::Basic>(ty.key.value) && is_text(get<type::Basic>(ty.key.value));
                out           = AutoString8("{");
                for (const auto* e : sorted_map_entries(get<DynamicMap<NestedColumnValue, NestedColumnValue>>(v), ty.key)) {
                    AutoString8 key = text_key ? json_quote(get<AutoString8>(e->first.value)) : json_quote(to_json(e->first.value, ty.key));
                    join(key + ": " + to_json(e->second.value, ty.value));
                }
                return out + "}";
            } else if constexpr (SameAs<T, type::Tuple>) {
                const auto& items = get<DynamicArray<NestedColumnValue>>(v);
                out               = AutoString8("[");
                for (U64 i = 0; i < ty.elements.length; i++) {
                    join(i < items.length ? to_json(items[i].value, ty.elements[i]) : AutoString8("null"));
                }
                return out + "]";
            } else {
                static_assert(SameAs<T, type::UdtRef>, "missing type case in to_json");
                const auto& fields = get<DynamicArray<NestedColumnValue>>(v);
                out                = AutoString8("{");
                for (U64 i = 0; i < ty.udt->field_names.length; i++) {
                    AutoString8 value = i < fields.length ? to_json(fields[i].value, ty.udt->field_types[i]) : AutoString8("null");
                    join(json_quote(json_name(ty.udt->field_names[i])) + ": " + value);
                }
                return out + "}";
            }
        });
    }

    // ========================================================================
    // casts
    // ========================================================================
    bool can_cast(type::Basic from, type::Basic to) {
        if (from == to || is_text(to)) {
            return true;
        }
        if (is_numeric(from) && is_numeric(to)) {
            return to != type::Basic::counter;
        }
        if (to == type::Basic::timestamp) {
            return from == type::Basic::timeuuid || from == type::Basic::date;
        }
        if (to == type::Basic::date) {
            return from == type::Basic::timeuuid || from == type::Basic::timestamp;
        }
        return false;
    }

    static S64 timeuuid_unix_ms(const UUID& uuid) {
        U64 ts = 0;
        ts |= U64(uuid.value[0]) << 24;
        ts |= U64(uuid.value[1]) << 16;
        ts |= U64(uuid.value[2]) << 8;
        ts |= U64(uuid.value[3]);
        ts |= U64(uuid.value[4]) << 40;
        ts |= U64(uuid.value[5]) << 32;
        ts |= U64(uuid.value[6] & 0x0f) << 56;
        ts |= U64(uuid.value[7]) << 48;
        return floor_divide(S64(ts) - 122192928000000000LL, 10000);
    }

    static ColumnValue numeric_cast(const ColumnValue& v, type::Basic from, type::Basic to) {
        if (Optional<__int128> i = integer_of(v, from)) {
            switch (to) {
                case type::Basic::float_:
                    return ColumnValue{F32(*i)};
                case type::Basic::double_:
                    return ColumnValue{F64(*i)};
                case type::Basic::decimal:
                    return ColumnValue{
                        Decimal{.scale = 0, .unscaled = varint_from_big(big_from_s128(*i))}
                    };
                default:
                    return integer_value(*i, to);
            }
        }
        if (from == type::Basic::varint) {
            const VarInt& big = get<VarInt>(v);
            switch (to) {
                case type::Basic::float_:
                case type::Basic::double_: {
                    F64 out = strtod(value_text(v, from).c_str, nullptr);
                    return to == type::Basic::float_ ? ColumnValue{F32(out)} : ColumnValue{out};
                }
                case type::Basic::decimal:
                    return ColumnValue{
                        Decimal{.scale = 0, .unscaled = big}
                    };
                default:
                    return integer_value(__int128(s64_from_varint_truncating(big)), to);
            }
        }
        F64 f = 0;
        if (from == type::Basic::float_ || from == type::Basic::double_) {
            f = from == type::Basic::float_ ? F64(get<F32>(v)) : get<F64>(v);
            if (to == type::Basic::decimal) {
                Decimal     d{};
                AutoString8 text = java_float_text(f, from == type::Basic::float_);
                // @note Java's BigDecimal(String) of Float/Double.toString
                char digits[64];
                U64  n        = 0;
                S32  scale    = 0;
                bool fraction = false;
                S32  exponent = 0;
                for (U64 i = 0; i < text.length; i++) {
                    char c = text.c_str[i];
                    if (c == '-') {
                        d.unscaled.negative = true;
                    } else if (c == '.') {
                        fraction = true;
                    } else if (c == 'E') {
                        exponent = S32(strtol(text.c_str + i + 1, nullptr, 10));
                        break;
                    } else {
                        digits[n++] = c;
                        scale += S32(fraction);
                    }
                }
                BigInt unscaled{};
                for (U64 i = 0; i < n; i++) {
                    unscaled = big_add(big_multiply_small(unscaled, 10), big_from_s128(digits[i] - '0'));
                }
                unscaled.negative = d.unscaled.negative;
                trim(unscaled);
                d.unscaled = varint_from_big(unscaled);
                d.scale    = scale - exponent;
                return ColumnValue{move(d)};
            }
        } else {
            f = strtod(decimal_text(get<Decimal>(v)).c_str, nullptr);
            if (to == type::Basic::varint) {
                const Decimal& d = get<Decimal>(v);
                BigInt         b = big_from_varint(d.unscaled);
                for (S32 i = 0; i < d.scale; i++) {
                    U32 rem = 0;
                    b       = big_divide_small(b, 10, rem);
                }
                return ColumnValue{varint_from_big(big_scale_up(b, max(S32(0), -d.scale)))};
            }
        }
        switch (to) {
            case type::Basic::float_:
                return ColumnValue{F32(f)};
            case type::Basic::double_:
                return ColumnValue{f};
            case type::Basic::varint:
                return ColumnValue{varint_from_big(big_from_s128(__int128(f)))};
            default:
                return integer_value(__int128(S64(f)), to);
        }
    }

    ColumnValue cast_value(const ColumnValue& v, type::Basic from, type::Basic to) {
        if (type_matches_tag<Null>(v) || from == to) {
            return v;
        }
        if (is_text(to)) {
            return ColumnValue{value_text(v, from)};
        }
        if (is_numeric(from) && is_numeric(to)) {
            return numeric_cast(v, from, to);
        }
        S64 ms = 0;
        if (from == type::Basic::timeuuid) {
            ms = timeuuid_unix_ms(get<UUID>(v));
        } else if (from == type::Basic::date) {
            ms = days_from_date(get<S32>(v)) * 86400000LL;
        } else {
            ms = get<S64>(v);
        }
        return to == type::Basic::date ? ColumnValue{date_from_days(floor_divide(ms, 86400000LL))} : ColumnValue{ms};
    }

    // ========================================================================
    // timeuuids
    // ========================================================================
    static UUID timeuuid_at(U64 ts_100ns, U16 clock_seq, const Array<U8, 6>& node) {
        UUID uuid{};
        uuid.value[0] = U8(ts_100ns >> 24);
        uuid.value[1] = U8(ts_100ns >> 16);
        uuid.value[2] = U8(ts_100ns >> 8);
        uuid.value[3] = U8(ts_100ns);
        uuid.value[4] = U8(ts_100ns >> 40);
        uuid.value[5] = U8(ts_100ns >> 32);
        uuid.value[6] = U8(0x10 | ((ts_100ns >> 56) & 0x0f));
        uuid.value[7] = U8(ts_100ns >> 48);
        uuid.value[8] = U8(0x80 | ((clock_seq >> 8) & 0x3f));
        uuid.value[9] = U8(clock_seq);
        for (U64 i = 0; i < 6; i++) {
            uuid.value[10 + i] = node.values[i];
        }
        return uuid;
    }

    static U64 uuid_ts_100ns(S64 unix_ms) {
        return U64(unix_ms) * 10000 + 122192928000000000ULL;
    }

    static UUID now_timeuuid() {
        Array<U8, 2> entropy{};
        os::random_bytes(entropy.values, 2);
        // @note Cassandra's consecutive now() values strictly increase; the clock has millisecond
        // resolution, so a process-wide counter breaks ties
        static U64 last_ts = 0;
        U64        ts      = max(uuid_ts_100ns(S64(os::unix_ms_now())), last_ts + 1);
        last_ts            = ts;
        return timeuuid_at(ts, U16(entropy.values[0] | entropy.values[1] << 8), os::get_node_id());
    }

    static UUID random_uuid() {
        UUID uuid{};
        os::random_bytes(&uuid.value[0], UUID::length);
        uuid.value[6] = U8((uuid.value[6] & 0x0f) | 0x40);
        uuid.value[8] = U8((uuid.value[8] & 0x3f) | 0x80);
        return uuid;
    }

    // ========================================================================
    // the native functions
    // ========================================================================
    enum class Returns : U8 {
        Fixed,
        FirstArgument,
    };

    struct Native;
    using Impl = CallResult (*)(const Native& fn, TArrayView<const ColumnValue> args, const CallContext& ctx);

    struct Native {
        AutoString8           name;
        Aggregate             aggregate = Aggregate::None;
        U8                    arity     = 0;
        Optional<type::Basic> params[2]; // empty: any type
        Returns               returns        = Returns::Fixed;
        type::Basic           return_type    = type::Basic::COUNT;
        Impl                  impl           = nullptr;
        type::Basic           subject        = type::Basic::COUNT; // the type a blob conversion converts
        bool                  called_on_null = false;              // otherwise a null argument gives null
    };

    static CallResult ok(ColumnValue v) {
        return CallResult{.value = move(v), .error = {}};
    }

    static S64 ms_of(const ColumnValue& v, type::Basic t) {
        if (t == type::Basic::timeuuid) {
            return timeuuid_unix_ms(get<UUID>(v));
        }
        if (t == type::Basic::date) {
            return days_from_date(get<S32>(v)) * 86400000LL;
        }
        return get<S64>(v);
    }

    static CallResult to_blob(const Native& fn, TArrayView<const ColumnValue> args, const CallContext&) {
        Blob out{};
        codec::append_body(out.value, args[0], type::create_basic(fn.subject));
        return ok(ColumnValue{move(out)});
    }

    static bool valid_utf8(const U8* s, U64 n) {
        for (U64 i = 0; i < n;) {
            U8  c     = s[i];
            U64 extra = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1
                                 : (c & 0xf0) == 0xe0     ? 2
                                 : (c & 0xf8) == 0xf0     ? 3
                                                          : 4;
            if (extra == 4 || i + extra >= n + U64(extra == 0)) {
                return false;
            }
            for (U64 k = 1; k <= extra; k++) {
                if ((s[i + k] & 0xc0) != 0x80) {
                    return false;
                }
            }
            i += extra + 1;
        }
        return true;
    }

    static bool valid_body(const U8* p, U64 len, type::Basic t) {
        U64 width = codec::fixed_width(t);
        if (width != 0) {
            return len == width;
        }
        switch (t) {
            case type::Basic::inet:
                return len == 4 || len == 16;
            case type::Basic::decimal:
                return len >= 4;
            case type::Basic::varint:
                return len > 0;
            case type::Basic::ascii:
                for (U64 i = 0; i < len; i++) {
                    if (p[i] >= 0x80) {
                        return false;
                    }
                }
                return true;
            case type::Basic::text:
            case type::Basic::varchar:
                return valid_utf8(p, len);
            case type::Basic::duration: {
                const U8* q   = p;
                const U8* end = p + len;
                U64       part;
                for (U32 i = 0; i < 3; i++) {
                    if (!vint::try_read_unsigned(q, end, part)) {
                        return false;
                    }
                }
                return q == end;
            }
            default:
                return true;
        }
    }

    static CallResult from_blob(const Native& fn, TArrayView<const ColumnValue> args, const CallContext&) {
        const Blob& blob = get<Blob>(args[0]);
        if (blob.value.length == 0 && !is_text(fn.subject) && fn.subject != type::Basic::blob) {
            return ok(ColumnValue{Empty{}});
        }
        if (!valid_body(blob.value.ptr, blob.value.length, fn.subject)) {
            return CallResult{
                .value = Null{},
                .error = AutoString8("In call to function system.") + fn.name + ", value " + to_str(args[0], type::Basic::blob) + " is not a valid binary representation for type " + to_str(fn.subject),
            };
        }
        return ok(codec::decode_body(blob.value.ptr, blob.value.length, fn.subject));
    }

    static CallResult token_of(const Native&, TArrayView<const ColumnValue> args, const CallContext& ctx) {
        DynamicArray<ColumnValue> row;
        resize(row, ctx.table->cols.length);
        for (U64 i = 0; i < args.length; i++) {
            row[ctx.table->partition_key_col_indices[i]] = args[i];
        }
        return ok(ColumnValue{key::compute_partition_token(*ctx.table, {row.ptr, row.length})});
    }

    static DynamicArray<Native> build_natives() {
        DynamicArray<Native> natives;
        auto                 add = [&](const char* name, Optional<type::Basic> p0, Optional<type::Basic> p1, U8 arity, type::Basic ret, Impl impl) {
            push_back(natives, Native{
                                                   .name = AutoString8(name), .arity = arity, .params = {p0, p1},
                                                           .return_type = ret, .impl = impl
            });
        };
        auto add0 = [&](const char* name, type::Basic ret, Impl impl) {
            add(name, {}, {}, 0, ret, impl);
        };
        auto add1 = [&](const char* name, type::Basic p0, type::Basic ret, Impl impl) {
            add(name, p0, {}, 1, ret, impl);
        };

        const char* const names_1[] = {"uuid"};
        for (const char* name : names_1) {
            add0(name, type::Basic::uuid, [](const Native&, TArrayView<const ColumnValue>, const CallContext&) {
                return ok(ColumnValue{random_uuid()});
            });
        }
        const char* const names_2[] = {"now", "current_timeuuid", "currenttimeuuid"};
        for (const char* name : names_2) {
            add0(name, type::Basic::timeuuid, [](const Native&, TArrayView<const ColumnValue>, const CallContext&) {
                return ok(ColumnValue{now_timeuuid()});
            });
        }
        const char* const names_3[] = {"current_timestamp", "currenttimestamp"};
        for (const char* name : names_3) {
            add0(name, type::Basic::timestamp, [](const Native&, TArrayView<const ColumnValue>, const CallContext&) {
                return ok(ColumnValue{S64(os::unix_ms_now())});
            });
        }
        const char* const names_4[] = {"current_date", "currentdate"};
        for (const char* name : names_4) {
            add0(name, type::Basic::date, [](const Native&, TArrayView<const ColumnValue>, const CallContext&) {
                return ok(ColumnValue{date_from_days(os::unix_days_now())});
            });
        }
        const char* const names_5[] = {"current_time", "currenttime"};
        for (const char* name : names_5) {
            add0(name, type::Basic::time, [](const Native&, TArrayView<const ColumnValue>, const CallContext&) {
                return ok(ColumnValue{os::unix_ns_since_midnight_now()});
            });
        }

        Impl to_date = [](const Native&, TArrayView<const ColumnValue> args, const CallContext& ctx) {
            return ok(ColumnValue{date_from_days(floor_divide(ms_of(args[0], *basic_of(ctx.parameters[0])), 86400000LL))});
        };
        Impl to_timestamp = [](const Native&, TArrayView<const ColumnValue> args, const CallContext& ctx) {
            return ok(ColumnValue{ms_of(args[0], *basic_of(ctx.parameters[0]))});
        };
        const char* const names_6[] = {"to_date", "todate"};
        for (const char* name : names_6) {
            add1(name, type::Basic::timeuuid, type::Basic::date, to_date);
            add1(name, type::Basic::timestamp, type::Basic::date, to_date);
        }
        const char* const names_7[] = {"to_timestamp", "totimestamp"};
        for (const char* name : names_7) {
            add1(name, type::Basic::timeuuid, type::Basic::timestamp, to_timestamp);
            add1(name, type::Basic::date, type::Basic::timestamp, to_timestamp);
        }
        const char* const names_8[] = {"to_unix_timestamp", "tounixtimestamp"};
        for (const char* name : names_8) {
            add1(name, type::Basic::timeuuid, type::Basic::bigint, to_timestamp);
            add1(name, type::Basic::timestamp, type::Basic::bigint, to_timestamp);
            add1(name, type::Basic::date, type::Basic::bigint, to_timestamp);
        }
        add1("dateof", type::Basic::timeuuid, type::Basic::timestamp, to_timestamp);
        add1("unixtimestampof", type::Basic::timeuuid, type::Basic::bigint, to_timestamp);
        const char* const names_9[] = {"min_timeuuid", "mintimeuuid"};
        for (const char* name : names_9) {
            add1(name, type::Basic::timestamp, type::Basic::timeuuid, [](const Native&, TArrayView<const ColumnValue> args, const CallContext&) {
                return ok(ColumnValue{timeuuid_at(uuid_ts_100ns(get<S64>(args[0])), 0, Array<U8, 6>{})});
            });
        }
        const char* const names_10[] = {"max_timeuuid", "maxtimeuuid"};
        for (const char* name : names_10) {
            add1(name, type::Basic::timestamp, type::Basic::timeuuid, [](const Native&, TArrayView<const ColumnValue> args, const CallContext&) {
                Array<U8, 6> node{};
                for (U64 i = 0; i < 6; i++) {
                    node.values[i] = 0xff;
                }
                return ok(ColumnValue{timeuuid_at(uuid_ts_100ns(get<S64>(args[0])) + 9999, 0x3fff, node)});
            });
        }

        for (U64 b = 0; b < U64(type::Basic::COUNT); b++) {
            type::Basic t = type::Basic(b);
            if (t == type::Basic::hex || t == type::Basic::blob) {
                continue;
            }
            AutoString8 type_name   = AutoString8(to_str(t));
            const bool  snakes_11[] = {false, true};
            for (bool snake : snakes_11) {
                AutoString8 to_name   = type_name + (snake ? "_as_blob" : "asblob");
                AutoString8 from_name = AutoString8(snake ? "blob_as_" : "blobas") + type_name;
                push_back(natives, Native{
                                       .name = move(to_name), .arity = 1, .params = {t, {}},
                                               .return_type = type::Basic::blob, .impl = to_blob, .subject = t
                });
                push_back(natives, Native{
                                       .name = move(from_name), .arity = 1, .params = {type::Basic::blob, {}},
                                               .return_type = t, .impl = from_blob, .subject = t
                });
            }
        }

        // @note its parameters are the table's partition key types
        push_back(natives, Native{.name = AutoString8("token"), .params = {}, .return_type = type::Basic::bigint, .impl = token_of});

        push_back(natives, Native{.name = AutoString8("count"), .aggregate = Aggregate::Count, .arity = 1, .params = {}, .return_type = type::Basic::bigint});
        push_back(natives, Native{.name = AutoString8("tojson"), .arity = 1, .params = {}, .return_type = type::Basic::text, .impl = [](const Native&, TArrayView<const ColumnValue> args, const CallContext& ctx) {
                                      return ok(ColumnValue{to_json(args[0], ctx.parameters[0])});
                                  },
                                  .called_on_null = true});
        // @note fromJson() takes its receiver's type, so the evaluator converts it where that is known
        push_back(natives, Native{.name = AutoString8("fromjson"), .arity = 1, .params = {type::Basic::text}, .return_type = type::Basic::text, .impl = [](const Native&, TArrayView<const ColumnValue>, const CallContext&) {
                                      return CallResult{.value = ColumnValue{Null{}}, .error = AutoString8("fromJson() cannot be used in the selection clause of a SELECT statement")};
                                  }});
        push_back(natives, Native{.name = AutoString8("max"), .aggregate = Aggregate::Max, .arity = 1, .params = {}, .returns = Returns::FirstArgument});
        push_back(natives, Native{.name = AutoString8("min"), .aggregate = Aggregate::Min, .arity = 1, .params = {}, .returns = Returns::FirstArgument});
        const type::Basic ts_12[] = {type::Basic::tinyint, type::Basic::smallint, type::Basic::int_, type::Basic::bigint, type::Basic::float_, type::Basic::double_, type::Basic::decimal, type::Basic::varint, type::Basic::counter};
        for (type::Basic t : ts_12) {
            type::Basic ret = t == type::Basic::counter ? type::Basic::bigint : t;
            push_back(natives, Native{
                                   .name = AutoString8("sum"), .aggregate = Aggregate::Sum, .arity = 1, .params = {t, {}},
                                              .return_type = ret
            });
            push_back(natives, Native{
                                   .name = AutoString8("avg"), .aggregate = Aggregate::Avg, .arity = 1, .params = {t, {}},
                                              .return_type = ret
            });
        }
        return natives;
    }

    // @note built once, even when first used from several threads at once; read-only afterwards
    static const DynamicArray<Native>& natives() {
        static DynamicArray<Native> all = build_natives();
        return all;
    }

    static AutoString8 normalized(String8 name) {
        AutoString8 lowered(name);
        to_lowercase_inplace(lowered);
        String8 prefix = "system.";
        if (lowered.length > prefix.length && String8(lowered.c_str, prefix.length) == prefix) {
            return AutoString8(String8(lowered.c_str + prefix.length, lowered.length - prefix.length));
        }
        return lowered;
    }

    bool is_known(String8 name) {
        AutoString8 n = normalized(name);
        for (const Native& fn : natives()) {
            if (fn.name == n) {
                return true;
            }
        }
        return false;
    }

    bool is_aggregate(String8 name) {
        AutoString8 n = normalized(name);
        for (const Native& fn : natives()) {
            if (fn.name == n) {
                return fn.aggregate != Aggregate::None;
            }
        }
        return false;
    }

    // ========================================================================
    // resolution
    // ========================================================================
    enum class Match : U8 {
        None,
        Weak,
        Exact,
    };

    // Cassandra's preferred type for a constant, which matches a parameter of that type exactly.
    Optional<type::Basic> preferred_type(const Literal& lit) {
        return visit(lit.value, [](const auto& v) -> Optional<type::Basic> {
            using T = Decay<decltype(v)>;
            if constexpr (SameAs<T, S64>) {
                return S64(S32(v)) == v ? type::Basic::int_ : type::Basic::bigint;
            } else if constexpr (SameAs<T, VarInt>) {
                return type::Basic::varint;
            } else if constexpr (SameAs<T, F64>) {
                return type::Basic::double_;
            } else if constexpr (SameAs<T, AutoString8>) {
                for (U64 i = 0; i < v.length; i++) {
                    if (U8(v.c_str[i]) >= 0x80) {
                        return type::Basic::text;
                    }
                }
                return type::Basic::ascii;
            } else if constexpr (SameAs<T, bool>) {
                return type::Basic::boolean;
            } else if constexpr (SameAs<T, UUID>) {
                return type::Basic::uuid;
            } else if constexpr (SameAs<T, Hex> || SameAs<T, Blob>) {
                return type::Basic::blob;
            } else if constexpr (SameAs<T, Duration>) {
                return type::Basic::duration;
            } else {
                return {};
            }
        });
    }

    static bool constant_assignable(const Literal& lit, type::Basic to) {
        return visit(lit.value, [to](const auto& v) -> bool {
            using T = Decay<decltype(v)>;
            if constexpr (SameAs<T, S64> || SameAs<T, VarInt>) {
                return is_numeric(to) || to == type::Basic::timestamp || to == type::Basic::date || to == type::Basic::time;
            } else if constexpr (SameAs<T, F64>) {
                return to == type::Basic::float_ || to == type::Basic::double_ || to == type::Basic::decimal;
            } else if constexpr (SameAs<T, AutoString8>) {
                return is_text(to) || to == type::Basic::timestamp || to == type::Basic::date || to == type::Basic::time || to == type::Basic::inet || to == type::Basic::duration;
            } else if constexpr (SameAs<T, bool>) {
                return to == type::Basic::boolean;
            } else if constexpr (SameAs<T, UUID>) {
                return to == type::Basic::uuid || to == type::Basic::timeuuid;
            } else if constexpr (SameAs<T, Hex> || SameAs<T, Blob>) {
                return to == type::Basic::blob;
            } else if constexpr (SameAs<T, Duration>) {
                return to == type::Basic::duration;
            } else {
                return true;
            }
        });
    }

    static Match match_argument(const Argument& arg, const Optional<type::Basic>& param) {
        if (arg.type) {
            if (!param) {
                return Match::Exact;
            }
            Optional<type::Basic> b = basic_of(*arg.type);
            if (!b) {
                return Match::None;
            }
            if (*b == *param || (is_text(*b) && is_text(*param) && *b != type::Basic::ascii && *param != type::Basic::ascii)) {
                return Match::Exact;
            }
            return *b == type::Basic::ascii && is_text(*param) ? Match::Weak : Match::None;
        }
        if (arg.literal == nullptr) {
            return Match::Weak;
        }
        Optional<type::Basic> preferred = preferred_type(*arg.literal);
        if (!param) {
            return preferred ? Match::Exact : Match::Weak;
        }
        if (!constant_assignable(*arg.literal, *param)) {
            return Match::None;
        }
        return preferred && *preferred == *param ? Match::Exact : Match::Weak;
    }

    static AutoString8 signature_text(const Native& fn) {
        AutoString8 out = AutoString8("system.") + fn.name + "(";
        for (U8 i = 0; i < fn.arity; i++) {
            out = out + (i > 0 ? ", " : "") + (fn.params[i] ? to_str(*fn.params[i]) : AutoString8("any"));
        }
        return out + ")";
    }

    Resolved resolve(String8 name, TArrayView<const Argument> args, const schema::Table* table) {
        AutoString8                 n   = normalized(name);
        const DynamicArray<Native>& all = natives();
        DynamicArray<U32>           candidates;
        for (U32 i = 0; i < all.length; i++) {
            if (all[i].name == n) {
                push_back(candidates, i);
            }
        }
        if (candidates.length == 0) {
            return Resolved{.resolution = {}, .error = AutoString8("Unknown function ") + AutoString8(name)};
        }
        const Native& first = all[candidates[0]];
        if (first.name == String8("token")) {
            U64 n_pk = table != nullptr ? table->partition_key_col_indices.length : 0;
            if (args.length != n_pk) {
                return Resolved{.resolution = {}, .error = fmt("Invalid number of arguments in call to function system.token: %llu required but %llu provided", (unsigned long long)n_pk, (unsigned long long)args.length)};
            }
            Resolution r{.id = candidates[0], .aggregate = Aggregate::None, .parameters = {}, .return_type = type::create_basic(type::Basic::bigint), .name = AutoString8("token")};
            for (U64 i = 0; i < n_pk; i++) {
                push_back(r.parameters, table->cols[table->partition_key_col_indices[i]].type);
            }
            return Resolved{.resolution = move(r), .error = {}};
        }

        Optional<U32>     exact;
        DynamicArray<U32> weak;
        bool              arity_matched = false;
        for (U32 id : candidates) {
            const Native& fn = all[id];
            if (fn.arity != args.length) {
                continue;
            }
            arity_matched = true;
            Match worst   = Match::Exact;
            for (U64 i = 0; i < args.length; i++) {
                worst = Match(min(U8(worst), U8(match_argument(args[i], fn.params[i]))));
            }
            if (worst == Match::Exact && !exact) {
                exact = id;
            } else if (worst != Match::None) {
                push_back(weak, id);
            }
        }
        if (!arity_matched) {
            if (candidates.length == 1) {
                return Resolved{.resolution = {}, .error = fmt("Invalid number of arguments in call to function system.%s: %llu required but %llu provided", first.name.c_str, (unsigned long long)first.arity, (unsigned long long)args.length)};
            }
            return Resolved{.resolution = {}, .error = AutoString8("Invalid number of arguments for function system.") + first.name};
        }
        if (!exact && weak.length != 1) {
            AutoString8 signatures{};
            for (U32 id : weak.length > 0 ? weak : candidates) {
                signatures = signatures + (signatures.length > 0 ? ", " : "") + signature_text(all[id]);
            }
            if (weak.length > 1) {
                return Resolved{.resolution = {}, .error = AutoString8("Ambiguous call to function system.") + first.name + " (can be matched by following signatures: " + signatures + "): use type casts to disambiguate"};
            }
            if (candidates.length == 1) {
                for (U64 i = 0; i < args.length; i++) {
                    if (match_argument(args[i], first.params[i]) == Match::None) {
                        AutoString8 given = args[i].text.length > 0 ? AutoString8(args[i].text) : args[i].type ? to_str(*args[i].type)
                                                                                                               : AutoString8("a constant");
                        return Resolved{.resolution = {}, .error = AutoString8("Type error: ") + given + " cannot be passed as argument " + to_str(S64(i)) + " of function system." + first.name + " of type " + to_str(*first.params[i])};
                    }
                }
            }
            return Resolved{.resolution = {}, .error = AutoString8("Invalid call to function system.") + first.name + ", none of its type signatures match (known type signatures: " + signatures + ")"};
        }
        const Native& fn = all[exact ? *exact : weak[0]];
        Resolution    r{.id = exact ? *exact : weak[0], .aggregate = fn.aggregate, .parameters = {}, .return_type = {}, .name = fn.name};
        for (U64 i = 0; i < args.length; i++) {
            if (fn.params[i]) {
                push_back(r.parameters, type::create_basic(*fn.params[i]));
            } else if (args[i].type) {
                push_back(r.parameters, *args[i].type);
            } else {
                Optional<type::Basic> preferred = args[i].literal ? preferred_type(*args[i].literal) : Optional<type::Basic>{};
                if (!preferred) {
                    return Resolved{.resolution = {}, .error = AutoString8("Cannot infer type of argument ") + to_str(S64(i)) + " in call to function system." + fn.name};
                }
                push_back(r.parameters, type::create_basic(*preferred));
            }
        }
        r.return_type = fn.returns == Returns::FirstArgument ? r.parameters[0] : type::create_basic(fn.return_type);
        return Resolved{.resolution = move(r), .error = {}};
    }

    bool value_compatible(const type::Type& receiver, const type::Type& value) {
        if (receiver == value) {
            return true;
        }
        Optional<type::Basic> r = basic_of(receiver);
        Optional<type::Basic> v = basic_of(value);
        if (!r || !v) {
            return r && *r == type::Basic::blob;
        }
        switch (*r) {
            case type::Basic::blob:
                return true;
            case type::Basic::text:
            case type::Basic::varchar:
                return is_text(*v);
            case type::Basic::bigint:
            case type::Basic::timestamp:
                return *v == type::Basic::bigint || *v == type::Basic::timestamp;
            case type::Basic::varint:
                return is_integer(*v) || *v == type::Basic::varint || *v == type::Basic::timestamp;
            case type::Basic::uuid:
                return *v == type::Basic::timeuuid;
            default:
                return false;
        }
    }

    CallResult call(FunctionId id, TArrayView<const ColumnValue> args, const CallContext& ctx) {
        const Native& fn = natives()[id];
        // only blob conversions and toJson() read an empty value; to the rest it is null
        bool reads_empty = fn.called_on_null || fn.subject != type::Basic::COUNT;
        for (const ColumnValue& a : args) {
            if ((type_matches_tag<Null>(a) && !fn.called_on_null) || (type_matches_tag<Empty>(a) && !reads_empty)) {
                return ok(ColumnValue{Null{}});
            }
        }
        return fn.impl(fn, args, ctx);
    }

    // ========================================================================
    // aggregates
    // ========================================================================
    static Decimal decimal_aligned(const Decimal& d, S32 scale) {
        return Decimal{.scale = scale, .unscaled = varint_from_big(big_scale_up(big_from_varint(d.unscaled), scale - d.scale))};
    }

    static Decimal decimal_add(const Decimal& a, const Decimal& b) {
        S32 scale = max(a.scale, b.scale);
        return Decimal{
            .scale    = scale,
            .unscaled = varint_from_big(big_add(big_from_varint(decimal_aligned(a, scale).unscaled), big_from_varint(decimal_aligned(b, scale).unscaled))),
        };
    }

    // Rounds half to even.
    static BigInt big_divide_rounded(const BigInt& a, U64 d) {
        if (d > 0xffffffffULL) {
            U32    rem      = 0;
            BigInt quotient = a;
            for (U64 left = d; left > 1;) {
                U32 step = U32(min(left, U64(0xffffffff)));
                quotient = big_divide_small(quotient, step, rem);
                left /= step;
            }
            return quotient;
        }
        U32    rem      = 0;
        BigInt quotient = big_divide_small(a, U32(d), rem);
        U32    odd      = quotient.limbs.length > 0 ? quotient.limbs[0] & 1 : 0;
        if (U64(rem) * 2 > d || (U64(rem) * 2 == d && odd)) {
            BigInt one = big_from_s128(a.negative ? -1 : 1);
            quotient   = big_add(quotient, one);
        }
        return quotient;
    }

    void aggregate_add(Aggregate kind, const type::Type& arg_type, AggregateState& state, const ColumnValue& arg) {
        if (kind == Aggregate::CountRows) {
            state.count++;
            return;
        }
        // an empty value counts as a value but has none to aggregate
        if (type_matches_tag<Null>(arg) || (type_matches_tag<Empty>(arg) && kind != Aggregate::Count)) {
            return;
        }
        state.count++;
        if (kind == Aggregate::Count) {
            return;
        }
        switch (kind) {
            case Aggregate::Max:
            case Aggregate::Min: {
                bool replace = type_matches_tag<Null>(state.value);
                if (!replace) {
                    S32 c   = compare_typed_values(arg, state.value, arg_type);
                    replace = kind == Aggregate::Max ? c > 0 : c < 0;
                }
                if (replace) {
                    state.value = arg;
                }
                return;
            }
            case Aggregate::Sum:
            case Aggregate::Avg: {
                type::Basic t = *basic_of(arg_type);
                if (Optional<__int128> i = integer_of(arg, t)) {
                    BigInt sum  = type_matches_tag<Null>(state.value) ? BigInt{} : big_from_varint(get<VarInt>(state.value));
                    state.value = ColumnValue{varint_from_big(big_add(sum, big_from_s128(*i)))};
                } else if (t == type::Basic::varint) {
                    BigInt sum  = type_matches_tag<Null>(state.value) ? BigInt{} : big_from_varint(get<VarInt>(state.value));
                    state.value = ColumnValue{varint_from_big(big_add(sum, big_from_varint(get<VarInt>(arg))))};
                } else if (t == type::Basic::decimal) {
                    state.value = type_matches_tag<Null>(state.value) ? arg : ColumnValue{decimal_add(get<Decimal>(state.value), get<Decimal>(arg))};
                } else {
                    F64 x     = t == type::Basic::float_ ? F64(get<F32>(arg)) : get<F64>(arg);
                    F64 sum   = type_matches_tag<Null>(state.value) ? 0.0 : get<F64>(state.value);
                    F64 y     = x - state.compensation;
                    F64 total = sum + y;
                    // @note an infinite total has no rounding error, and (total - sum) - y is NaN
                    state.compensation = __builtin_isfinite(total) ? (total - sum) - y : 0.0;
                    state.value        = ColumnValue{total};
                }
                return;
            }
            default:
                return;
        }
    }

    ColumnValue aggregate_result(Aggregate kind, const type::Type& return_type, const AggregateState& state) {
        switch (kind) {
            case Aggregate::CountRows:
            case Aggregate::Count:
                return ColumnValue{S64(state.count)};
            case Aggregate::Max:
            case Aggregate::Min:
                return state.value;
            case Aggregate::Sum:
            case Aggregate::Avg: {
                type::Basic t   = *basic_of(return_type);
                bool        avg = kind == Aggregate::Avg && state.count > 0;
                if (is_integer(t) || t == type::Basic::varint) {
                    BigInt sum = type_matches_tag<Null>(state.value) ? BigInt{} : big_from_varint(get<VarInt>(state.value));
                    if (avg) {
                        U32 rem = 0;
                        sum     = state.count > 0xffffffffULL ? big_divide_rounded(sum, state.count) : big_divide_small(sum, U32(state.count), rem);
                    }
                    VarInt v = varint_from_big(sum);
                    return t == type::Basic::varint ? ColumnValue{move(v)} : integer_value(__int128(s64_from_varint_truncating(v)), t);
                }
                if (t == type::Basic::decimal) {
                    if (type_matches_tag<Null>(state.value)) {
                        return ColumnValue{Decimal{}};
                    }
                    const Decimal& sum = get<Decimal>(state.value);
                    if (!avg) {
                        return sum;
                    }
                    return ColumnValue{
                        Decimal{.scale = sum.scale, .unscaled = varint_from_big(big_divide_rounded(big_from_varint(sum.unscaled), state.count))}
                    };
                }
                F64 sum = type_matches_tag<Null>(state.value) ? 0.0 : get<F64>(state.value);
                F64 out = avg ? sum / F64(state.count) : sum;
                return t == type::Basic::float_ ? ColumnValue{F32(out)} : ColumnValue{out};
            }
            case Aggregate::None:
                break;
        }
        return ColumnValue{Null{}};
    }
}
