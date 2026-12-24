export module cql.column_types.big_int;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.column_types;

using namespace plexdb;

export namespace cql::column_types {
    // An integer of any size: a sign and a magnitude in little-endian limbs, without leading zeros.
    // Zero has no limbs and is not negative.
    struct BigInt {
        bool              negative = false;
        DynamicArray<U32> limbs;
    };

    BigInt big_from_varint(const VarInt& v);
    BigInt big_from_s128(__int128 v);
    VarInt varint_from_big(const BigInt& v);

    BigInt big_add(const BigInt& a, const BigInt& b);
    // `v` times 10 to the power `digits`; unchanged for a negative `digits`.
    BigInt big_scale_up(BigInt v, S32 digits);
    // Truncates toward zero; `remainder` is that of the magnitude.
    BigInt big_divide(const BigInt& a, U64 d, U64& remainder);
    BigInt big_divide_half_even(const BigInt& a, U64 d);

    // The magnitude in decimal.
    AutoString8 big_digits(const BigInt& v);

    Decimal decimal_add(const Decimal& a, const Decimal& b);
}
