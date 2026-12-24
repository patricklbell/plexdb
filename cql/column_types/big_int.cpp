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
        resize(out.limbs, (n + 3) / 4);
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
            return AutoString8("0");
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
}
