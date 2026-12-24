module;
#include <initializer_list>
#include <math.h>
#include <stdlib.h>

module cql.engine.execute.functions;

import plexdb.base;
import plexdb.os;
import plexdb.expected;
import plexdb.tagged_union;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.column_types.big_int;
import cql.column_types.uuid;
import cql.column_types.vint;
import cql.language.codec;
import cql.language.column_value;
import cql.engine.execute.json;
import cql.engine.execute.literal_widen;
import cql.engine.execute.value_text;
import cql.engine.storage.key;

using namespace plexdb;
using namespace cql::column_types;

namespace cql::functions {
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

    // ========================================================================
    // casts
    // ========================================================================
    bool can_cast(type::Basic from, type::Basic to) {
        if (from == to) {
            return true;
        }
        if (type::is_text(to)) {
            return from != type::Basic::blob && from != type::Basic::duration;
        }
        if (type::is_numeric(from) && type::is_numeric(to)) {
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
                    unscaled = big_add(big_scale_up(unscaled, 1), big_from_s128(digits[i] - '0'));
                }
                unscaled.negative = d.unscaled.negative && unscaled.limbs.length > 0;
                d.unscaled        = varint_from_big(unscaled);
                d.scale           = scale - exponent;
                return ColumnValue{move(d)};
            }
        } else {
            f = strtod(value_text(v, from).c_str, nullptr);
            if (to == type::Basic::varint) {
                const Decimal& d = get<Decimal>(v);
                BigInt         b = big_from_varint(d.unscaled);
                for (S32 i = 0; i < d.scale; i++) {
                    U64 rem = 0;
                    b       = big_divide(b, 10, rem);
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
        if (type::is_text(to)) {
            return ColumnValue{value_text(v, from)};
        }
        if (type::is_numeric(from) && type::is_numeric(to)) {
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
        return ColumnValue{move(out)};
    }

    static bool valid_utf8(const U8* s, U64 n) {
        for (U64 i = 0; i < n;) {
            U8  c     = s[i];
            U64 extra = 0; // continuation bytes after the first
            if ((c & 0xe0) == 0xc0) {
                extra = 1;
            } else if ((c & 0xf0) == 0xe0) {
                extra = 2;
            } else if ((c & 0xf8) == 0xf0) {
                extra = 3;
            } else if (c >= 0x80) {
                return false;
            }
            if (i + extra >= n) {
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
        if (blob.value.length == 0 && !type::is_text(fn.subject) && fn.subject != type::Basic::blob) {
            return ColumnValue{Empty{}};
        }
        if (!valid_body(blob.value.ptr, blob.value.length, fn.subject)) {
            return Unexpected{"In call to function system."_as + fn.name + ", value " + to_str(args[0], type::Basic::blob) + " is not a valid binary representation for type " + to_str(fn.subject)};
        }
        return codec::decode_body(blob.value.ptr, blob.value.length, fn.subject);
    }

    static CallResult token_of(const Native&, TArrayView<const ColumnValue> args, const CallContext& ctx) {
        DynamicArray<ColumnValue> row;
        resize(row, ctx.table->cols.length);
        for (U64 i = 0; i < args.length; i++) {
            row[ctx.table->partition_key_col_indices[i]] = args[i];
        }
        return ColumnValue{key::compute_partition_token(*ctx.table, {row.ptr, row.length})};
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

        add0("uuid", type::Basic::uuid, [](const Native&, TArrayView<const ColumnValue>, const CallContext&) -> CallResult {
            return ColumnValue{random_uuid()};
        });
        for (const char* name : {"now", "current_timeuuid", "currenttimeuuid"}) {
            add0(name, type::Basic::timeuuid, [](const Native&, TArrayView<const ColumnValue>, const CallContext&) -> CallResult {
                return ColumnValue{now_timeuuid()};
            });
        }
        for (const char* name : {"current_timestamp", "currenttimestamp"}) {
            add0(name, type::Basic::timestamp, [](const Native&, TArrayView<const ColumnValue>, const CallContext&) -> CallResult {
                return ColumnValue{S64(os::unix_ms_now())};
            });
        }
        for (const char* name : {"current_date", "currentdate"}) {
            add0(name, type::Basic::date, [](const Native&, TArrayView<const ColumnValue>, const CallContext&) -> CallResult {
                return ColumnValue{date_from_days(os::unix_days_now())};
            });
        }
        for (const char* name : {"current_time", "currenttime"}) {
            add0(name, type::Basic::time, [](const Native&, TArrayView<const ColumnValue>, const CallContext&) -> CallResult {
                return ColumnValue{os::unix_ns_since_midnight_now()};
            });
        }

        Impl to_date = [](const Native&, TArrayView<const ColumnValue> args, const CallContext& ctx) -> CallResult {
            return ColumnValue{date_from_days(floor_divide(ms_of(args[0], *type::as_basic(ctx.parameters[0])), 86400000LL))};
        };
        Impl to_timestamp = [](const Native&, TArrayView<const ColumnValue> args, const CallContext& ctx) -> CallResult {
            return ColumnValue{ms_of(args[0], *type::as_basic(ctx.parameters[0]))};
        };
        for (const char* name : {"to_date", "todate"}) {
            add1(name, type::Basic::timeuuid, type::Basic::date, to_date);
            add1(name, type::Basic::timestamp, type::Basic::date, to_date);
        }
        for (const char* name : {"to_timestamp", "totimestamp"}) {
            add1(name, type::Basic::timeuuid, type::Basic::timestamp, to_timestamp);
            add1(name, type::Basic::date, type::Basic::timestamp, to_timestamp);
        }
        for (const char* name : {"to_unix_timestamp", "tounixtimestamp"}) {
            add1(name, type::Basic::timeuuid, type::Basic::bigint, to_timestamp);
            add1(name, type::Basic::timestamp, type::Basic::bigint, to_timestamp);
            add1(name, type::Basic::date, type::Basic::bigint, to_timestamp);
        }
        add1("dateof", type::Basic::timeuuid, type::Basic::timestamp, to_timestamp);
        add1("unixtimestampof", type::Basic::timeuuid, type::Basic::bigint, to_timestamp);
        for (const char* name : {"min_timeuuid", "mintimeuuid"}) {
            add1(name, type::Basic::timestamp, type::Basic::timeuuid, [](const Native&, TArrayView<const ColumnValue> args, const CallContext&) -> CallResult {
                return ColumnValue{min_timeuuid(get<S64>(args[0]))};
            });
        }
        for (const char* name : {"max_timeuuid", "maxtimeuuid"}) {
            add1(name, type::Basic::timestamp, type::Basic::timeuuid, [](const Native&, TArrayView<const ColumnValue> args, const CallContext&) -> CallResult {
                return ColumnValue{max_timeuuid(get<S64>(args[0]))};
            });
        }

        for (U64 b = 0; b < U64(type::Basic::COUNT); b++) {
            type::Basic t = type::Basic(b);
            if (t == type::Basic::hex || t == type::Basic::blob) {
                continue;
            }
            AutoString8 type_name = AutoString8(to_str(t));
            for (bool snake : {false, true}) {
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
        push_back(natives, Native{.name = "token"_as, .params = {}, .return_type = type::Basic::bigint, .impl = token_of});

        push_back(
            natives,
            Native{.name = "count"_as, .aggregate = Aggregate::Count, .arity = 1, .params = {}, .return_type = type::Basic::bigint}
        );
        for (String8 name : {String8("tojson"), String8("to_json")}) {
            push_back(natives, Native{.name = AutoString8(name), .arity = 1, .params = {}, .return_type = type::Basic::text, .impl = [](const Native&, TArrayView<const ColumnValue> args, const CallContext& ctx) -> CallResult {
                                          return ColumnValue{json::to_json(args[0], ctx.parameters[0])};
                                      },
                                      .called_on_null = true});
        }
        // @note fromJson() takes its receiver's type, so the evaluator converts it where that is known
        for (String8 name : {String8("fromjson"), String8("from_json")}) {
            push_back(natives, Native{.name = AutoString8(name), .arity = 1, .params = {type::Basic::text}, .return_type = type::Basic::text, .impl = [](const Native&, TArrayView<const ColumnValue>, const CallContext&) -> CallResult {
                                          return Unexpected{"fromJson() cannot be used in the selection clause of a SELECT statement"_as};
                                      }});
        }
        push_back(
            natives,
            Native{.name = "max"_as, .aggregate = Aggregate::Max, .arity = 1, .params = {}, .returns = Returns::FirstArgument}
        );
        push_back(
            natives,
            Native{.name = "min"_as, .aggregate = Aggregate::Min, .arity = 1, .params = {}, .returns = Returns::FirstArgument}
        );
        for (type::Basic t : {type::Basic::tinyint, type::Basic::smallint, type::Basic::int_, type::Basic::bigint, type::Basic::float_, type::Basic::double_, type::Basic::decimal, type::Basic::varint, type::Basic::counter}) {
            type::Basic ret = t == type::Basic::counter ? type::Basic::bigint : t;
            push_back(natives, Native{
                                   .name = "sum"_as, .aggregate = Aggregate::Sum, .arity = 1, .params = {t, {}},
                                              .return_type = ret
            });
            push_back(natives, Native{
                                   .name = "avg"_as, .aggregate = Aggregate::Avg, .arity = 1, .params = {t, {}},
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
        return starts_with(lowered, prefix) ? AutoString8(slice(lowered, prefix.length, lowered.length)) : lowered;
    }

    bool is_from_json(String8 name) {
        AutoString8 n = normalized(name);
        return n == "fromjson" || n == "from_json";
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

    // Cassandra's preferred type for a constant, which matches a parameter of that type exactly
    // the type Cassandra gives a constant where nothing else types it; empty for null
    static Optional<type::Basic> preferred_type(const Literal& lit) {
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
                return type::is_numeric(to) || to == type::Basic::timestamp || to == type::Basic::date || to == type::Basic::time;
            } else if constexpr (SameAs<T, F64>) {
                return to == type::Basic::float_ || to == type::Basic::double_ || to == type::Basic::decimal;
            } else if constexpr (SameAs<T, AutoString8>) {
                return type::is_text(to) || to == type::Basic::timestamp || to == type::Basic::date || to == type::Basic::time || to == type::Basic::inet || to == type::Basic::duration;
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
            Optional<type::Basic> b = type::as_basic(*arg.type);
            if (!b) {
                return Match::None;
            }
            if (*b == *param || (type::is_text(*b) && type::is_text(*param) && *b != type::Basic::ascii && *param != type::Basic::ascii)) {
                return Match::Exact;
            }
            return *b == type::Basic::ascii && type::is_text(*param) ? Match::Weak : Match::None;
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
        DynamicArray<AutoString8> params;
        for (U8 i = 0; i < fn.arity; i++) {
            push_back(params, AutoString8(fn.params[i] ? to_str(*fn.params[i]) : String8("any")));
        }
        return "system."_as + fn.name + "(" + join(params, ", ") + ")";
    }

    Expected<Resolution, AutoString8> resolve(String8 name, TArrayView<const Argument> args, const schema::Table* table) {
        AutoString8                 n   = normalized(name);
        const DynamicArray<Native>& all = natives();
        DynamicArray<U32>           candidates;
        for (U32 i = 0; i < all.length; i++) {
            if (all[i].name == n) {
                push_back(candidates, i);
            }
        }
        if (candidates.length == 0) {
            return Unexpected{"Unknown function "_as + AutoString8(name)};
        }
        const Native& first = all[candidates[0]];
        if (first.name == String8("token")) {
            U64 n_pk = table != nullptr ? table->partition_key_col_indices.length : 0;
            if (args.length != n_pk) {
                return Unexpected{fmt(
                    "Invalid number of arguments in call to function system.token: %llu required but %llu provided",
                    (unsigned long long)n_pk, (unsigned long long)args.length
                )};
            }
            Resolution r{.id = candidates[0], .aggregate = Aggregate::None, .parameters = {}, .return_type = type::create_basic(type::Basic::bigint), .name = "token"_as};
            for (U64 i = 0; i < n_pk; i++) {
                push_back(r.parameters, table->cols[table->partition_key_col_indices[i]].type);
            }
            return r;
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
                return Unexpected{fmt(
                    "Invalid number of arguments in call to function system.%s: %llu required but %llu provided",
                    first.name.c_str, (unsigned long long)first.arity, (unsigned long long)args.length
                )};
            }
            return Unexpected{"Invalid number of arguments for function system."_as + first.name};
        }
        if (!exact && weak.length != 1) {
            AutoString8 signatures{};
            for (U32 id : weak.length > 0 ? weak : candidates) {
                signatures = signatures + (signatures.length > 0 ? ", " : "") + signature_text(all[id]);
            }
            if (weak.length > 1) {
                return Unexpected{"Ambiguous call to function system."_as + first.name + " (can be matched by following signatures: " + signatures + "): use type casts to disambiguate"};
            }
            if (candidates.length == 1) {
                for (U64 i = 0; i < args.length; i++) {
                    if (match_argument(args[i], first.params[i]) == Match::None) {
                        AutoString8 given = "a constant"_as;
                        if (args[i].text.length > 0) {
                            given = args[i].text;
                        } else if (args[i].type) {
                            given = to_str(*args[i].type);
                        }
                        return Unexpected{"Type error: "_as + given + " cannot be passed as argument " + to_str(S64(i)) + " of function system." + first.name + " of type " + to_str(*first.params[i])};
                    }
                }
            }
            return Unexpected{"Invalid call to function system."_as + first.name + ", none of its type signatures match (known type signatures: " + signatures + ")"};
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
                    return Unexpected{"Cannot infer type of argument "_as + to_str(S64(i)) + " in call to function system." + fn.name};
                }
                push_back(r.parameters, type::create_basic(*preferred));
            }
        }
        r.return_type = fn.returns == Returns::FirstArgument ? r.parameters[0] : type::create_basic(fn.return_type);
        return r;
    }

    bool value_compatible(const type::Type& receiver, const type::Type& value) {
        if (receiver == value) {
            return true;
        }
        Optional<type::Basic> r = type::as_basic(receiver);
        Optional<type::Basic> v = type::as_basic(value);
        if (!r || !v) {
            return r && *r == type::Basic::blob;
        }
        switch (*r) {
            case type::Basic::blob:
                return true;
            case type::Basic::text:
            case type::Basic::varchar:
                return type::is_text(*v);
            case type::Basic::bigint:
            case type::Basic::timestamp:
                return *v == type::Basic::bigint || *v == type::Basic::timestamp;
            case type::Basic::varint:
                return type::is_integer(*v) || *v == type::Basic::varint || *v == type::Basic::timestamp;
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
                return ColumnValue{Null{}};
            }
        }
        return fn.impl(fn, args, ctx);
    }

    // ========================================================================
    // aggregates
    // ========================================================================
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
                type::Basic t = *type::as_basic(arg_type);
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
                type::Basic t   = *type::as_basic(return_type);
                bool        avg = kind == Aggregate::Avg && state.count > 0;
                if (type::is_integer(t) || t == type::Basic::varint) {
                    BigInt sum = type_matches_tag<Null>(state.value) ? BigInt{} : big_from_varint(get<VarInt>(state.value));
                    if (avg) {
                        U64 rem = 0;
                        sum     = big_divide(sum, state.count, rem);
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
                        Decimal{.scale = sum.scale, .unscaled = varint_from_big(big_divide_half_even(big_from_varint(sum.unscaled), state.count))}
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
