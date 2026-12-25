module;
#include <math.h>

module cql.engine.execute.arithmetic;

import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.column_types.big_int;
import cql.engine.execute.functions;
import cql.engine.execute.literal_widen;

namespace cql::arithmetic {
    using type::Basic;

    String8 function_name(ArithmeticOperator op) {
        switch (op) {
            case ArithmeticOperator::plus:
                return "_add";
            case ArithmeticOperator::minus:
                return "_substract";
            case ArithmeticOperator::times:
                return "_multiply";
            case ArithmeticOperator::divide:
                return "_divide";
            case ArithmeticOperator::mod:
                return "_modulo";
        }
        return "?";
    }

    // ========================================================================
    // types
    // ========================================================================
    static bool is_floating(Basic t) {
        return t == Basic::float_ || t == Basic::double_ || t == Basic::decimal;
    }

    // the type's width in bytes, above every fixed one for a varint or decimal
    static U32 number_width(Basic t) {
        switch (t) {
            case Basic::tinyint:
                return 1;
            case Basic::smallint:
                return 2;
            case Basic::int_:
            case Basic::float_:
                return 4;
            case Basic::varint:
            case Basic::decimal:
                return 16;
            default:
                return 8;
        }
    }

    static Basic wider_number(Basic a, Basic b) {
        const U32 width = max(number_width(a), number_width(b));
        if (is_floating(a) || is_floating(b)) {
            if (width <= 4) {
                return Basic::float_;
            }
            return width == 8 ? Basic::double_ : Basic::decimal;
        }
        switch (width) {
            case 1:
                return Basic::tinyint;
            case 2:
                return Basic::smallint;
            case 4:
                return Basic::int_;
            case 8:
                return Basic::bigint;
            default:
                return Basic::varint;
        }
    }

    Optional<Basic> result_type(ArithmeticOperator op, Basic a, Basic b) {
        if (type::is_numeric(a) && type::is_numeric(b)) {
            return wider_number(a, b);
        }
        if (type::is_text(a) && type::is_text(b) && op == ArithmeticOperator::plus) {
            return a == Basic::ascii && b == Basic::ascii ? Basic::ascii : Basic::text;
        }
        const bool moves = op == ArithmeticOperator::plus || op == ArithmeticOperator::minus;
        if (moves && b == Basic::duration && (a == Basic::date || a == Basic::timestamp)) {
            return a;
        }
        return {};
    }

    // ========================================================================
    // numbers
    // ========================================================================
    using Result = Expected<ColumnValue, AutoString8>;

    static Result fail(AutoString8 reason) {
        return Unexpected<AutoString8>{move(reason)};
    }

    template<typename T>
    static T calculate_floating(ArithmeticOperator op, T a, T b) {
        switch (op) {
            case ArithmeticOperator::plus:
                return a + b;
            case ArithmeticOperator::minus:
                return a - b;
            case ArithmeticOperator::times:
                return a * b;
            case ArithmeticOperator::divide:
                return a / b;
            case ArithmeticOperator::mod:
                return T(fmod(a, b));
        }
        return a;
    }

    static BigInt negated(BigInt v) {
        v.negative = !v.negative && v.limbs.length > 0;
        return v;
    }

    static BigInt calculate_integer(ArithmeticOperator op, const BigInt& a, const BigInt& b) {
        switch (op) {
            case ArithmeticOperator::plus:
                return big_add(a, b);
            case ArithmeticOperator::minus:
                return big_add(a, negated(b));
            case ArithmeticOperator::times:
                return big_multiply(a, b);
            case ArithmeticOperator::divide:
                return big_divide(a, b).quotient;
            case ArithmeticOperator::mod:
                return big_divide(a, b).remainder;
        }
        return a;
    }

    static Optional<Decimal> calculate_decimal(ArithmeticOperator op, const Decimal& a, const Decimal& b) {
        switch (op) {
            case ArithmeticOperator::plus:
                return decimal_sum(a, b);
            case ArithmeticOperator::minus:
                return decimal_sum(a, decimal_negate(b));
            case ArithmeticOperator::times:
                return decimal_multiply(a, b);
            case ArithmeticOperator::divide:
                return decimal_divide(a, b);
            case ArithmeticOperator::mod:
                return decimal_remainder(a, b);
        }
        return a;
    }

    static F64 floating_value(const Operand& v) {
        return get<F64>(functions::cast_value(v.value, v.type, Basic::double_));
    }

    static Expected<Decimal, AutoString8> decimal_value(const Operand& v) {
        if (v.type != Basic::float_ && v.type != Basic::double_) {
            return get<Decimal>(functions::cast_value(v.value, v.type, Basic::decimal));
        }
        F64 f = floating_value(v);
        if (!__builtin_isfinite(f)) {
            return Unexpected<AutoString8>{"A "_as + (__builtin_isnan(f) ? "NaN" : "Infinity") + " cannot be converted into a decimal"};
        }
        return get<Decimal>(functions::cast_value(f, Basic::double_, Basic::decimal));
    }

    static Result calculate_number(ArithmeticOperator op, const Operand& a, const Operand& b, Basic result) {
        const bool divides = op == ArithmeticOperator::divide || op == ArithmeticOperator::mod;
        if (result == Basic::float_) {
            return ColumnValue{calculate_floating(op, F32(floating_value(a)), F32(floating_value(b)))};
        }
        if (result == Basic::double_) {
            return ColumnValue{calculate_floating(op, floating_value(a), floating_value(b))};
        }
        if (result == Basic::decimal) {
            auto x = decimal_value(a);
            auto y = decimal_value(b);
            if (!x || !y) {
                return fail(move(x ? y.error() : x.error()));
            }
            if (divides && y->unscaled.magnitude.length == 0) {
                return fail("BigInteger divide by zero"_as);
            }
            Optional<Decimal> d = calculate_decimal(op, *x, *y);
            return d ? Result{ColumnValue{move(*d)}} : fail("the result needs more than "_as + plexdb::to_str(DECIMAL_MAX_DIGITS) + " digits");
        }
        BigInt x = big_from_varint(get<VarInt>(functions::cast_value(a.value, a.type, Basic::varint)));
        BigInt y = big_from_varint(get<VarInt>(functions::cast_value(b.value, b.type, Basic::varint)));
        if (divides && y.limbs.length == 0) {
            return fail(AutoString8(result == Basic::varint ? "BigInteger divide by zero" : "/ by zero"));
        }
        return functions::cast_value(varint_from_big(calculate_integer(op, x, y)), Basic::varint, result);
    }

    ColumnValue negate(const Operand& operand) {
        if (type_matches_tag<Null>(operand.value) || type_matches_tag<Empty>(operand.value)) {
            return Null{};
        }
        switch (operand.type) {
            case Basic::float_:
                return -get<F32>(operand.value);
            case Basic::double_:
                return -get<F64>(operand.value);
            case Basic::decimal:
                return decimal_negate(get<Decimal>(operand.value));
            default: {
                BigInt v = big_from_varint(get<VarInt>(functions::cast_value(operand.value, operand.type, Basic::varint)));
                return functions::cast_value(varint_from_big(negated(move(v))), Basic::varint, operand.type);
            }
        }
    }

    // ========================================================================
    // dates and timestamps
    // ========================================================================
    constexpr S64 MS_PER_DAY = 86400000;
    constexpr S64 NS_PER_MS  = 1000000;

    // @note wraps like Java's long, which is what a timestamp is there
    static S64 wrapping_add(S64 a, S64 b) {
        return S64(U64(a) + U64(b));
    }

    static Result move_by(const Operand& from, const Duration& duration, S64 sign) {
        const bool        is_date = from.type == Basic::date;
        const S64         months  = sign * duration.months;
        const S64         days    = sign * duration.days;
        const AutoString8 text    = plexdb::to_str(duration);
        if (is_date) {
            if (duration.nanoseconds != 0) {
                return fail("The duration must have a day precision. Was: "_as + text);
            }
            S64 moved = add_months(days_from_date(get<S32>(from.value)), months) + days;
            if (moved < -DATE_EPOCH_OFFSET_DAYS || moved >= DATE_EPOCH_OFFSET_DAYS) {
                return fail("the result is out of the range of a date"_as);
            }
            return ColumnValue{date_from_days(moved)};
        }
        if (duration.nanoseconds % NS_PER_MS != 0) {
            return fail("The duration must have a millisecond precision. Was: "_as + text);
        }
        const S64 ms    = get<S64>(from.value);
        const S64 day   = floor_divide(ms, MS_PER_DAY);
        const S64 moved = add_months(day, months) + days;
        const S64 delta = S64(U64(moved - day) * U64(MS_PER_DAY));
        return ColumnValue{wrapping_add(wrapping_add(ms, delta), sign * (duration.nanoseconds / NS_PER_MS))};
    }

    Result calculate(ArithmeticOperator op, const Operand& a, const Operand& b) {
        Optional<Basic> result = result_type(op, a.type, b.type);
        assert_true(result.has_value(), "no such operation");
        if (type_matches_tag<Null>(a.value) || type_matches_tag<Null>(b.value)) {
            return ColumnValue{Null{}};
        }
        if (type::is_text(*result)) {
            return ColumnValue{get<AutoString8>(a.value) + get<AutoString8>(b.value)};
        }
        // an empty value of any other type has nothing to calculate with
        if (type_matches_tag<Empty>(a.value) || type_matches_tag<Empty>(b.value)) {
            return ColumnValue{Null{}};
        }
        if (b.type == Basic::duration) {
            return move_by(a, get<Duration>(b.value), op == ArithmeticOperator::plus ? 1 : -1);
        }
        return calculate_number(op, a, b, *result);
    }
}
