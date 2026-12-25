module;
#include <charconv>

module cql.engine.execute.literal_widen;

import plexdb.base;
import plexdb.net.ipv4;
import plexdb.os;
import plexdb.dynamic.containers;
import cql.column_types;

using namespace plexdb;
using namespace cql::column_types;

namespace cql {
    VarInt varint_from_s64(S64 v) {
        VarInt result{};
        if (v == 0) {
            return result;
        }
        result.negative = v < 0;
        U64 mag         = result.negative ? (0ull - U64(v)) : U64(v);
        U8  bytes[8];
        for (int i = 7; i >= 0; i--) {
            bytes[i] = U8(mag & 0xFF);
            mag >>= 8;
        }
        U64 start = 0;
        while (start < 7 && bytes[start] == 0) {
            start++;
        }
        resize(result.magnitude, 8 - start);
        os::memory_copy(result.magnitude.ptr, bytes + start, 8 - start);
        return result;
    }

    S64 s64_from_varint_truncating(const VarInt& v) {
        U64 n    = v.magnitude.length;
        U64 take = n < 8 ? n : 8;
        U64 mag  = 0;
        for (U64 i = 0; i < take; i++) {
            mag = (mag << 8) | U64(v.magnitude.ptr[n - take + i]);
        }
        return v.negative ? S64(0ull - mag) : S64(mag);
    }

    Optional<S64> try_s64_from_varint(const VarInt& v) {
        U64 start = 0;
        while (start < v.magnitude.length && v.magnitude.ptr[start] == 0) {
            start++;
        }
        U64 len = v.magnitude.length - start;
        if (len > 8) {
            return {};
        }
        if (len == 8) {
            if (v.magnitude.ptr[start] >= 0x80 && !(v.negative && v.magnitude.ptr[start] == 0x80)) {
                return {};
            }
            if (v.magnitude.ptr[start] == 0x80) {
                for (U64 i = 1; i < 8; i++) {
                    if (v.magnitude.ptr[start + i] != 0) {
                        return {};
                    }
                }
            }
        }
        U64 mag = 0;
        for (U64 i = 0; i < len; i++) {
            mag = (mag << 8) | U64(v.magnitude.ptr[start + i]);
        }
        return v.negative ? S64(0ull - mag) : S64(mag);
    }

    // Accumulates decimal digit characters into a big-endian magnitude via repeated
    // multiply-by-10-add-digit, tracking scale from digits seen after '.' and any exponent.
    Optional<Decimal> decimal_from_string(String8 s) {
        const char* p   = s.data;
        const char* end = s.data + s.length;
        bool        neg = false;
        if (p < end && (*p == '-' || *p == '+')) {
            neg = (*p == '-');
            p++;
        }
        DynamicArray<U8> digits;
        S64              scale    = 0;
        bool             seen_dot = false;
        for (; p < end; p++) {
            char c = *p;
            if (c == '.') {
                seen_dot = true;
                continue;
            }
            if (c == 'e' || c == 'E') {
                p++;
                break;
            }
            if (c < '0' || c > '9') {
                continue;
            }
            U32 carry = U32(c - '0');
            for (U64 i = digits.length; i-- > 0;) {
                U32 val       = U32(digits.ptr[i]) * 10 + carry;
                digits.ptr[i] = U8(val & 0xFF);
                carry         = val >> 8;
            }
            while (carry > 0) {
                DynamicArray<U8> grown;
                resize(grown, digits.length + 1);
                grown.ptr[0] = U8(carry & 0xFF);
                if (digits.length > 0) {
                    os::memory_copy(grown.ptr + 1, digits.ptr, digits.length);
                }
                carry  = carry >> 8;
                digits = move(grown);
            }
            if (seen_dot) {
                scale++;
            }
        }
        if (p < end) {
            bool exponent_negative = *p == '-';
            if (*p == '-' || *p == '+') {
                p++;
            }
            S64 exponent = 0;
            for (; p < end; p++) {
                exponent = min(exponent * 10 + (*p - '0'), S64(MAX_U32));
            }
            scale -= exponent_negative ? -exponent : exponent;
        }
        if (scale < S64(MIN_S32) || scale > S64(MAX_S32)) {
            return {};
        }
        U64 start = 0;
        while (start < digits.length && digits.ptr[start] == 0) {
            start++;
        }
        VarInt unscaled{};
        unscaled.negative = neg && (start < digits.length);
        resize(unscaled.magnitude, digits.length - start);
        if (digits.length - start > 0) {
            os::memory_copy(unscaled.magnitude.ptr, digits.ptr + start, digits.length - start);
        }
        return Decimal{.scale = S32(scale), .unscaled = move(unscaled)};
    }

    Optional<Decimal> decimal_from_f64(F64 v) {
        if (!__builtin_isfinite(v)) {
            return {};
        }
        char buf[64];
        auto res = std::to_chars(buf, buf + sizeof(buf), v);
        return decimal_from_string(String8(buf, U64(res.ptr - buf)));
    }

    // colon-hex form with at most one "::" compression run
    static bool parse_ipv6(String8 s, U8 out[16]) {
        U16 groups[8]   = {};
        U32 n_groups    = 0;
        S32 compress_at = -1;
        U64 i           = 0;

        if (s.length >= 2 && s.data[0] == ':' && s.data[1] == ':') {
            compress_at = 0;
            i           = 2;
        }

        while (i < s.length) {
            if (n_groups >= 8) {
                return false;
            }
            String8 rest(s.data + i, s.length - i);
            if (find(rest, '.') && !find(rest, ':')) {
                Optional<os::IPv4Address> tail = net::parse_ipv4(rest);
                if (!tail || n_groups > 6) {
                    return false;
                }
                groups[n_groups++] = U16((tail->octets[0] << 8) | tail->octets[1]);
                groups[n_groups++] = U16((tail->octets[2] << 8) | tail->octets[3]);
                break;
            }
            U32 val     = 0;
            U32 ndigits = 0;
            while (i < s.length && ndigits < 4) {
                char c = s.data[i];
                U32  d;
                if (c >= '0' && c <= '9') {
                    d = U32(c - '0');
                } else if (c >= 'a' && c <= 'f') {
                    d = U32(c - 'a' + 10);
                } else if (c >= 'A' && c <= 'F') {
                    d = U32(c - 'A' + 10);
                } else {
                    break;
                }
                val = (val << 4) | d;
                i++;
                ndigits++;
            }
            if (ndigits == 0) {
                return false;
            }
            groups[n_groups++] = U16(val);

            if (i == s.length) {
                break;
            }
            if (s.data[i] != ':') {
                return false;
            }
            i++;
            if (i < s.length && s.data[i] == ':') {
                if (compress_at >= 0) {
                    return false; // only one "::" allowed
                }
                compress_at = S32(n_groups);
                i++;
                if (i == s.length) {
                    break;
                }
            }
        }

        U32 total_written = n_groups;
        if (compress_at < 0) {
            if (total_written != 8) {
                return false;
            }
        } else if (total_written > 8) {
            return false;
        }

        U32 zeros_to_insert = (compress_at >= 0) ? (8 - total_written) : 0;
        U32 out_idx         = 0;
        for (U32 g = 0; g < n_groups; g++) {
            if (S32(g) == compress_at) {
                for (U32 z = 0; z < zeros_to_insert; z++) {
                    out[out_idx * 2]     = 0;
                    out[out_idx * 2 + 1] = 0;
                    out_idx++;
                }
            }
            out[out_idx * 2]     = U8(groups[g] >> 8);
            out[out_idx * 2 + 1] = U8(groups[g] & 0xFF);
            out_idx++;
        }
        if (compress_at == S32(n_groups)) {
            for (U32 z = 0; z < zeros_to_insert; z++) {
                out[out_idx * 2]     = 0;
                out[out_idx * 2 + 1] = 0;
                out_idx++;
            }
        }
        return out_idx == 8;
    }

    Optional<Inet> inet_from_string(String8 s) {
        if (Optional<os::IPv4Address> address = net::parse_ipv4(s)) {
            Inet v4{};
            v4.v4 = address->octets;
            return v4;
        }
        Inet v6{};
        v6.is_v6 = true;
        if (parse_ipv6(s, &v6.v6[0])) {
            return v6;
        }
        return {};
    }

    S32 date_from_days(S64 days_since_epoch) {
        return S32(U32(days_since_epoch + DATE_EPOCH_OFFSET_DAYS));
    }

    S64 days_from_date(S32 date) {
        return S64(U32(date)) - DATE_EPOCH_OFFSET_DAYS;
    }

    // howard Hinnant's days_from_civil, proleptic Gregorian
    static S64 days_from_civil(S64 y, U32 m, U32 d) {
        y -= m <= 2 ? 1 : 0;
        S64 era = (y >= 0 ? y : y - 399) / 400;
        U64 yoe = U64(y - era * 400);
        U64 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
        U64 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        return era * 146097 + S64(doe) - 719468;
    }

    void civil_from_days(S64 z, S64& year, U32& month, U32& day) {
        z += 719468;
        S64 era = (z >= 0 ? z : z - 146096) / 146097;
        U64 doe = U64(z - era * 146097);
        U64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        S64 y   = S64(yoe) + era * 400;
        U64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        U64 mp  = (5 * doy + 2) / 153;
        day     = U32(doy - (153 * mp + 2) / 5 + 1);
        month   = U32(mp < 10 ? mp + 3 : mp - 9);
        year    = y + (month <= 2 ? 1 : 0);
    }

    struct Cursor {
        const char* p;
        const char* end;
    };

    static bool at_end(const Cursor& c) {
        return c.p == c.end;
    }

    static bool take(Cursor& c, char ch) {
        if (c.p != c.end && *c.p == ch) {
            c.p++;
            return true;
        }
        return false;
    }

    // between `min_digits` and `max_digits` decimal digits
    static Optional<U64> take_digits(Cursor& c, U64 min_digits, U64 max_digits, U64* count = nullptr) {
        U64 v = 0;
        U64 n = 0;
        while (c.p != c.end && n < max_digits && *c.p >= '0' && *c.p <= '9') {
            v = v * 10 + U64(*c.p - '0');
            c.p++;
            n++;
        }
        if (count) {
            *count = n;
        }
        if (n < min_digits) {
            return {};
        }
        return v;
    }

    static Optional<S64> parse_whole_integer(String8 s) {
        Cursor c{s.data, s.data + s.length};
        bool   neg = take(c, '-');
        if (!neg) {
            take(c, '+');
        }
        Optional<U64> v = take_digits(c, 1, 19);
        if (!v || !at_end(c)) {
            return {};
        }
        return neg ? -S64(*v) : S64(*v);
    }

    static U32 days_in_month(S64 year, U64 month) {
        constexpr U8 DAYS[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        bool         leap   = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
        return DAYS[month - 1] + (month == 2 && leap ? 1 : 0);
    }

    S64 add_months(S64 days, S64 months) {
        S64 year  = 0;
        U32 month = 0;
        U32 day   = 0;
        civil_from_days(days, year, month, day);
        S64 total = year * 12 + month - 1 + months;
        year      = floor_divide(total, 12);
        month     = U32(total - year * 12) + 1;
        return days_from_civil(year, month, min(day, days_in_month(year, month)));
    }

    static Optional<S64> parse_civil_date(Cursor& c, U64 max_year_digits) {
        bool          neg  = take(c, '-');
        Optional<U64> year = take_digits(c, 1, max_year_digits);
        if (!year || !take(c, '-')) {
            return {};
        }
        Optional<U64> month = take_digits(c, 1, 2);
        if (!month || *month < 1 || *month > 12 || !take(c, '-')) {
            return {};
        }
        Optional<U64> day = take_digits(c, 1, 2);
        if (!day || *day < 1 || *day > days_in_month(S64(*year), *month)) {
            return {};
        }
        return days_from_civil(neg ? -S64(*year) : S64(*year), U32(*month), U32(*day));
    }

    Optional<S32> date_from_string(String8 s) {
        if (Optional<S64> raw = parse_whole_integer(s)) {
            if (*raw < 0 || *raw > S64(MAX_U32)) {
                return {};
            }
            return S32(U32(*raw));
        }
        Cursor        c{s.data, s.data + s.length};
        Optional<S64> days = parse_civil_date(c, 9);
        if (!days || !at_end(c) || *days < -DATE_EPOCH_OFFSET_DAYS || *days >= DATE_EPOCH_OFFSET_DAYS) {
            return {};
        }
        return date_from_days(*days);
    }

    // `hh:mm[:ss[.f{1,9}]]` as nanoseconds; `require_seconds` for a time value
    static Optional<S64> parse_clock(Cursor& c, bool require_seconds) {
        Optional<U64> h = take_digits(c, 1, 2);
        if (!h || *h > 23 || !take(c, ':')) {
            return {};
        }
        Optional<U64> m = take_digits(c, 2, 2);
        if (!m || *m > 59) {
            return {};
        }
        U64 seconds = 0;
        U64 nanos   = 0;
        if (take(c, ':')) {
            Optional<U64> sec = take_digits(c, 2, 2);
            if (!sec || *sec > 59) {
                return {};
            }
            seconds = *sec;
            if (take(c, '.')) {
                U64           n    = 0;
                Optional<U64> frac = take_digits(c, 1, 9, &n);
                if (!frac) {
                    return {};
                }
                nanos = *frac;
                for (; n < 9; n++) {
                    nanos *= 10;
                }
            }
        } else if (require_seconds) {
            return {};
        }
        return S64(((*h * 60 + *m) * 60 + seconds) * 1'000'000'000ull + nanos);
    }

    Optional<S64> time_from_string(String8 s) {
        if (Optional<S64> raw = parse_whole_integer(s)) {
            if (*raw < 0 || *raw >= 86'400'000'000'000LL) {
                return {};
            }
            return raw;
        }
        Cursor        c{s.data, s.data + s.length};
        Optional<S64> ns = parse_clock(c, true);
        if (!ns || !at_end(c)) {
            return {};
        }
        return ns;
    }

    Optional<S64> timestamp_from_string(String8 s) {
        if (Optional<S64> raw = parse_whole_integer(s)) {
            return raw;
        }
        Cursor        c{s.data, s.data + s.length};
        Optional<S64> days = parse_civil_date(c, 4);
        if (!days) {
            return {};
        }
        S64 ms = *days * 86'400'000LL;
        if (take(c, 'T') || take(c, ' ')) {
            Optional<S64> ns = parse_clock(c, false);
            if (!ns) {
                return {};
            }
            ms += *ns / 1'000'000;
        }
        // zone: Z, UTC, GMT, or +hh[[:]mm] / -hh[[:]mm], optionally after a space
        take(c, ' ');
        String8 zone(c.p, U64(c.end - c.p));
        if (zone == "Z" || zone == "z" || zone == "UTC" || zone == "GMT") {
            c.p = c.end;
        } else if (c.p != c.end && (*c.p == '+' || *c.p == '-')) {
            bool neg = *c.p == '-';
            c.p++;
            Optional<U64> zh = take_digits(c, 2, 2);
            if (!zh) {
                return {};
            }
            take(c, ':');
            Optional<U64> zm        = take_digits(c, 0, 2);
            S64           offset_ms = S64((*zh * 60 + (zm ? *zm : 0)) * 60'000);
            ms -= neg ? -offset_ms : offset_ms;
        }
        if (!at_end(c)) {
            return {};
        }
        return ms;
    }
}
