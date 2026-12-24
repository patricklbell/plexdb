module;
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

module cql.engine.execute.value_text;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.column_types.big_int;
import cql.engine.execute.literal_widen;
import cql.language.column_value;
import cql.language.types;

namespace cql {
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

    AutoString8 java_float_text(F64 v, bool single) {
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

    AutoString8 timestamp_text(S64 ms, String8 separator) {
        S64 days = floor_divide(ms, 86400000LL);
        S64 rem  = ms - days * 86400000LL;
        return date_text(days) + separator + padded(rem / 3600000, 2) + ":" + padded(rem / 60000 % 60, 2) + ":" + padded(rem / 1000 % 60, 2) + "." + padded(rem % 1000, 3) + "Z";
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
        part(days, "d");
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
                return to_str(S64(S8(get<U8>(v))));
            case type::Basic::smallint:
                return to_str(S64(get<S16>(v)));
            case type::Basic::int_:
                return to_str(S64(get<S32>(v)));
            case type::Basic::bigint:
            case type::Basic::counter:
                return to_str(get<S64>(v));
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
                return timestamp_text(get<S64>(v), "T");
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
}
