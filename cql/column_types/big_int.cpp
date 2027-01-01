module cql.column_types.big_int;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.column_types;

namespace cql::column_types {
    static void trim(BigInt& v) {
        while (v.limbs.length > 0 && v.limbs[v.limbs.length - 1] == 0) {
            pop_back(v.limbs);
        }
        v.negative &= v.limbs.length > 0;
    }

    BigInt big_from_varint(const VarInt& v) {
        BigInt out{.negative = v.negative, .limbs = {}};
        U64    n = v.magnitude.length;
        resize(out.limbs, ceil_div(n, 4_u64));
        for (U64 i = 0; i < n; i++) {
            U64 shift = i % 4 * 8;
            out.limbs[i / 4] |= U32(v.magnitude.ptr[n - 1 - i]) << shift;
        }
        trim(out);
        return out;
    }

    VarInt varint_from_big(const BigInt& v) {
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

    BigInt big_from_s128(__int128 v) {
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

    BigInt big_add(const BigInt& a, const BigInt& b) {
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

    BigInt big_divide(const BigInt& a, U64 d, U64& remainder) {
        BigInt out{.negative = a.negative, .limbs = {}};
        resize(out.limbs, a.limbs.length);
        remainder = 0;
        for (U64 i = a.limbs.length; i-- > 0;) {
            // @note the remainder is below d, so the quotient fits in a limb
            unsigned __int128 partial = (unsigned __int128)(remainder) << 32 | a.limbs[i];
            out.limbs[i]              = U32(partial / d);
            remainder                 = U64(partial % d);
        }
        trim(out);
        return out;
    }

    BigInt big_multiply(const BigInt& a, const BigInt& b) {
        BigInt out{.negative = a.negative != b.negative, .limbs = {}};
        resize(out.limbs, a.limbs.length + b.limbs.length);
        for (U64 i = 0; i < a.limbs.length; i++) {
            U64 carry = 0;
            for (U64 j = 0; j < b.limbs.length; j++) {
                U64 sum          = U64(a.limbs[i]) * b.limbs[j] + out.limbs[i + j] + carry;
                out.limbs[i + j] = U32(sum);
                carry            = sum >> 32;
            }
            out.limbs[i + b.limbs.length] = U32(carry);
        }
        trim(out);
        return out;
    }

    // `v` times 2 to the power `bits`, below 32, with one more limb
    static DynamicArray<U32> shifted_up(const DynamicArray<U32>& v, U32 bits) {
        DynamicArray<U32> out;
        U64               carry = 0;
        for (U32 limb : v) {
            carry |= U64(limb) << bits;
            push_back(out, U32(carry));
            carry >>= 32;
        }
        push_back(out, U32(carry));
        return out;
    }

    BigQuotient big_divide(const BigInt& a, const BigInt& b) {
        assert_true(b.limbs.length > 0, "division by zero");
        if (compare_magnitude(a, b) < 0) {
            return {.quotient = {}, .remainder = a};
        }
        const bool negative = a.negative != b.negative;
        const U64  n        = b.limbs.length;
        if (n == 1) {
            U64    remainder  = 0;
            BigInt quotient   = big_divide(a, U64(b.limbs[0]), remainder);
            BigInt rest       = big_from_s128(a.negative ? -__int128(remainder) : __int128(remainder));
            quotient.negative = negative && quotient.limbs.length > 0;
            return {.quotient = move(quotient), .remainder = move(rest)};
        }
        // @note Knuth's algorithm D: with the divisor's top bit set, the quotient limb estimated
        // from the top limbs is at most two too large
        const U32         shift   = U32(__builtin_clz(b.limbs[n - 1]));
        DynamicArray<U32> rest    = shifted_up(a.limbs, shift);
        DynamicArray<U32> divisor = shifted_up(b.limbs, shift);
        BigInt            quotient{.negative = negative, .limbs = {}};
        resize(quotient.limbs, a.limbs.length - n + 1);
        for (U64 j = quotient.limbs.length; j-- > 0;) {
            U64 top       = U64(rest[j + n]) << 32 | rest[j + n - 1];
            U64 estimate  = top / divisor[n - 1];
            U64 remainder = top % divisor[n - 1];
            while (estimate > MAX_U32 || (remainder <= MAX_U32 && estimate * divisor[n - 2] > (remainder << 32 | rest[j + n - 2]))) {
                estimate--;
                remainder += divisor[n - 1];
            }
            U64 carry  = 0;
            S64 borrow = 0;
            for (U64 i = 0; i <= n; i++) {
                U64 product = carry + (i < n ? estimate * divisor[i] : 0);
                S64 diff    = S64(rest[i + j]) - S64(U32(product)) - borrow;
                rest[i + j] = U32(diff);
                carry       = product >> 32;
                borrow      = diff < 0;
            }
            if (borrow != 0) {
                estimate--;
                U64 sum = 0;
                for (U64 i = 0; i <= n; i++) {
                    sum += U64(rest[i + j]) + (i < n ? divisor[i] : 0);
                    rest[i + j] = U32(sum);
                    sum >>= 32;
                }
            }
            quotient.limbs[j] = U32(estimate);
        }
        BigInt remainder{.negative = a.negative, .limbs = {}};
        for (U64 i = 0; i < n; i++) {
            push_back(remainder.limbs, U32((U64(rest[i + 1]) << 32 | rest[i]) >> shift));
        }
        trim(quotient);
        trim(remainder);
        return {.quotient = move(quotient), .remainder = move(remainder)};
    }

    BigInt big_divide_half_even(const BigInt& a, U64 d) {
        U64    remainder = 0;
        BigInt quotient  = big_divide(a, d, remainder);
        bool   odd       = quotient.limbs.length > 0 && (quotient.limbs[0] & 1);
        U64    rest      = d - remainder;
        bool   round_up  = remainder > rest || (remainder == rest && odd);
        return round_up ? big_add(quotient, big_from_s128(a.negative ? -1 : 1)) : quotient;
    }

    BigInt big_scale_up(BigInt v, S32 digits) {
        for (S32 i = 0; i < digits; i++) {
            v = big_multiply_small(v, 10);
        }
        return v;
    }

    AutoString8 big_digits(const BigInt& v) {
        if (v.limbs.length == 0) {
            return "0"_as;
        }
        DynamicArray<char> reversed;
        BigInt             cur = v;
        cur.negative           = false;
        while (cur.limbs.length > 0) {
            U64 rem = 0;
            cur     = big_divide(cur, 1000000000, rem);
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

    static BigInt unscaled_at(const Decimal& d, S32 scale) {
        return big_scale_up(big_from_varint(d.unscaled), scale - d.scale);
    }

    Decimal decimal_add(const Decimal& a, const Decimal& b) {
        S32 scale = max(a.scale, b.scale);
        return Decimal{.scale = scale, .unscaled = varint_from_big(big_add(unscaled_at(a, scale), unscaled_at(b, scale)))};
    }

    Decimal decimal_negate(const Decimal& v) {
        Decimal out = v;
        if (out.unscaled.magnitude.length > 0) {
            out.unscaled.negative = !out.unscaled.negative;
        }
        return out;
    }

    static S64 digit_count(const Decimal& d) {
        return S64(big_digits(big_from_varint(d.unscaled)).length);
    }

    static Optional<Decimal> decimal_of(const BigInt& unscaled, S64 scale) {
        if (scale < MIN_S32 || scale > MAX_S32) {
            return {};
        }
        return Decimal{.scale = S32(scale), .unscaled = varint_from_big(unscaled)};
    }

    static bool fits_at(const Decimal& d, S64 scale) {
        return digit_count(d) + scale - d.scale <= DECIMAL_MAX_DIGITS;
    }

    // drops trailing zeros while the scale is above `least`
    static Optional<Decimal> strip_zeros(BigInt unscaled, S64 scale, S64 least) {
        U64 digit = 0;
        while (scale > least && unscaled.limbs.length > 0) {
            BigInt shorter = big_divide(unscaled, 10, digit);
            if (digit != 0) {
                break;
            }
            unscaled = move(shorter);
            scale--;
        }
        return decimal_of(unscaled, unscaled.limbs.length > 0 ? scale : max(least, S64(0)));
    }

    Optional<Decimal> decimal_sum(const Decimal& a, const Decimal& b) {
        S64 scale = max(a.scale, b.scale);
        return fits_at(a, scale) && fits_at(b, scale) ? Optional<Decimal>{decimal_add(a, b)} : Optional<Decimal>{};
    }

    Optional<Decimal> decimal_multiply(const Decimal& a, const Decimal& b) {
        return decimal_of(big_multiply(big_from_varint(a.unscaled), big_from_varint(b.unscaled)), S64(a.scale) + b.scale);
    }

    Optional<Decimal> decimal_divide(const Decimal& a, const Decimal& b) {
        constexpr S64 MIN_DIGITS = 32;
        constexpr S64 MAX_SCALE  = 1000;
        const S64     a_digits   = digit_count(a);
        const S64     b_digits   = digit_count(b);
        const S64     first      = (a_digits - a.scale) - (b_digits - b.scale);
        const S64     scale      = min(max(max(MIN_DIGITS - first, MIN_DIGITS), S64(max(a.scale, b.scale))), MAX_SCALE);
        const S64     shift      = scale + b.scale - a.scale;
        if (a_digits + shift > DECIMAL_MAX_DIGITS || b_digits - shift > DECIMAL_MAX_DIGITS) {
            return {};
        }
        BigInt      dividend = big_scale_up(big_from_varint(a.unscaled), S32(shift));
        BigInt      divisor  = big_scale_up(big_from_varint(b.unscaled), S32(-shift));
        BigQuotient result   = big_divide(dividend, divisor);
        BigInt      rest     = result.remainder;
        if (compare_magnitude(add_magnitude(rest, rest), divisor) >= 0) {
            bool negative   = dividend.negative != divisor.negative;
            result.quotient = big_add(result.quotient, big_from_s128(negative ? -1 : 1));
        }
        return strip_zeros(move(result.quotient), scale, MIN_S32);
    }

    Optional<Decimal> decimal_remainder(const Decimal& a, const Decimal& b) {
        S64 scale = max(a.scale, b.scale);
        if (!fits_at(a, scale) || !fits_at(b, scale)) {
            return {};
        }
        // @note the scale is that of `a - b * q`, where `q` is the whole quotient at a scale of
        // `a.scale - b.scale`, or the nearest that holds it
        BigQuotient       result   = big_divide(unscaled_at(a, S32(scale)), unscaled_at(b, S32(scale)));
        S64               wanted   = S64(a.scale) - b.scale;
        Optional<Decimal> quotient = wanted < 0 && result.quotient.limbs.length > 0 ? strip_zeros(move(result.quotient), 0, wanted) : Optional<Decimal>{};
        S64               shown    = max(S64(a.scale), b.scale + (quotient ? S64(quotient->scale) : wanted));
        BigInt            rest     = move(result.remainder);
        if (rest.limbs.length == 0) {
            return decimal_of(rest, shown);
        }
        return strip_zeros(move(rest), scale, shown);
    }
}
