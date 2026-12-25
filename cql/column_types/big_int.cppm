export module cql.column_types.big_int;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.column_types;

using namespace plexdb;

export namespace cql::column_types {
    // an integer of any size: a sign and a magnitude in little-endian limbs, without leading zeros.
    // Zero has no limbs and is not negative
    struct BigInt {
        bool              negative = false;
        DynamicArray<U32> limbs;
    };

    BigInt big_from_varint(const VarInt& v);
    BigInt big_from_s128(__int128 v);
    VarInt varint_from_big(const BigInt& v);

    BigInt big_add(const BigInt& a, const BigInt& b);
    // `v` times 10 to the power `digits`; unchanged for a negative `digits`
    BigInt big_scale_up(BigInt v, S32 digits);
    // truncates toward zero; `remainder` is that of the magnitude
    BigInt big_divide(const BigInt& a, U64 d, U64& remainder);
    BigInt big_multiply(const BigInt& a, const BigInt& b);
    struct BigQuotient {
        BigInt quotient;
        BigInt remainder; // has the sign of the dividend
    };
    // truncates toward zero
    // @precondition the divisor is not zero
    BigQuotient big_divide(const BigInt& a, const BigInt& b);
    BigInt      big_divide_half_even(const BigInt& a, U64 d);

    // the magnitude in decimal
    AutoString8 big_digits(const BigInt& v);

    Decimal decimal_add(const Decimal& a, const Decimal& b);
    Decimal decimal_negate(const Decimal& v);
    // the operators below give nothing when the result, or a step to it, takes more than
    // DECIMAL_MAX_DIGITS digits or a scale out of range
    constexpr S64     DECIMAL_MAX_DIGITS = 10000;
    Optional<Decimal> decimal_sum(const Decimal& a, const Decimal& b);
    Optional<Decimal> decimal_multiply(const Decimal& a, const Decimal& b);
    // rounds half up to at least 32 significant digits, without trailing zeros
    // @precondition the divisor is not zero
    Optional<Decimal> decimal_divide(const Decimal& a, const Decimal& b);
    // @precondition the divisor is not zero
    Optional<Decimal> decimal_remainder(const Decimal& a, const Decimal& b);
}
