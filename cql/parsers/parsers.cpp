module;
#include <plexdb/support/tracy/tracy.hpp>
#include <stdlib.h>
#include <lexy/action/match.hpp>
#include <lexy/action/parse.hpp>
#include <lexy/callback.hpp>
#include <lexy/dsl.hpp>
#include <lexy/dsl/expression.hpp>
#include <lexy/error.hpp>
#include <lexy/input/string_input.hpp>
#include <lexy/input_location.hpp>

#include <plexdb/support/lexy/macros.h>

module cql.parsers;

import plexdb.base;
import plexdb.tagged_union;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import plexdb.support.lexy.error_callback;

import cql.language.recorded_text;
import cql.log;

namespace cql::parsers {
    namespace grammar {
        namespace dsl = lexy::dsl;

        // ====================================================================
        // sink helpers
        // ====================================================================
        template<typename T>
        struct _dyn_arr_sink {
            using return_type = DynamicArray<T>;
            DynamicArray<T> _arr;
            void            operator()(T&& val) {
                push_back(_arr, move(val));
            }
            return_type finish() && {
                return move(_arr);
            }
        };

        template<typename T>
        struct as_dyn_arr_t {
            constexpr auto sink() const {
                return _dyn_arr_sink<T>{};
            }
        };

        template<typename T>
        constexpr as_dyn_arr_t<T> as_dyn_arr{};

        struct _autostr8_sink {
            using return_type = AutoString8;
            AutoString8 _str;
            template<typename Reader>
            void operator()(const lexy::lexeme<Reader>& lexeme) {
                append(_str, lexeme.begin(), lexeme.end());
            }
            AutoString8 finish() && {
                return move(_str);
            }
        };

        struct as_autostr8_t {
            constexpr auto sink() const {
                return _autostr8_sink{};
            }
        };

        constexpr as_autostr8_t as_autostr8{};

        // ====================================================================
        // keywords
        // ====================================================================
        constexpr auto kw_create       = LEXY_LIT_CI("create");
        constexpr auto kw_alter        = LEXY_LIT_CI("alter");
        constexpr auto kw_drop         = LEXY_LIT_CI("drop");
        constexpr auto kw_truncate     = LEXY_LIT_CI("truncate");
        constexpr auto kw_keyspace     = LEXY_LIT_CI("keyspace");
        constexpr auto kw_table        = LEXY_LIT_CI("table");
        constexpr auto kw_columnfamily = LEXY_LIT_CI("columnfamily");
        constexpr auto kw_if           = LEXY_LIT_CI("if");
        constexpr auto kw_not          = LEXY_LIT_CI("not");
        constexpr auto kw_exists       = LEXY_LIT_CI("exists");
        constexpr auto kw_insert       = LEXY_LIT_CI("insert");
        constexpr auto kw_into         = LEXY_LIT_CI("into");
        constexpr auto kw_values       = LEXY_LIT_CI("values");
        constexpr auto kw_select       = LEXY_LIT_CI("select");
        constexpr auto kw_from         = LEXY_LIT_CI("from");
        constexpr auto kw_with         = LEXY_LIT_CI("with");
        constexpr auto kw_primary      = LEXY_LIT_CI("primary");
        constexpr auto kw_key          = LEXY_LIT_CI("key");
        constexpr auto kw_and          = LEXY_LIT_CI("and");
        constexpr auto kw_use          = LEXY_LIT_CI("use");
        constexpr auto kw_update       = LEXY_LIT_CI("update");
        constexpr auto kw_set          = LEXY_LIT_CI("set");
        constexpr auto kw_where        = LEXY_LIT_CI("where");
        constexpr auto kw_delete       = LEXY_LIT_CI("delete");
        constexpr auto kw_using        = LEXY_LIT_CI("using");
        constexpr auto kw_timestamp    = LEXY_LIT_CI("timestamp");
        constexpr auto kw_ttl          = LEXY_LIT_CI("ttl");
        constexpr auto kw_begin        = LEXY_LIT_CI("begin");
        constexpr auto kw_apply        = LEXY_LIT_CI("apply");
        constexpr auto kw_batch        = LEXY_LIT_CI("batch");
        constexpr auto kw_unlogged     = LEXY_LIT_CI("unlogged");
        constexpr auto kw_counter      = LEXY_LIT_CI("counter");
        constexpr auto kw_add          = LEXY_LIT_CI("add");
        constexpr auto kw_rename       = LEXY_LIT_CI("rename");
        constexpr auto kw_to           = LEXY_LIT_CI("to");
        constexpr auto kw_limit        = LEXY_LIT_CI("limit");
        constexpr auto kw_in           = LEXY_LIT_CI("in");
        constexpr auto kw_contains     = LEXY_LIT_CI("contains");
        constexpr auto kw_is           = LEXY_LIT_CI("is");
        constexpr auto kw_like         = LEXY_LIT_CI("like");
        constexpr auto kw_true         = LEXY_LIT_CI("true");
        constexpr auto kw_false        = LEXY_LIT_CI("false");
        constexpr auto kw_null         = LEXY_LIT_CI("null");
        constexpr auto kw_json         = LEXY_LIT_CI("json");
        constexpr auto kw_distinct     = LEXY_LIT_CI("distinct");
        constexpr auto kw_as           = LEXY_LIT_CI("as");
        constexpr auto kw_cast         = LEXY_LIT_CI("cast");
        constexpr auto kw_count        = LEXY_LIT_CI("count");
        constexpr auto kw_order        = LEXY_LIT_CI("order");
        constexpr auto kw_by           = LEXY_LIT_CI("by");
        constexpr auto kw_asc          = LEXY_LIT_CI("asc");
        constexpr auto kw_desc         = LEXY_LIT_CI("desc");
        constexpr auto kw_allow        = LEXY_LIT_CI("allow");
        constexpr auto kw_filtering    = LEXY_LIT_CI("filtering");
        constexpr auto kw_group        = LEXY_LIT_CI("group");
        constexpr auto kw_per          = LEXY_LIT_CI("per");
        constexpr auto kw_partition    = LEXY_LIT_CI("partition");
        constexpr auto kw_static       = LEXY_LIT_CI("static");
        constexpr auto kw_frozen       = LEXY_LIT_CI("frozen");
        constexpr auto kw_list         = LEXY_LIT_CI("list");
        constexpr auto kw_map          = LEXY_LIT_CI("map");
        constexpr auto kw_tuple        = LEXY_LIT_CI("tuple");
        constexpr auto kw_vector       = LEXY_LIT_CI("vector");
        constexpr auto kw_logged       = LEXY_LIT_CI("logged");
        constexpr auto kw_unset        = LEXY_LIT_CI("unset");
        constexpr auto kw_default      = LEXY_LIT_CI("default");
        constexpr auto kw_compact      = LEXY_LIT_CI("compact");
        constexpr auto kw_storage      = LEXY_LIT_CI("storage");
        constexpr auto kw_clustering   = LEXY_LIT_CI("clustering");
        constexpr auto kw_token        = LEXY_LIT_CI("token");
        constexpr auto kw_mask         = LEXY_LIT_CI("mask");
        constexpr auto kw_masked       = LEXY_LIT_CI("masked");
        constexpr auto kw_index        = LEXY_LIT_CI("index");
        constexpr auto kw_type         = LEXY_LIT_CI("type");
        constexpr auto kw_on           = LEXY_LIT_CI("on");
        constexpr auto kw_custom       = LEXY_LIT_CI("custom");
        constexpr auto kw_or           = LEXY_LIT_CI("or");
        constexpr auto kw_replace      = LEXY_LIT_CI("replace");
        constexpr auto kw_function     = LEXY_LIT_CI("function");
        constexpr auto kw_aggregate    = LEXY_LIT_CI("aggregate");
        constexpr auto kw_materialized = LEXY_LIT_CI("materialized");
        constexpr auto kw_view         = LEXY_LIT_CI("view");
        constexpr auto kw_ann          = LEXY_LIT_CI("ann");
        constexpr auto kw_of           = LEXY_LIT_CI("of");

        constexpr auto space_or_comment = [] {
            auto line  = (LEXY_LIT("--") | LEXY_LIT("//")) >> dsl::until(dsl::newline).or_eof();
            auto block = LEXY_LIT("/*") >> dsl::until(LEXY_LIT("*/"));
            return dsl::ascii::space | dsl::ascii::newline | line | block;
        }();

        struct ws {
            static constexpr auto rule  = dsl::whitespace(space_or_comment);
            static constexpr auto value = lexy::noop;
        };

        // ====================================================================
        // identifiers
        // ====================================================================
        // Cassandra's reserved keywords (reserved_keywords.txt): never an unquoted identifier
        struct reserved_keyword {
            static constexpr auto rule  = (LEXY_LIT_CI("columnfamily") | LEXY_LIT_CI("materialized") | LEXY_LIT_CI("norecursive") | LEXY_LIT_CI("authorize") | LEXY_LIT_CI("describe") | LEXY_LIT_CI("infinity") | LEXY_LIT_CI("keyspace") | LEXY_LIT_CI("truncate") | LEXY_LIT_CI("unlogged") | LEXY_LIT_CI("entries") | LEXY_LIT_CI("execute") | LEXY_LIT_CI("primary") | LEXY_LIT_CI("create") | LEXY_LIT_CI("delete") | LEXY_LIT_CI("insert") | LEXY_LIT_CI("modify") | LEXY_LIT_CI("rename") | LEXY_LIT_CI("revoke") | LEXY_LIT_CI("schema") | LEXY_LIT_CI("select") | LEXY_LIT_CI("update") | LEXY_LIT_CI("allow") | LEXY_LIT_CI("alter") | LEXY_LIT_CI("apply") | LEXY_LIT_CI("batch") | LEXY_LIT_CI("begin") | LEXY_LIT_CI("grant") | LEXY_LIT_CI("index") | LEXY_LIT_CI("limit") | LEXY_LIT_CI("order") | LEXY_LIT_CI("table") | LEXY_LIT_CI("token") | LEXY_LIT_CI("using") | LEXY_LIT_CI("where") | LEXY_LIT_CI("desc") | LEXY_LIT_CI("drop") | LEXY_LIT_CI("from") | LEXY_LIT_CI("full") | LEXY_LIT_CI("into") | LEXY_LIT_CI("null") | LEXY_LIT_CI("view") | LEXY_LIT_CI("with") | LEXY_LIT_CI("add") | LEXY_LIT_CI("and") | LEXY_LIT_CI("asc") | LEXY_LIT_CI("nan") | LEXY_LIT_CI("not") | LEXY_LIT_CI("set") | LEXY_LIT_CI("use") | LEXY_LIT_CI("by") | LEXY_LIT_CI("if") | LEXY_LIT_CI("in") | LEXY_LIT_CI("is") | LEXY_LIT_CI("of") | LEXY_LIT_CI("on") | LEXY_LIT_CI("or") | LEXY_LIT_CI("to")) + dsl::peek_not(dsl::ascii::alpha_digit_underscore);
            static constexpr auto value = lexy::noop;
        };

        // an unquoted name that may be a reserved keyword, where the grammar allows one
        struct any_unquoted_identifier {
            static constexpr auto rule  = dsl::identifier(dsl::ascii::alpha_underscore, dsl::ascii::alpha_digit_underscore);
            static constexpr auto value = lexy::callback<AutoString8>(
                [](auto lex) -> AutoString8 {
                    AutoString8 result{static_cast<U64>(lex.size())};
                    os::memory_copy(result.c_str, lex.begin(), lex.size());
                    to_lowercase_inplace(result);
                    return move(result);
                }
            );
        };

        struct unquoted_identifier {
            static constexpr auto rule  = dsl::peek_not(dsl::p<reserved_keyword>) >> dsl::identifier(dsl::ascii::alpha_underscore, dsl::ascii::alpha_digit_underscore);
            static constexpr auto value = lexy::callback<AutoString8>(
                [](auto lex) -> AutoString8 {
                    AutoString8 result{static_cast<U64>(lex.size())};
                    os::memory_copy(result.c_str, lex.begin(), lex.size());
                    to_lowercase_inplace(result);
                    return move(result);
                }
            );
        };

        struct quoted_identifier {
            static constexpr auto rule = [] {
                // @note a doubled quote is an escaped one, so only a quote not followed by
                // another closes the identifier
                auto escaped_quote = dsl::escape(LEXY_LIT("\"")).capture(dsl::lit_c<'"'>);
                auto close         = dsl::not_followed_by(LEXY_LIT("\""), dsl::lit_c<'"'>);
                // @note a quoted name has at least one character
                auto non_empty = dsl::peek(dsl::lit_c<'"'> + dsl::peek_not(dsl::lit_c<'"'>)) | dsl::peek(LEXY_LIT("\"\"\""));
                return non_empty >> dsl::delimited(LEXY_LIT("\""), close)(dsl::code_point - dsl::ascii::control, escaped_quote);
            }();
            static constexpr auto value = as_autostr8;
        };

        struct identifier {
            static constexpr auto rule  = dsl::p<quoted_identifier> | dsl::p<unquoted_identifier>;
            static constexpr auto value = lexy::forward<AutoString8>;
        };

        // a function's name: an identifier, or TOKEN, which is reserved but names a function
        struct function_name_part {
            static constexpr auto rule = [] {
                auto token_name = dsl::peek(LEXY_LIT_CI("token") + dsl::peek_not(dsl::ascii::alpha_digit_underscore)) >> dsl::p<any_unquoted_identifier>;
                return token_name | dsl::p<quoted_identifier> | dsl::p<unquoted_identifier>;
            }();
            static constexpr auto value = lexy::forward<AutoString8>;
        };
        // `name` or `keyspace.name`
        struct function_name {
            static constexpr auto rule  = dsl::p<function_name_part> + dsl::opt(dsl::lit_c<'.'> >> dsl::p<function_name_part>);
            static constexpr auto value = lexy::callback<AutoString8>(
                [](AutoString8&& name, lexy::nullopt) -> AutoString8 { return move(name); },
                [](AutoString8&& keyspace, AutoString8&& name) -> AutoString8 { return move(keyspace) + "." + name; }
            );
        };

        // ====================================================================
        // literals
        // ====================================================================
        struct string_literal {
            static constexpr auto rule = [] {
                auto not_quote = -dsl::lit_c<'\''>;
                auto content   = LEXY_LIT("''") | not_quote;
                return dsl::capture(dsl::token(dsl::lit_c<'\''> + dsl::while_(content) + dsl::lit_c<'\''>));
            }();

            static constexpr auto value = lexy::callback<AutoString8>(
                [](auto lex) -> AutoString8 {
                    auto src = lex.begin() + 1; // skip opening '
                    auto end = lex.end() - 1;   // skip closing '

                    AutoString8 result{static_cast<U64>(end - src)};
                    U64         wi = 0;
                    for (; src != end; ++src) {
                        result.c_str[wi++] = *src;
                        if (*src == '\'' && src + 1 != end && *(src + 1) == '\'') {
                            ++src; // skip escaped quote
                        }
                    }
                    result.length    = wi;
                    result.c_str[wi] = '\0';
                    return result;
                }
            );
        };

        struct dollar_string_literal {
            static constexpr auto rule  = dsl::delimited(LEXY_LIT("$$"))(dsl::code_point);
            static constexpr auto value = as_autostr8;
        };

        struct integer_literal {
            static constexpr auto rule = [] {
                auto plus_minus = dsl::lit_c<'-'> / dsl::lit_c<'+'>;
                return dsl::peek(plus_minus / dsl::digit<>) >> dsl::capture(dsl::token(dsl::opt(plus_minus) + dsl::digits<>));
            }();
            // @note parse via U64 to represent INT64_MIN's magnitude (2^63) without overflow.
            static constexpr auto value = lexy::callback<S64>(
                [](auto lex) -> S64 {
                    auto it  = lex.begin();
                    auto end = lex.end();
                    bool neg = false;
                    if (it != end && (*it == '-' || *it == '+')) {
                        neg = (*it == '-');
                        ++it;
                    }
                    U64 val = 0;
                    for (; it != end; ++it) {
                        val = val * 10 + static_cast<U64>(*it - '0');
                    }
                    if (neg) {
                        if (val == 0x8000000000000000ULL) {
                            return static_cast<S64>(0x8000000000000000ULL);
                        }
                        return -static_cast<S64>(val);
                    }
                    return static_cast<S64>(val);
                }
            );
        };

        // Cassandra has no dedicated varint/decimal literal syntax — both reuse the generic
        // integer constant (cassandra.apache.org/doc/4.1/cassandra/cql/types.html), and varint
        // literals must support arbitrary precision (Cassandra's own grammar does). Unlike
        // integer_literal above, this accumulates the digit lexeme into a big-endian magnitude
        // first so it never silently wraps — but it still produces a plain S64 Literal whenever
        // the value fits one (the overwhelming majority: LIMIT/TTL/TIMESTAMP, WHERE comparisons
        // against int/bigint columns, etc. all pattern-match Literal's S64 alternative directly
        // and know nothing about VarInt). Only a literal that doesn't fit in 64 bits produces
        // Literal{VarInt} — which only varint/decimal columns can currently consume (see
        // resolve_literal_scalar); assigning one to an int-family column still fails today,
        // same as before this literal became precision-preserving.
        struct exact_integer_literal {
            static constexpr auto rule = [] {
                auto plus_minus = dsl::lit_c<'-'> / dsl::lit_c<'+'>;
                return dsl::peek(plus_minus / dsl::digit<>) >> dsl::capture(dsl::token(dsl::opt(plus_minus) + dsl::digits<>));
            }();
            static constexpr auto value = lexy::callback<Literal>(
                [](auto lex) -> Literal {
                    auto it  = lex.begin();
                    auto end = lex.end();
                    bool neg = false;
                    if (it != end && (*it == '-' || *it == '+')) {
                        neg = (*it == '-');
                        ++it;
                    }
                    DynamicArray<U8> digits;
                    for (; it != end; ++it) {
                        U32 carry = U32(*it - '0');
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
                    }
                    U64 start = 0;
                    while (start < digits.length && digits.ptr[start] == 0) {
                        start++;
                    }
                    U64 mag_len = digits.length - start;

                    // Fits in S64 iff <=7 bytes (<=56 bits), or exactly 8 bytes with the sign-
                    // appropriate top-bit condition (2^63-1 max positive magnitude, 2^63 max
                    // negative magnitude — matches integer_literal's own S64::min handling above).
                    bool fits_s64 = mag_len <= 7;
                    if (!fits_s64 && mag_len == 8) {
                        if (digits.ptr[start] < 0x80) {
                            fits_s64 = true;
                        } else if (neg && digits.ptr[start] == 0x80) {
                            fits_s64 = true;
                            for (U64 i = 1; i < 8; i++) {
                                if (digits.ptr[start + i] != 0) {
                                    fits_s64 = false;
                                    break;
                                }
                            }
                        }
                    }
                    if (fits_s64) {
                        U64 mag = 0;
                        for (U64 i = 0; i < mag_len; i++) {
                            mag = (mag << 8) | U64(digits.ptr[start + i]);
                        }
                        S64 v = neg ? S64(0ull - mag) : S64(mag);
                        return Literal{.value = v};
                    }

                    VarInt result{};
                    result.negative = neg;
                    resize(result.magnitude, mag_len);
                    if (mag_len > 0) {
                        os::memory_copy(result.magnitude.ptr, digits.ptr + start, mag_len);
                    }
                    return Literal{.value = move(result)};
                }
            );
        };

        // Cassandra's FLOAT token: INTEGER EXPONENT | INTEGER '.' DIGIT* EXPONENT?
        struct float_literal {
            static constexpr auto rule = [] {
                auto sign           = dsl::opt(dsl::lit_c<'-'> / dsl::lit_c<'+'>);
                auto exponent       = (dsl::lit_c<'e'> / dsl::lit_c<'E'>)+dsl::opt(dsl::lit_c<'-'> / dsl::lit_c<'+'>) + dsl::digits<>;
                auto has_dot_or_exp = dsl::peek(sign + dsl::digits<> + ((dsl::lit_c<'.'> >> dsl::peek_not(dsl::lit_c<'.'>)) | dsl::lit_c<'e'> | dsl::lit_c<'E'>));
                auto fraction       = dsl::lit_c<'.'> >> dsl::while_(dsl::digit<>);
                auto exp_opt        = dsl::opt(dsl::peek(dsl::lit_c<'e'> / dsl::lit_c<'E'>) >> exponent);
                return has_dot_or_exp >> dsl::capture(dsl::token(sign + dsl::digits<> + dsl::opt(fraction) + exp_opt));
            }();
            static constexpr auto value = lexy::callback<Literal>(
                [](auto lex) -> Literal {
                    String8 digits(lex.begin(), U64(lex.size()));
                    return {.value = f64_from_str(digits), .digits = AutoString8(digits)};
                }
            );
        };

        // NaN and Infinity, optionally negated; keywords, so a following identifier character
        // makes them an identifier instead
        struct special_float_literal {
            static constexpr auto rule = [] {
                auto word = dsl::token((LEXY_LIT_CI("nan") | LEXY_LIT_CI("infinity")) + dsl::peek_not(dsl::ascii::alpha_digit_underscore));
                auto head = dsl::peek(dsl::opt(dsl::lit_c<'-'>) + word);
                return head >> dsl::capture(dsl::token(dsl::opt(dsl::lit_c<'-'>) + (LEXY_LIT_CI("nan") | LEXY_LIT_CI("infinity"))));
            }();
            static constexpr auto value = lexy::callback<F64>(
                [](auto lex) -> F64 {
                    auto it  = lex.begin();
                    bool neg = *it == '-';
                    it += neg ? 1 : 0;
                    bool nan = *it == 'n' || *it == 'N';
                    F64  v   = nan ? __builtin_nan("") : __builtin_inf();
                    return neg && !nan ? -v : v;
                }
            );
        };

        // a blob constant: 0x followed by an even or odd number of hex digits (odd is invalid)
        struct hex_literal {
            static constexpr auto rule = [] {
                auto head = dsl::peek(dsl::lit_c<'0'> + (dsl::lit_c<'x'> / dsl::lit_c<'X'>));
                return head >> dsl::lit_c<'0'> + (dsl::lit_c<'x'> / dsl::lit_c<'X'>)+dsl::capture(dsl::token(dsl::while_(dsl::digit<dsl::hex>) + dsl::peek_not(dsl::ascii::alpha_digit_underscore)));
            }();
            static constexpr auto value = lexy::callback<Literal>(
                [](auto lex) -> Literal {
                    auto hex_val = [](char c) -> U8 {
                        if (c >= '0' && c <= '9') {
                            return U8(c - '0');
                        }
                        if (c >= 'a' && c <= 'f') {
                            return U8(c - 'a' + 10);
                        }
                        return U8(c - 'A' + 10);
                    };
                    U64 n = U64(lex.size());
                    if (n % 2 != 0) {
                        // @note an odd digit count is no blob; a string constant is never a blob either
                        return Literal{.value = "0x"_as + AutoString8(String8(lex.begin(), n))};
                    }
                    Blob b{};
                    resize(b.value, n / 2);
                    auto it = lex.begin();
                    for (U64 i = 0; i < n / 2; i++) {
                        b.value[i] = U8(hex_val(it[2 * i]) << 4 | hex_val(it[2 * i + 1]));
                    }
                    return Literal{.value = move(b)};
                }
            );
        };

        struct boolean_literal {
            struct true_ : lexy::transparent_production {
                static constexpr auto rule  = kw_true;
                static constexpr auto value = lexy::constant(true);
            };
            struct false_ : lexy::transparent_production {
                static constexpr auto rule  = kw_false;
                static constexpr auto value = lexy::constant(false);
            };
            static constexpr auto rule  = dsl::p<true_> | dsl::p<false_>;
            static constexpr auto value = lexy::forward<bool>;
        };

        struct null_literal {
            static constexpr auto rule  = kw_null;
            static constexpr auto value = lexy::constant(Null{});
        };

        struct uuid_literal {
            static constexpr auto rule = [] {
                auto is_uuid = dsl::peek(dsl::n_digits<8, dsl::hex> + dsl::lit_c<'-'>);
                auto sep     = dsl::lit_c<'-'>;
                return is_uuid >> dsl::capture(dsl::n_digits<8, dsl::hex>) + sep + dsl::capture(dsl::n_digits<4, dsl::hex>) + sep + dsl::capture(dsl::n_digits<4, dsl::hex>) + sep + dsl::capture(dsl::n_digits<4, dsl::hex>) + sep + dsl::capture(dsl::n_digits<12, dsl::hex>);
            }();
            static constexpr auto value = lexy::callback<UUID>(
                [](auto g8, auto g4a, auto g4b, auto g4c, auto g12) -> UUID {
                    UUID uuid{};
                    U64  byte_idx = 0;
                    bool high     = true;
                    auto hex_val  = [](char c) -> U8 {
                        if (c >= '0' && c <= '9') {
                            return static_cast<U8>(c - '0');
                        }
                        if (c >= 'a' && c <= 'f') {
                            return static_cast<U8>(c - 'a' + 10);
                        }
                        return static_cast<U8>(c - 'A' + 10);
                    };
                    auto process = [&](auto lexeme) {
                        for (char c : lexeme) {
                            if (high) {
                                uuid.value[byte_idx] = hex_val(c) << 4;
                                high                 = false;
                            } else {
                                uuid.value[byte_idx] |= hex_val(c);
                                byte_idx++;
                                high = true;
                            }
                        }
                    };
                    process(g8);
                    process(g4a);
                    process(g4b);
                    process(g4c);
                    process(g12);
                    return uuid;
                }
            );
        };

        // a duration's parts before they are checked against the ranges of its fields
        // from the largest to the smallest, the order a duration gives them in
        enum class DurationUnit : U8 {
            Year,
            Month,
            Week,
            Day,
            Hour,
            Minute,
            Second,
            Millisecond,
            Microsecond,
            Nanosecond,
        };

        struct DurationDelta {
            DurationUnit unit        = DurationUnit::Year;
            __int128     months      = 0;
            __int128     days        = 0;
            __int128     nanoseconds = 0;
        };

        struct duration_literal {
            struct unit_mo : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("mo");
                static constexpr auto value = lexy::constant(DurationUnit::Month);
            };
            struct unit_ms : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("ms");
                static constexpr auto value = lexy::constant(DurationUnit::Millisecond);
            };
            struct unit_us : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("us");
                static constexpr auto value = lexy::constant(DurationUnit::Microsecond);
            };
            // `µs`, spelled with the micro sign or the Greek mu
            struct unit_micro : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT("\xC2\xB5s") | LEXY_LIT("\xCE\xBCs");
                static constexpr auto value = lexy::constant(DurationUnit::Microsecond);
            };
            struct unit_ns : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("ns");
                static constexpr auto value = lexy::constant(DurationUnit::Nanosecond);
            };
            struct unit_y : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("y");
                static constexpr auto value = lexy::constant(DurationUnit::Year);
            };
            struct unit_w : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("w");
                static constexpr auto value = lexy::constant(DurationUnit::Week);
            };
            struct unit_d : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("d");
                static constexpr auto value = lexy::constant(DurationUnit::Day);
            };
            struct unit_h : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("h");
                static constexpr auto value = lexy::constant(DurationUnit::Hour);
            };
            struct unit_m : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("m");
                static constexpr auto value = lexy::constant(DurationUnit::Minute);
            };
            struct unit_s : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("s");
                static constexpr auto value = lexy::constant(DurationUnit::Second);
            };
            struct dur_unit {
                static constexpr auto rule  = dsl::p<unit_mo> | dsl::p<unit_ms> | dsl::p<unit_us> | dsl::p<unit_micro> | dsl::p<unit_ns> | dsl::p<unit_y> | dsl::p<unit_w> | dsl::p<unit_d> | dsl::p<unit_h> | dsl::p<unit_m> | dsl::p<unit_s>;
                static constexpr auto value = lexy::forward<DurationUnit>;
            };
            struct dur_amount : lexy::transparent_production {
                static constexpr auto rule  = dsl::integer<S64>;
                static constexpr auto value = lexy::as_integer<S64>;
            };
            struct component {
                static constexpr auto rule  = dsl::p<dur_amount> + dsl::p<dur_unit>;
                static constexpr auto value = lexy::callback<DurationDelta>(
                    [](S64 n, DurationUnit unit) -> DurationDelta {
                        constexpr __int128 factors[] = {12, 1, 7, 1, 3'600'000'000'000LL, 60'000'000'000LL, 1'000'000'000LL, 1'000'000LL, 1'000LL, 1};
                        __int128           amount    = __int128(n) * factors[U8(unit)];
                        if (unit <= DurationUnit::Month) {
                            return DurationDelta{.unit = unit, .months = amount};
                        }
                        if (unit <= DurationUnit::Day) {
                            return DurationDelta{.unit = unit, .days = amount};
                        }
                        return DurationDelta{.unit = unit, .nanoseconds = amount};
                    }
                );
            };
            struct components {
                static constexpr auto rule  = dsl::list(dsl::peek(dsl::digit<>) >> dsl::p<component>);
                static constexpr auto value = as_dyn_arr<DurationDelta>;
            };

            // ISO 8601 `PnYnMnWnDTnHnMnS`: `M` is months before the `T` and minutes after it
            template<char C, DurationUnit U>
            struct iso_unit : lexy::transparent_production {
                static constexpr auto rule  = dsl::lit_c<C> | dsl::lit_c<C - 'a' + 'A'>;
                static constexpr auto value = lexy::constant(U);
            };
            struct iso_date_unit {
                static constexpr auto rule  = dsl::p<iso_unit<'y', DurationUnit::Year>> | dsl::p<iso_unit<'m', DurationUnit::Month>> | dsl::p<iso_unit<'w', DurationUnit::Week>> | dsl::p<iso_unit<'d', DurationUnit::Day>>;
                static constexpr auto value = lexy::forward<DurationUnit>;
            };
            struct iso_time_unit {
                static constexpr auto rule  = dsl::p<iso_unit<'h', DurationUnit::Hour>> | dsl::p<iso_unit<'m', DurationUnit::Minute>> | dsl::p<iso_unit<'s', DurationUnit::Second>>;
                static constexpr auto value = lexy::forward<DurationUnit>;
            };
            struct iso_date_component {
                static constexpr auto rule  = dsl::p<dur_amount> + dsl::p<iso_date_unit>;
                static constexpr auto value = component::value;
            };
            struct iso_time_component {
                static constexpr auto rule  = dsl::p<dur_amount> + dsl::p<iso_time_unit>;
                static constexpr auto value = component::value;
            };
            struct iso_date_list {
                static constexpr auto rule  = dsl::list(dsl::peek(dsl::digit<>) >> dsl::p<iso_date_component>);
                static constexpr auto value = as_dyn_arr<DurationDelta>;
            };
            struct iso_time_list {
                static constexpr auto rule  = dsl::list(dsl::peek(dsl::digit<>) >> dsl::p<iso_time_component>);
                static constexpr auto value = as_dyn_arr<DurationDelta>;
            };
            // ISO 8601 alternative format `PYYYY-MM-DDThh:mm:ss`
            struct iso_alternative {
                static constexpr auto rule = [] {
                    auto two = dsl::n_digits<2>;
                    return LEXY_LIT_CI("p") + dsl::capture(dsl::token(dsl::n_digits<4> + dsl::lit_c<'-'> + two + dsl::lit_c<'-'> + two + LEXY_LIT_CI("t") + two + dsl::lit_c<':'> + two + dsl::lit_c<':'> + two));
                }();
                static constexpr auto value = lexy::callback<DynamicArray<DurationDelta>>(
                    [](auto lex) -> DynamicArray<DurationDelta> {
                        const char* c      = lex.begin();
                        auto        number = [c](U64 at, U64 n) {
                            S64 v = 0;
                            for (U64 i = 0; i < n; i++) {
                                v = v * 10 + (c[at + i] - '0');
                            }
                            return v;
                        };
                        DynamicArray<DurationDelta> out;
                        push_back(out, DurationDelta{
                                           .months      = number(0, 4) * 12 + number(5, 2),
                                           .days        = number(8, 2),
                                           .nanoseconds = __int128(number(11, 2) * 3600 + number(14, 2) * 60 + number(17, 2)) * 1'000'000'000LL,
                                       });
                        return out;
                    }
                );
            };
            struct iso_components {
                static constexpr auto rule = [] {
                    auto with_date = dsl::peek(dsl::digit<>) >> dsl::p<iso_date_list> + dsl::opt(LEXY_LIT_CI("t") >> dsl::p<iso_time_list>);
                    auto time_only = LEXY_LIT_CI("t") >> dsl::p<iso_time_list>;
                    return LEXY_LIT_CI("p") + (with_date | time_only);
                }();
                static constexpr auto value = lexy::callback<DynamicArray<DurationDelta>>(
                    [](DynamicArray<DurationDelta>&& parts) { return move(parts); },
                    [](DynamicArray<DurationDelta>&& date, lexy::nullopt) { return move(date); },
                    [](DynamicArray<DurationDelta>&& date, DynamicArray<DurationDelta>&& time) {
                        for (U64 i = 0; i < time.length; i++) {
                            push_back(date, time[i]);
                        }
                        return move(date);
                    }
                );
            };

            static constexpr auto rule = [] {
                auto dur_start   = LEXY_LIT_CI("y") | LEXY_LIT_CI("m") | LEXY_LIT_CI("w") | LEXY_LIT_CI("d") | LEXY_LIT_CI("h") | LEXY_LIT_CI("s") | LEXY_LIT_CI("u") | LEXY_LIT_CI("n") | LEXY_LIT("\xC2\xB5") | LEXY_LIT("\xCE\xBC");
                auto is_duration = dsl::peek(dsl::while_one(dsl::digit<>) + dur_start);
                auto is_iso      = dsl::peek(LEXY_LIT_CI("p") + dsl::opt(LEXY_LIT_CI("t")) + dsl::digit<>);
                auto is_iso_alt  = dsl::peek(LEXY_LIT_CI("p") + dsl::n_digits<4> + dsl::lit_c<'-'>);
                return (is_duration >> dsl::p<components>) | (is_iso_alt >> dsl::p<iso_alternative>) | (is_iso >> dsl::p<iso_components>);
            }();
            static constexpr auto value = lexy::callback<Literal>(
                [](DynamicArray<DurationDelta>&& deltas) -> Literal {
                    DurationDelta total{};
                    for (U64 i = 0; i < deltas.length; i++) {
                        if (i > 0 && deltas[i].unit <= deltas[i - 1].unit) {
                            return Literal{.value = Duration{}, .invalid = "Invalid duration. Each unit may be given once, from the largest to the smallest"};
                        }
                        total.months += deltas[i].months;
                        total.days += deltas[i].days;
                        total.nanoseconds += deltas[i].nanoseconds;
                    }
                    if (total.months > MAX_S32) {
                        return Literal{.value = Duration{}, .invalid = "Invalid duration. The total number of months must be less or equal to 2147483647"};
                    }
                    if (total.days > MAX_S32) {
                        return Literal{.value = Duration{}, .invalid = "Invalid duration. The total number of days must be less or equal to 2147483647"};
                    }
                    if (total.nanoseconds > MAX_S64) {
                        return Literal{.value = Duration{}, .invalid = "Invalid duration. The total number of nanoseconds must be less or equal to 9223372036854775807"};
                    }
                    return Literal{
                        .value = Duration{.months = S32(total.months), .days = S32(total.days), .nanoseconds = S64(total.nanoseconds)}
                    };
                }
            );
        };

        struct constant_value {
            static constexpr auto rule = [] {
                auto str      = dsl::p<string_literal>;
                auto dollar   = dsl::p<dollar_string_literal>;
                auto boolean  = dsl::p<boolean_literal>;
                auto null     = dsl::p<null_literal>;
                auto uuid     = dsl::p<uuid_literal>;
                auto special  = dsl::p<special_float_literal>;
                auto hex      = dsl::p<hex_literal>;
                auto flt      = dsl::p<float_literal>;
                auto duration = dsl::p<duration_literal>;
                auto integer  = dsl::p<exact_integer_literal>;
                return str | dollar | boolean | null | special | hex | uuid | flt | duration | integer;
            }();
            static constexpr auto value = lexy::callback<Literal>(
                [](AutoString8&& s) -> Literal { return {.value = move(s)}; },
                [](bool b) -> Literal { return {.value = b}; },
                [](Null n) -> Literal { return {.value = n}; },
                [](F64 f) -> Literal { return {.value = f}; },
                [](Literal&& i) -> Literal { return move(i); },
                [](UUID&& u) -> Literal { return {.value = move(u)}; }
            );
        };

        // ====================================================================
        // data types
        // ====================================================================
        struct basic_type {
            struct t_ascii : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("ascii");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::ascii); });
            };
            struct t_bigint : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("bigint");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::bigint); });
            };
            struct t_blob : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("blob");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::blob); });
            };
            struct t_boolean : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("boolean");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::boolean); });
            };
            struct t_counter : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("counter");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::counter); });
            };
            struct t_date : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("date");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::date); });
            };
            struct t_decimal : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("decimal");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::decimal); });
            };
            struct t_double : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("double");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::double_); });
            };
            struct t_duration : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("duration");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::duration); });
            };
            struct t_float : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("float");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::float_); });
            };
            struct t_inet : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("inet");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::inet); });
            };
            struct t_int : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("int");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::int_); });
            };
            struct t_smallint : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("smallint");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::smallint); });
            };
            struct t_text : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("text");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::text); });
            };
            struct t_time : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("time");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::time); });
            };
            struct t_timestamp : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("timestamp");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::timestamp); });
            };
            struct t_timeuuid : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("timeuuid");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::timeuuid); });
            };
            struct t_tinyint : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("tinyint");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::tinyint); });
            };
            struct t_uuid : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("uuid");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::uuid); });
            };
            struct t_varchar : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("varchar");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::varchar); });
            };
            struct t_varint : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT_CI("varint");
                static constexpr auto value = lexy::callback<type::ast::Type>([] { return type::ast::create_basic(type::Basic::varint); });
            };

            // @note order matters: longer prefixes first (timestamp before time, smallint before set, etc.)
            static constexpr auto rule  = dsl::p<t_timestamp> | dsl::p<t_timeuuid> | dsl::p<t_tinyint> | dsl::p<t_text> | dsl::p<t_time> | dsl::p<t_ascii> | dsl::p<t_bigint> | dsl::p<t_blob> | dsl::p<t_boolean> | dsl::p<t_counter> | dsl::p<t_date> | dsl::p<t_decimal> | dsl::p<t_double> | dsl::p<t_duration> | dsl::p<t_float> | dsl::p<t_inet> | dsl::p<t_int> | dsl::p<t_smallint> | dsl::p<t_uuid> | dsl::p<t_varchar> | dsl::p<t_varint>;
            static constexpr auto value = lexy::forward<type::ast::Type>;
        };

        struct collection_type;

        // @note CQL allows `[keyspace '.'] identifier` as a column type when the identifier
        // names a user-defined type. The parser cannot tell at parse time whether the
        // identifier resolves to a UDT, so we emit an `ast::UdtRef` carrying just the
        // [keyspace.]name text; the engine resolves against schema storage before binding.
        struct udt_ref_type {
            static constexpr auto rule = [] {
                return dsl::p<identifier> + dsl::opt(dsl::lit_c<'.'> >> dsl::p<identifier>);
            }();
            static constexpr auto value = lexy::callback<type::ast::Type>(
                [](AutoString8&& a, AutoString8&& b) -> type::ast::Type {
                    return type::ast::create_udt_ref(move(a), move(b));
                },
                [](AutoString8&& a, lexy::nullopt) -> type::ast::Type {
                    return type::ast::create_udt_ref(AutoString8{}, move(a));
                }
            );
        };

        // @note a native type in frozen<> parses as a user type name, which resolution rejects
        struct frozen_type {
            static constexpr auto rule  = kw_frozen >> dsl::p<ws> + dsl::lit_c<'<'> + dsl::p<ws> + (dsl::peek(kw_list) >> dsl::recurse<collection_type> | dsl::peek(kw_set) >> dsl::recurse<collection_type> | dsl::peek(kw_map) >> dsl::recurse<collection_type> | dsl::peek(kw_tuple) >> dsl::recurse<collection_type> | dsl::peek(kw_vector) >> dsl::recurse<collection_type> | dsl::else_ >> dsl::p<udt_ref_type>)+dsl::p<ws> + dsl::lit_c<'>'>;
            static constexpr auto value = lexy::callback<type::ast::Type>(
                [](type::ast::Type fwd) {
                    visit(fwd.value, [](auto& v) {
                        using T = RemoveRef<decltype(v)>;
                        if constexpr (!SameAs<T, type::Basic>) {
                            v.frozen = true;
                        }
                    });
                    return fwd;
                }
            );
        };

        struct collection_type {
            struct element_type {
                static constexpr auto rule  = dsl::p<frozen_type> | dsl::p<basic_type> | dsl::peek(kw_list) >> dsl::recurse<collection_type> | dsl::peek(kw_set) >> dsl::recurse<collection_type> | dsl::peek(kw_map) >> dsl::recurse<collection_type> | dsl::peek(kw_tuple) >> dsl::recurse<collection_type> | dsl::peek(kw_vector) >> dsl::recurse<collection_type> | dsl::else_ >> dsl::p<udt_ref_type>;
                static constexpr auto value = lexy::forward<type::ast::Type>;
            };
            struct list_type {
                static constexpr auto rule  = kw_list >> dsl::p<ws> + dsl::lit_c<'<'> + dsl::p<ws> + dsl::p<element_type> + dsl::p<ws> + dsl::lit_c<'>'>;
                static constexpr auto value = lexy::callback<type::ast::Type>(
                    [](type::ast::Type el) { return type::ast::create_list(move(el)); }
                );
            };
            struct set_type {
                static constexpr auto rule  = kw_set >> dsl::p<ws> + dsl::lit_c<'<'> + dsl::p<ws> + dsl::p<element_type> + dsl::p<ws> + dsl::lit_c<'>'>;
                static constexpr auto value = lexy::callback<type::ast::Type>(
                    [](type::ast::Type key) { return type::ast::create_set(move(key)); }
                );
            };
            struct map_type {
                static constexpr auto rule  = kw_map >> dsl::p<ws> + dsl::lit_c<'<'> + dsl::p<ws> + dsl::p<element_type> + dsl::p<ws> + dsl::lit_c<','> + dsl::p<ws> + dsl::p<element_type> + dsl::p<ws> + dsl::lit_c<'>'>;
                static constexpr auto value = lexy::callback<type::ast::Type>(
                    [](type::ast::Type key, type::ast::Type val) { return type::ast::create_map(move(key), move(val)); }
                );
            };
            struct tuple_type {
                struct element_list {
                    static constexpr auto rule  = dsl::list(dsl::p<element_type> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
                    static constexpr auto value = as_dyn_arr<type::ast::Type>;
                };
                static constexpr auto rule  = kw_tuple >> dsl::p<ws> + dsl::lit_c<'<'> + dsl::p<ws> + dsl::p<element_list> + dsl::lit_c<'>'>;
                static constexpr auto value = lexy::callback<type::ast::Type>(
                    [](DynamicArray<type::ast::Type>&& elements) { return type::ast::create_tuple(move(elements)); }
                );
            };
            struct vector_type {
                static constexpr auto rule  = kw_vector >> dsl::p<ws> + dsl::lit_c<'<'> + dsl::p<ws> + dsl::p<element_type> + dsl::p<ws> + dsl::lit_c<','> + dsl::p<ws> + dsl::integer<U64> + dsl::p<ws> + dsl::lit_c<'>'>;
                static constexpr auto value = lexy::callback<type::ast::Type>(
                    [](type::ast::Type el, U64 count) { return type::ast::create_vector(move(el), count); }
                );
            };
            static constexpr auto rule  = dsl::p<list_type> | dsl::p<set_type> | dsl::p<map_type> | dsl::p<tuple_type> | dsl::p<vector_type>;
            static constexpr auto value = lexy::forward<type::ast::Type>;
        };

        struct data_type {
            static constexpr auto rule  = dsl::p<frozen_type> | dsl::p<collection_type> | dsl::p<basic_type> | dsl::else_ >> dsl::p<udt_ref_type>;
            static constexpr auto value = lexy::forward<type::ast::Type>;
        };

        // a constant alone, as a JSON scalar spells one
        struct standalone_constant {
            static constexpr auto rule  = dsl::p<ws> + dsl::p<constant_value> + dsl::p<ws> + dsl::eof;
            static constexpr auto value = lexy::forward<Literal>;
        };

        // A type alone, as system_schema stores it
        struct standalone_type {
            static constexpr auto rule  = dsl::p<ws> + dsl::p<data_type> + dsl::p<ws> + dsl::eof;
            static constexpr auto value = lexy::forward<type::ast::Type>;
        };

        // ====================================================================
        // names
        // ====================================================================
        struct table_name {
            static constexpr auto rule = [] {
                return dsl::p<identifier> + dsl::opt(dsl::lit_c<'.'> >> dsl::p<identifier>);
            }();
            static constexpr auto value = lexy::callback<TableName>(
                [](AutoString8&& a, AutoString8&& b) -> TableName { return {.keyspace_name = move(a), .table_name = move(b)}; },
                [](AutoString8&& a, lexy::nullopt) -> TableName { return {.keyspace_name = {}, .table_name = move(a)}; }
            );
        };

        struct column_name {
            static constexpr auto rule  = dsl::p<identifier>;
            static constexpr auto value = lexy::callback<ColumnName>(
                [](AutoString8&& name) -> ColumnName { return {.identifier = move(name)}; }
            );
        };

        // ====================================================================
        // terms
        // ====================================================================
        struct term_expr; // forward declare for recursion

        struct bind_marker {
            static constexpr auto rule = [] {
                auto anonymous = dsl::lit_c<'?'>;
                auto named     = dsl::lit_c<':'> >> dsl::p<identifier>;
                return anonymous | named;
            }();
            static constexpr auto value = lexy::callback<Term>(
                []() -> Term { return Term{.value = BindMarker{}}; },
                [](AutoString8&& name) -> Term { return Term{.value = BindMarker{.identifier = move(name)}}; }
            );
        };

        struct term_args_list {
            static constexpr auto rule  = dsl::list(dsl::recurse<term_expr> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<Term>;
        };

        struct function_call_term {
            static constexpr auto rule = [] {
                auto args    = dsl::opt(dsl::peek_not(dsl::lit_c<')'>) >> dsl::p<term_args_list>);
                auto fn_head = dsl::peek(dsl::p<function_name> + dsl::p<ws> + dsl::lit_c<'('>);
                return fn_head >> dsl::p<function_name> + dsl::p<ws> + dsl::lit_c<'('> + dsl::p<ws> + args + dsl::p<ws> + dsl::lit_c<')'>;
            }();
            static constexpr auto value = lexy::callback<Term>(
                [](AutoString8&& name, lexy::nullopt) -> Term {
                    return Term{
                        .value = FunctionCall{.identifier = move(name), .arguments = {}}
                    };
                },
                [](AutoString8&& name, DynamicArray<Term>&& args) -> Term {
                    return Term{
                        .value = FunctionCall{.identifier = move(name), .arguments = move(args)}
                    };
                }
            );
        };

        struct list_literal {
            static constexpr auto rule = [] {
                auto elems = dsl::opt(dsl::peek_not(dsl::lit_c<']'>) >> dsl::p<term_args_list>);
                return dsl::lit_c<'['> >> dsl::p<ws> + elems + dsl::p<ws> + dsl::lit_c<']'>;
            }();
            static constexpr auto value = lexy::callback<Term>(
                [](lexy::nullopt) -> Term { return Term{.value = ListOrVectorLiteral{}}; },
                [](DynamicArray<Term>&& elems) -> Term { return Term{.value = ListOrVectorLiteral{.elements = move(elems)}}; }
            );
        };

        struct map_entry {
            static constexpr auto rule  = dsl::recurse<term_expr> + dsl::p<ws> + dsl::lit_c<':'> + dsl::p<ws> + dsl::recurse<term_expr>;
            static constexpr auto value = lexy::callback<Pair<Term, Term>>(
                [](Term&& k, Term&& v) -> Pair<Term, Term> { return {move(k), move(v)}; }
            );
        };

        struct map_literal_inner {
            static constexpr auto rule  = dsl::list(dsl::p<map_entry> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<Pair<Term, Term>>;
        };

        struct set_literal_inner {
            static constexpr auto rule  = dsl::list(dsl::recurse<term_expr> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<Term>;
        };

        struct udt_entry {
            static constexpr auto rule  = dsl::p<identifier> + dsl::p<ws> + dsl::lit_c<':'> + dsl::p<ws> + dsl::recurse<term_expr>;
            static constexpr auto value = lexy::callback<Pair<AutoString8, Term>>(
                [](AutoString8&& k, Term&& v) -> Pair<AutoString8, Term> { return {move(k), move(v)}; }
            );
        };
        struct udt_literal_inner {
            static constexpr auto rule  = dsl::list(dsl::p<udt_entry> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<Pair<AutoString8, Term>>;
        };
        struct map_literal_tail {
            static constexpr auto rule  = dsl::lit_c<':'> >> dsl::p<ws> + dsl::recurse<term_expr> + dsl::p<ws> + dsl::opt(dsl::lit_c<','> >> dsl::p<ws> + dsl::p<map_literal_inner>);
            static constexpr auto value = lexy::callback<Pair<Term, Optional<DynamicArray<Pair<Term, Term>>>>>(
                [](Term&& v, lexy::nullopt) -> Pair<Term, Optional<DynamicArray<Pair<Term, Term>>>> { return {move(v), {}}; },
                [](Term&& v, DynamicArray<Pair<Term, Term>>&& rest) -> Pair<Term, Optional<DynamicArray<Pair<Term, Term>>>> { return {move(v), move(rest)}; }
            );
        };

        struct set_literal_tail {
            static constexpr auto rule  = dsl::opt(dsl::lit_c<','> >> dsl::p<ws> + dsl::p<set_literal_inner>);
            static constexpr auto value = lexy::callback<DynamicArray<Term>>(
                [](lexy::nullopt) -> DynamicArray<Term> { return {}; },
                [](DynamicArray<Term>&& rest) -> DynamicArray<Term> { return move(rest); }
            );
        };

        // a map or set literal, told apart by whether a ':' follows its first element
        struct map_or_set_literal_inner {
            static constexpr auto rule  = dsl::recurse<term_expr> + dsl::p<ws> + (dsl::p<map_literal_tail> | dsl::else_ >> dsl::p<set_literal_tail>);
            static constexpr auto value = lexy::callback<Term>(
                [](Term&& key, Pair<Term, Optional<DynamicArray<Pair<Term, Term>>>>&& tail) -> Term {
                    DynamicArray<Pair<Term, Term>> entries;
                    push_back(entries, Pair<Term, Term>{move(key), move(tail.first)});
                    if (tail.second.has_value()) {
                        for (auto& e : *tail.second) {
                            push_back(entries, move(e));
                        }
                    }
                    return Term{.value = MapLiteral{.key_values = move(entries)}};
                },
                [](Term&& first, DynamicArray<Term>&& rest) -> Term {
                    DynamicArray<Term> elements;
                    push_back(elements, move(first));
                    for (auto& e : rest) {
                        push_back(elements, move(e));
                    }
                    return Term{.value = SetLiteral{.keys = move(elements)}};
                }
            );
        };

        struct curly_literal {
            static constexpr auto rule = [] {
                // @note `{true: x}` is a map: a key that reads as a constant is one
                auto boolean = (kw_true | kw_false) + dsl::peek_not(dsl::ascii::alpha_digit_underscore);
                auto is_udt  = dsl::peek(dsl::peek_not(boolean) + dsl::p<identifier> + dsl::p<ws> + dsl::lit_c<':'>);
                auto is_set  = dsl::peek_not(dsl::lit_c<'}'>);
                auto content = is_udt >> dsl::p<udt_literal_inner> | is_set >> dsl::p<map_or_set_literal_inner>;
                return dsl::lit_c<'{'> >> dsl::p<ws> + dsl::opt(content) + dsl::p<ws> + dsl::lit_c<'}'>;
            }();
            static constexpr auto value = lexy::callback<Term>(
                [](lexy::nullopt) -> Term { return Term{.value = SetLiteral{}}; },
                [](DynamicArray<Pair<AutoString8, Term>>&& entries) -> Term { return Term{.value = UdtLiteral{.identifier_values = move(entries)}}; },
                [](Term&& literal) -> Term { return literal; }
            );
        };

        // a tuple literal has at least one element, so `()` is not a term
        struct tuple_or_paren {
            static constexpr auto rule  = dsl::lit_c<'('> >> dsl::p<ws> + dsl::p<term_args_list> + dsl::p<ws> + dsl::lit_c<')'>;
            static constexpr auto value = lexy::callback<Term>(
                [](DynamicArray<Term>&& elems) -> Term {
                    if (elems.length == 1) {
                        elems[0].parentheses = U8(min(U32(elems[0].parentheses) + 1, U32(MAX_U8)));
                        return move(elems[0]);
                    }
                    return Term{.value = TupleLiteral{.elements = move(elems)}};
                }
            );
        };

        // what tells `(type)operand` from a parenthesized term, which `(true)` would be but for what
        // follows it: a hint is followed by its operand, a term by what follows a term
        // @note productions of their own, as lexy compiles what follows a choice once for each branch
        struct hint_ahead {
            struct native_type {
                static constexpr auto rule = dsl::p<basic_type>;
            };
            // @note lexy cannot look ahead into the recursive types, so those are told by their start
            struct recursive_type {
                static constexpr auto rule = [] {
                    auto constructor = kw_frozen | kw_list | kw_set | kw_map | kw_tuple | kw_vector;
                    return dsl::peek(constructor + dsl::p<ws> + dsl::lit_c<'<'>) >> dsl::until(dsl::lit_c<')'>);
                }();
            };
            struct operand {
                static constexpr auto rule = [] {
                    auto word = [](auto keyword) {
                        return keyword + dsl::peek_not(dsl::ascii::alpha_digit_underscore);
                    };
                    auto follows  = dsl::lit_c<'+'> / dsl::lit_c<'*'> / dsl::lit_c<'/'> / dsl::lit_c<'%'> / dsl::lit_c<','> / dsl::lit_c<')'> / dsl::lit_c<']'> / dsl::lit_c<'}'> / dsl::lit_c<':'> / dsl::lit_c<';'>;
                    auto keywords = kw_from | kw_as | kw_and | kw_order | kw_group | kw_limit | kw_per | kw_allow | kw_if | kw_where;
                    return dsl::peek_not(follows) + dsl::peek_not(word(keywords)) + dsl::peek_not(dsl::eof);
                }();
            };
        };
        struct type_hint {
            static constexpr auto rule = [] {
                auto open      = dsl::lit_c<'('> + dsl::p<ws>;
                auto close     = dsl::p<ws> + dsl::lit_c<')'> + dsl::p<ws>;
                auto recursive = dsl::peek(open + dsl::p<hint_ahead::recursive_type> + dsl::p<ws> + dsl::p<hint_ahead::operand>);
                auto native    = dsl::peek(open + dsl::p<hint_ahead::native_type> + close + dsl::p<hint_ahead::operand>);
                // `(k) - 1` subtracts from the column `k`
                auto user = dsl::peek(open + dsl::p<udt_ref_type> + close + dsl::peek_not(dsl::lit_c<'-'>) + dsl::p<hint_ahead::operand>);
                auto hint = open + dsl::p<data_type> + close;
                return recursive >> hint | native >> hint | user >> hint;
            }();
            static constexpr auto value = lexy::forward<type::ast::Type>;
        };
        struct hinted_term;
        struct type_hint_term {
            static constexpr auto rule  = dsl::p<type_hint> >> dsl::recurse<hinted_term>;
            static constexpr auto value = lexy::callback<Term>(
                [](type::ast::Type type, Term&& operand) -> Term {
                    return Term{
                        .value = TypeHint{move(type), move(operand)}
                    };
                }
            );
        };

        struct constant_term {
            static constexpr auto rule  = dsl::p<constant_value>;
            static constexpr auto value = lexy::callback<Term>(
                [](Literal&& cv) -> Term { return Term{.value = move(cv)}; }
            );
        };

        // @note order matters for disambiguation
        struct primary_term {
            static constexpr auto rule = [] {
                auto bind  = dsl::p<bind_marker>;
                auto curly = dsl::p<curly_literal>;
                auto list  = dsl::p<list_literal>;
                auto func  = dsl::p<function_call_term>;
                auto hint  = dsl::p<type_hint_term>;
                auto paren = dsl::p<tuple_or_paren>;
                auto cnst  = dsl::p<constant_term>;
                return bind | curly | list | func | hint | paren | cnst;
            }();
            static constexpr auto value = lexy::forward<Term>;
        };

        // a hint types the one term after it: `(int)1 + 2` is the sum of `(int)1` and `2`
        struct negated_term {
            static constexpr auto rule  = dsl::recurse<primary_term>;
            static constexpr auto value = lexy::callback<Term>(
                [](Term&& t) -> Term { return Term{.value = ArithmeticOperation{.value = UnaryMinusArithmeticOperation{move(t)}}}; }
            );
        };
        struct hinted_term {
            static constexpr auto rule  = dsl::lit_c<'-'> >> dsl::p<ws> + dsl::p<negated_term> | dsl::else_ >> dsl::recurse<primary_term>;
            static constexpr auto value = lexy::forward<Term>;
        };

        // arithmetic expression with precedence
        constexpr auto op_plus  = dsl::op(LEXY_LIT("+"));
        constexpr auto op_minus = dsl::op(LEXY_LIT("-"));
        constexpr auto op_times = dsl::op(LEXY_LIT("*"));
        constexpr auto op_div   = dsl::op(LEXY_LIT("/"));
        constexpr auto op_mod   = dsl::op(dsl::lit_c<'%'>);
        constexpr auto op_neg   = dsl::op(LEXY_LIT("-"));

        struct term_expr : lexy::expression_production {
            static constexpr auto whitespace = space_or_comment;
            static constexpr auto atom       = dsl::p<primary_term>;

            struct negate : dsl::prefix_op {
                static constexpr auto op = op_neg;
                using operand            = dsl::atom;
            };

            struct mul_div : dsl::infix_op_left {
                static constexpr auto op = op_times / op_div / op_mod;
                using operand            = negate;
            };

            struct add_sub : dsl::infix_op_left {
                static constexpr auto op = op_plus / op_minus;
                using operand            = mul_div;
            };

            using operation = add_sub;

            static constexpr auto value = lexy::callback<Term>(
                [](Term&& t) -> Term { return move(t); },
                [](Term&& lhs, lexy::op<op_plus>, Term&& rhs) -> Term {
                    BinaryArithmeticOperation bin{move(lhs), ArithmeticOperator::plus, move(rhs)};
                    return Term{.value = ArithmeticOperation{.value = move(bin)}};
                },
                [](Term&& lhs, lexy::op<op_minus>, Term&& rhs) -> Term {
                    BinaryArithmeticOperation bin{move(lhs), ArithmeticOperator::minus, move(rhs)};
                    return Term{.value = ArithmeticOperation{.value = move(bin)}};
                },
                [](Term&& lhs, lexy::op<op_times>, Term&& rhs) -> Term {
                    BinaryArithmeticOperation bin{move(lhs), ArithmeticOperator::times, move(rhs)};
                    return Term{.value = ArithmeticOperation{.value = move(bin)}};
                },
                [](Term&& lhs, lexy::op<op_div>, Term&& rhs) -> Term {
                    BinaryArithmeticOperation bin{move(lhs), ArithmeticOperator::divide, move(rhs)};
                    return Term{.value = ArithmeticOperation{.value = move(bin)}};
                },
                [](Term&& lhs, lexy::op<op_mod>, Term&& rhs) -> Term {
                    BinaryArithmeticOperation bin{move(lhs), ArithmeticOperator::mod, move(rhs)};
                    return Term{.value = ArithmeticOperation{.value = move(bin)}};
                },
                [](lexy::op<op_neg>, Term&& t) -> Term {
                    UnaryMinusArithmeticOperation unary{move(t)};
                    return Term{.value = ArithmeticOperation{.value = move(unary)}};
                }
            );
        };

        // term_or_id: like primary_term but with identifier fallback
        struct primary_term_with_identifiers {
            static constexpr auto rule = [] {
                auto bind  = dsl::p<bind_marker>;
                auto curly = dsl::p<curly_literal>;
                auto list  = dsl::p<list_literal>;
                auto func  = dsl::p<function_call_term>;
                auto hint  = dsl::p<type_hint_term>;
                auto paren = dsl::p<tuple_or_paren>;
                auto cnst  = dsl::p<constant_term>;
                auto id    = dsl::p<identifier>;
                return bind | curly | list | func | hint | paren | cnst | dsl::else_ >> id;
            }();
            static constexpr auto value = lexy::callback<TermWithIdentifiers>(
                [](Term&& t) -> TermWithIdentifiers { return TermWithIdentifiers{move(t)}; },
                [](AutoString8&& s) -> TermWithIdentifiers { return TermWithIdentifiers{move(s)}; }
            );
        };

        struct term_with_identifiers_expr : lexy::expression_production {
            static constexpr auto whitespace = space_or_comment;
            static constexpr auto atom       = dsl::p<primary_term_with_identifiers>;

            struct negate : dsl::prefix_op {
                static constexpr auto op = op_neg;
                using operand            = dsl::atom;
            };

            struct mul_div : dsl::infix_op_left {
                static constexpr auto op = op_times / op_div / op_mod;
                using operand            = negate;
            };

            struct add_sub : dsl::infix_op_left {
                static constexpr auto op = op_plus / op_minus;
                using operand            = mul_div;
            };

            using operation = add_sub;

            static constexpr auto value = lexy::callback<TermWithIdentifiers>(
                [](TermWithIdentifiers&& t) -> TermWithIdentifiers { return move(t); },
                [](TermWithIdentifiers&& lhs, lexy::op<op_plus>, TermWithIdentifiers&& rhs) -> TermWithIdentifiers {
                    TOIBinaryArithmetic bin{move(lhs), ArithmeticOperator::plus, move(rhs)};
                    return TermWithIdentifiers{TOIArithmeticOperation{.value = move(bin)}};
                },
                [](TermWithIdentifiers&& lhs, lexy::op<op_minus>, TermWithIdentifiers&& rhs) -> TermWithIdentifiers {
                    TOIBinaryArithmetic bin{move(lhs), ArithmeticOperator::minus, move(rhs)};
                    return TermWithIdentifiers{TOIArithmeticOperation{.value = move(bin)}};
                },
                [](TermWithIdentifiers&& lhs, lexy::op<op_times>, TermWithIdentifiers&& rhs) -> TermWithIdentifiers {
                    TOIBinaryArithmetic bin{move(lhs), ArithmeticOperator::times, move(rhs)};
                    return TermWithIdentifiers{TOIArithmeticOperation{.value = move(bin)}};
                },
                [](TermWithIdentifiers&& lhs, lexy::op<op_div>, TermWithIdentifiers&& rhs) -> TermWithIdentifiers {
                    TOIBinaryArithmetic bin{move(lhs), ArithmeticOperator::divide, move(rhs)};
                    return TermWithIdentifiers{TOIArithmeticOperation{.value = move(bin)}};
                },
                [](TermWithIdentifiers&& lhs, lexy::op<op_mod>, TermWithIdentifiers&& rhs) -> TermWithIdentifiers {
                    TOIBinaryArithmetic bin{move(lhs), ArithmeticOperator::mod, move(rhs)};
                    return TermWithIdentifiers{TOIArithmeticOperation{.value = move(bin)}};
                },
                [](lexy::op<op_neg>, TermWithIdentifiers&& t) -> TermWithIdentifiers {
                    TOIUnaryMinus unary{move(t)};
                    return TermWithIdentifiers{TOIArithmeticOperation{.value = move(unary)}};
                }
            );
        };

        // ====================================================================
        // common
        // ====================================================================
        struct if_not_exists {
            static constexpr auto rule = [] {
                auto key = kw_if + dsl::p<ws> + kw_not + dsl::p<ws> + kw_exists;
                return dsl::opt(dsl::peek(key) >> key);
            }();
            static constexpr auto value = lexy::callback<bool>(
                [](lexy::nullopt) { return false; },
                []() { return true; }
            );
        };

        struct if_exists {
            static constexpr auto rule = [] {
                auto key = kw_if + dsl::p<ws> + kw_exists;
                return dsl::opt(dsl::peek(key) >> key);
            }();
            static constexpr auto value = lexy::callback<bool>(
                [](lexy::nullopt) { return false; },
                []() { return true; }
            );
        };

        struct comparison_op {
            struct eq : lexy::transparent_production {
                static constexpr auto rule  = dsl::lit_c<'='>;
                static constexpr auto value = lexy::constant(Operator::eq);
            };
            struct ne : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT("!=");
                static constexpr auto value = lexy::constant(Operator::ne);
            };
            struct le : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT("<=");
                static constexpr auto value = lexy::constant(Operator::le);
            };
            struct lt : lexy::transparent_production {
                static constexpr auto rule  = dsl::lit_c<'<'>;
                static constexpr auto value = lexy::constant(Operator::lt);
            };
            struct ge : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT(">=");
                static constexpr auto value = lexy::constant(Operator::ge);
            };
            struct gt : lexy::transparent_production {
                static constexpr auto rule  = dsl::lit_c<'>'>;
                static constexpr auto value = lexy::constant(Operator::gt);
            };
            struct in_ : lexy::transparent_production {
                static constexpr auto rule  = kw_in;
                static constexpr auto value = lexy::constant(Operator::in);
            };
            struct like : lexy::transparent_production {
                static constexpr auto rule  = kw_like;
                static constexpr auto value = lexy::constant(Operator::like);
            };
            struct contains_rule : lexy::transparent_production {
                static constexpr auto rule  = kw_contains >> dsl::opt(dsl::peek(dsl::p<ws> + kw_key) >> dsl::p<ws> + kw_key);
                static constexpr auto value = lexy::callback<Operator>(
                    [](lexy::nullopt) { return Operator::contains; },
                    []() { return Operator::contains_key; }
                );
            };

            static constexpr auto rule  = dsl::p<ne> | dsl::p<le> | dsl::p<ge> | dsl::p<lt> | dsl::p<gt> | dsl::p<eq> | dsl::p<in_> | dsl::p<contains_rule> | dsl::p<like>;
            static constexpr auto value = lexy::forward<Operator>;
        };

        // `token(...)` is compared by an ordering or (in)equality, never IN or CONTAINS
        struct token_comparison_op {
            static constexpr auto rule  = dsl::p<comparison_op::ne> | dsl::p<comparison_op::le> | dsl::p<comparison_op::ge> | dsl::p<comparison_op::lt> | dsl::p<comparison_op::gt> | dsl::p<comparison_op::eq>;
            static constexpr auto value = lexy::forward<Operator>;
        };

        // `col IN (x)` must keep a single element as a one-element list to ensure
        // `IN (x)` is distinguishable from `IN x`/`IN ?`
        struct in_value_list {
            static constexpr auto rule = [] {
                auto elems = dsl::opt(dsl::peek_not(dsl::lit_c<')'>) >> dsl::p<term_args_list>);
                return dsl::lit_c<'('> >> dsl::p<ws> + elems + dsl::p<ws> + dsl::lit_c<')'>;
            }();
            static constexpr auto value = lexy::callback<Term>(
                [](lexy::nullopt) -> Term { return Term{.value = TupleLiteral{}}; },
                [](DynamicArray<Term>&& elems) -> Term { return Term{.value = TupleLiteral{.elements = move(elems)}}; }
            );
        };
        struct in_rhs_term {
            static constexpr auto rule  = dsl::p<in_value_list> | dsl::else_ >> dsl::p<term_expr>;
            static constexpr auto value = lexy::forward<Term>;
        };

        struct column_expression_relation {
            static constexpr auto rule = [] {
                auto in_form     = dsl::peek(dsl::p<column_name> + dsl::p<ws> + kw_in) >> dsl::p<column_name> + dsl::p<ws> + kw_in + dsl::p<ws> + dsl::p<in_rhs_term>;
                auto is_not_form = dsl::peek(dsl::p<column_name> + dsl::p<ws> + kw_is + dsl::p<ws>) >> dsl::p<column_name> + dsl::p<ws> + kw_is + dsl::p<ws> + kw_not + dsl::p<ws> + kw_null;
                auto other_form  = dsl::p<column_name> + dsl::p<ws> + dsl::p<comparison_op> + dsl::p<ws> + dsl::p<term_expr>;
                return in_form | is_not_form | dsl::else_ >> other_form;
            }();
            static constexpr auto value = lexy::callback<WhereClause::Relation>(
                [](ColumnName&& col) -> WhereClause::Relation {
                    return {
                        .value = WhereClause::ColumnExpressionRelation{move(col), Operator::is_not, Term{.value = Literal{.value = Null{}}}}
                    };
                },
                [](ColumnName&& col, Term&& val) -> WhereClause::Relation {
                    return {
                        .value = WhereClause::ColumnExpressionRelation{move(col), Operator::in, move(val)}
                    };
                },
                [](ColumnName&& col, Operator op, Term&& val) -> WhereClause::Relation {
                    return {
                        .value = WhereClause::ColumnExpressionRelation{move(col), op, move(val)}
                    };
                }
            );
        };
        struct subscripted_relation {
            static constexpr auto rule = [] {
                auto subscripted_lhs = dsl::peek(dsl::p<column_name> + dsl::p<ws> + dsl::lit_c<'['>) >> dsl::p<column_name> + dsl::p<ws> + dsl::lit_c<'['> + dsl::p<ws> + dsl::p<term_expr> + dsl::p<ws> + dsl::lit_c<']'>;
                return subscripted_lhs + dsl::p<ws> + dsl::p<comparison_op> + dsl::p<ws> + dsl::p<term_expr>;
            }();
            static constexpr auto value = lexy::callback<WhereClause::Relation>(
                [](ColumnName&& col, Term&& sub, Operator op, Term&& val) -> WhereClause::Relation {
                    return {
                        .value = WhereClause::SubscriptedRelation{move(col), move(sub), op, move(val)}
                    };
                }
            );
        };
        struct column_name_list {
            static constexpr auto rule  = dsl::list(dsl::p<column_name> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<ColumnName>;
        };
        struct token_relation {
            static constexpr auto rule = [] {
                auto cols = dsl::parenthesized(dsl::p<ws> + dsl::p<column_name_list> + dsl::p<ws>);
                return kw_token >> dsl::p<ws> + cols + dsl::p<ws> + dsl::p<token_comparison_op> + dsl::p<ws> + dsl::p<term_expr>;
            }();
            static constexpr auto value = lexy::callback<WhereClause::Relation>(
                [](DynamicArray<ColumnName>&& cols, Operator op, Term&& val) -> WhereClause::Relation {
                    return {
                        .value = WhereClause::TokenRelation{move(cols), op, move(val)}
                    };
                }
            );
        };
        struct tuple_expression_relation {
            static constexpr auto rule = [] {
                auto cols      = dsl::parenthesized(dsl::p<ws> + dsl::p<column_name_list> + dsl::p<ws>);
                auto rhs_paren = dsl::lit_c<'('> >> dsl::p<ws> + dsl::p<term_args_list> + dsl::p<ws> + dsl::lit_c<')'>;
                auto rhs_term  = dsl::else_ >> dsl::p<term_expr>;
                auto rhs       = rhs_paren | rhs_term;
                return dsl::peek(dsl::lit_c<'('>) >> cols + dsl::p<ws> + dsl::p<comparison_op> + dsl::p<ws> + rhs;
            }();
            static constexpr auto value = lexy::callback<WhereClause::Relation>(
                [](DynamicArray<ColumnName>&& cols, Operator op, DynamicArray<Term>&& vals) -> WhereClause::Relation {
                    return {
                        .value = WhereClause::TupleExpressionRelation{.columns = move(cols), .operator_ = op, .values = move(vals)}
                    };
                },
                [](DynamicArray<ColumnName>&& cols, Operator op, Term&& val) -> WhereClause::Relation {
                    DynamicArray<Term> vals;
                    push_back(vals, move(val));
                    return {
                        .value = WhereClause::TupleExpressionRelation{.columns = move(cols), .operator_ = op, .values = move(vals), .values_bound_as_list = op == Operator::in}
                    };
                }
            );
        };
        struct where_relation {
            static constexpr auto rule  = dsl::p<token_relation> | dsl::p<tuple_expression_relation> | dsl::p<subscripted_relation> | dsl::else_ >> dsl::p<column_expression_relation>;
            static constexpr auto value = lexy::forward<WhereClause::Relation>;
        };
        struct where_relations_list {
            static constexpr auto rule  = dsl::list(dsl::p<where_relation> + dsl::p<ws>, dsl::sep(kw_and >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<WhereClause::Relation>;
        };
        struct where_clause {
            static constexpr auto rule  = kw_where >> dsl::p<ws> + dsl::p<where_relations_list>;
            static constexpr auto value = lexy::callback<WhereClause>(
                [](DynamicArray<WhereClause::Relation>&& rels) -> WhereClause { return {.relations = move(rels)}; }
            );
        };

        struct simple_selection_rule {
            static constexpr auto rule = [] {
                auto subscript    = dsl::lit_c<'['> >> dsl::p<ws> + dsl::p<term_expr> + dsl::p<ws> + dsl::lit_c<']'>;
                auto field_access = dsl::lit_c<'.'> >> dsl::p<identifier>;
                return dsl::p<column_name> + dsl::opt(subscript | field_access);
            }();
            static constexpr auto value = lexy::callback<SimpleSelection>(
                [](ColumnName&& col, lexy::nullopt) -> SimpleSelection { return {.column = move(col), .access = {}}; },
                [](ColumnName&& col, Term&& idx) -> SimpleSelection {
                    return {.column = move(col), .access = TaggedUnion<SimpleSelection::Subscript, SimpleSelection::FieldAccess>(SimpleSelection::Subscript{move(idx)})};
                },
                [](ColumnName&& col, AutoString8&& field) -> SimpleSelection {
                    return {.column = move(col), .access = TaggedUnion<SimpleSelection::Subscript, SimpleSelection::FieldAccess>(SimpleSelection::FieldAccess{move(field)})};
                }
            );
        };

        // `IN` takes a parenthesized list or a bind marker
        struct condition {
            static constexpr auto rule = [] {
                auto in_kw      = kw_in + dsl::peek_not(dsl::ascii::alnum / dsl::lit_c<'_'>);
                auto in_form    = dsl::peek(dsl::p<simple_selection_rule> + dsl::p<ws> + in_kw) >> dsl::p<simple_selection_rule> + dsl::p<ws> + in_kw + dsl::p<ws> + (dsl::p<in_value_list> | dsl::else_ >> dsl::p<bind_marker>);
                auto other_form = dsl::p<simple_selection_rule> + dsl::p<ws> + dsl::p<comparison_op> + dsl::p<ws> + dsl::p<term_expr>;
                return in_form | dsl::else_ >> other_form;
            }();
            static constexpr auto value = lexy::callback<Condition>(
                [](SimpleSelection&& sel, Term&& val) -> Condition {
                    return {.selection = move(sel), .op = Operator::in, .value = move(val)};
                },
                [](SimpleSelection&& sel, Operator op, Term&& val) -> Condition {
                    return {.selection = move(sel), .op = op, .value = move(val)};
                }
            );
        };
        struct condition_list {
            static constexpr auto rule  = dsl::list(dsl::p<condition> + dsl::p<ws>, dsl::sep(kw_and >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<Condition>;
        };
        struct if_clause {
            static constexpr auto rule = [] {
                auto exists     = dsl::peek(kw_if + dsl::p<ws> + kw_exists) >> kw_if + dsl::p<ws> + kw_exists;
                auto conditions = kw_if >> dsl::p<ws> + dsl::p<condition_list>;
                return exists | conditions;
            }();
            static constexpr auto value = lexy::callback<IfClause>(
                []() -> IfClause { return IfClause{IfExists{}}; },
                [](DynamicArray<Condition>&& conds) -> IfClause { return IfClause{IfConditions{.conditions = move(conds)}}; }
            );
        };

        struct using_term {
            static constexpr auto rule  = dsl::p<bind_marker> | dsl::p<integer_literal>;
            static constexpr auto value = lexy::callback<TaggedUnion<S64, BindMarker>>(
                [](Term&& t) -> TaggedUnion<S64, BindMarker> {
                    return TaggedUnion<S64, BindMarker>{get<BindMarker>(t.value)};
                },
                [](S64 val) -> TaggedUnion<S64, BindMarker> {
                    return TaggedUnion<S64, BindMarker>{val};
                }
            );
        };
        struct using_timestamp_param {
            static constexpr auto rule  = kw_timestamp >> dsl::p<ws> + dsl::p<using_term>;
            static constexpr auto value = lexy::callback<UpdateParameter>(
                [](TaggedUnion<S64, BindMarker>&& val) -> UpdateParameter {
                    return {.kind = UpdateParameter::Kind::TIMESTAMP, .value = move(val)};
                }
            );
        };
        struct using_ttl_param {
            static constexpr auto rule  = kw_ttl >> dsl::p<ws> + dsl::p<using_term>;
            static constexpr auto value = lexy::callback<UpdateParameter>(
                [](TaggedUnion<S64, BindMarker>&& val) -> UpdateParameter {
                    return {.kind = UpdateParameter::Kind::TTL, .value = move(val)};
                }
            );
        };
        struct using_params_list {
            // Items include trailing ws so the AND separator can match without leading-space lookahead.
            static constexpr auto rule = dsl::list(
                (dsl::p<using_timestamp_param> | dsl::p<using_ttl_param>)+dsl::p<ws>,
                dsl::sep(kw_and >> dsl::p<ws>)
            );
            static constexpr auto value = as_dyn_arr<UpdateParameter>;
        };
        struct using_clause {
            static constexpr auto rule = [] {
                return dsl::opt(kw_using >> dsl::p<ws> + dsl::p<using_params_list>);
            }();
            static constexpr auto value = lexy::callback<DynamicArray<UpdateParameter>>(
                [](lexy::nullopt) -> DynamicArray<UpdateParameter> { return {}; },
                [](DynamicArray<UpdateParameter>&& params) -> DynamicArray<UpdateParameter> { return move(params); }
            );
        };

        // @note no ambiguity so we can define a map literal directly
        struct option_map_literal {
            static constexpr auto rule = [] {
                auto content = dsl::peek_not(dsl::lit_c<'}'>) >> dsl::p<map_literal_inner>;
                return dsl::lit_c<'{'> >> dsl::p<ws> + dsl::opt(content) + dsl::p<ws> + dsl::lit_c<'}'>;
            }();
            static constexpr auto value = lexy::callback<MapLiteral>(
                [](lexy::nullopt) -> MapLiteral { return MapLiteral{}; },
                [](DynamicArray<Pair<Term, Term>>&& entries) -> MapLiteral { return {.key_values = move(entries)}; }
            );
        };
        struct option_pair_rule {
            static constexpr auto rule = [] {
                return dsl::p<identifier> + dsl::p<ws> + dsl::lit_c<'='> + dsl::p<ws> + (dsl::p<option_map_literal> | dsl::p<constant_value> | dsl::p<identifier>);
            }();
            static constexpr auto value = lexy::callback<OptionPair>(
                [](AutoString8&& key, MapLiteral&& m) -> OptionPair { return {move(key), move(m)}; },
                [](AutoString8&& key, Literal&& cv) -> OptionPair { return {move(key), move(cv)}; },
                [](AutoString8&& key, AutoString8&& id) -> OptionPair { return {move(key), move(id)}; }
            );
        };
        struct option_pairs_list {
            static constexpr auto rule  = dsl::list(dsl::p<option_pair_rule> + dsl::p<ws>, dsl::sep(kw_and >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<OptionPair>;
        };
        struct with_options {
            static constexpr auto rule = [] {
                return dsl::opt(kw_with >> dsl::p<ws> + dsl::p<option_pairs_list>);
            }();
            static constexpr auto value = lexy::callback<Options>(
                [](lexy::nullopt) -> Options { return {}; },
                [](DynamicArray<OptionPair>&& pairs) -> Options { return {.identifier_values = move(pairs)}; }
            );
        };

        struct with_mask_function_or_default {
            static constexpr auto rule = [] {
                auto default_ = kw_default >> dsl::nullopt;
                auto function = dsl::p<identifier> + dsl::p<ws> + dsl::lit_c<'('> + dsl::p<ws> + dsl::p<term_args_list> + dsl::p<ws> + dsl::lit_c<')'>;
                return default_ | dsl::else_ >> function;
            }();
            static constexpr auto value = lexy::callback<ColumnMask>(
                [](AutoString8&& name, DynamicArray<Term>&& args) -> ColumnMask { return {
                                                                                      .mask_function = FunctionCall{move(name), move(args)}
 }; },
                [](lexy::nullopt) -> ColumnMask { return {}; }
            );
        };
        struct mask_with {
            static constexpr auto rule = [] {
                return kw_mask + dsl::p<with_mask_function_or_default>;
            }();
            static constexpr auto value = lexy::forward<ColumnMask>;
        };
        struct opt_static_kw {
            static constexpr auto rule  = dsl::opt(dsl::peek(kw_static) >> kw_static);
            static constexpr auto value = lexy::callback<bool>(
                [](lexy::nullopt) { return false; },
                []() { return true; }
            );
        };
        struct opt_pk_kw {
            static constexpr auto rule  = dsl::opt(dsl::peek(kw_primary) >> kw_primary + dsl::p<ws> + kw_key);
            static constexpr auto value = lexy::callback<bool>(
                [](lexy::nullopt) { return false; },
                []() { return true; }
            );
        };
        struct opt_mask {
            static constexpr auto rule  = dsl::opt(dsl::peek(kw_mask) >> dsl::p<mask_with>);
            static constexpr auto value = lexy::callback<Optional<ColumnMask>>(
                [](lexy::nullopt) -> Optional<ColumnMask> { return {}; },
                [](ColumnMask&& m) -> Optional<ColumnMask> { return move(m); }
            );
        };
        struct column_definition_rule {
            static constexpr auto rule = [] {
                return dsl::p<column_name> + dsl::p<ws> + dsl::p<data_type> + dsl::p<ws> + dsl::p<opt_static_kw> + dsl::p<ws> + dsl::p<opt_mask> + dsl::p<ws> + dsl::p<opt_pk_kw>;
            }();
            static constexpr auto value = lexy::construct<ColumnDefinition>;
        };

        // ====================================================================
        // Data definition (DDL)
        // ====================================================================
        struct err_use_bind {
            static constexpr auto name = "Bind variables cannot be used for keyspace names";
        };

        struct use_stmt {
            static constexpr auto rule = [] {
                constexpr auto bind_marker = dsl::lit_c<'?'> / dsl::lit_c<':'>;
                return dsl::peek(kw_use) >> kw_use + dsl::p<ws> + (dsl::peek(bind_marker) >> dsl::error<err_use_bind> | dsl::p<identifier>);
            }();
            static constexpr auto value = lexy::construct<UseKeyspace>;
        };

        struct create_keyspace_stmt {
            static constexpr auto rule = [] {
                auto key = kw_create + dsl::p<ws> + kw_keyspace;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_not_exists> + dsl::p<ws> + dsl::p<identifier> + dsl::p<ws> + dsl::p<with_options>;
            }();
            static constexpr auto value = lexy::construct<CreateKeyspace>;
        };

        struct alter_keyspace_stmt {
            static constexpr auto rule = [] {
                auto key = kw_alter + dsl::p<ws> + kw_keyspace;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<identifier> + dsl::p<ws> + dsl::p<with_options>;
            }();
            static constexpr auto value = lexy::construct<AlterKeyspace>;
        };

        struct drop_keyspace_stmt {
            static constexpr auto rule = [] {
                auto key = kw_drop + dsl::p<ws> + kw_keyspace;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<identifier>;
            }();
            static constexpr auto value = lexy::construct<DropKeyspace>;
        };

        struct table_primary_key {
            static constexpr auto rule = [] {
                auto single    = dsl::p<column_name>;
                auto composite = dsl::parenthesized(dsl::p<ws> + dsl::p<column_name_list> + dsl::p<ws>);
                return composite | single;
            }();
            // @todo why does forward not work here?
            static constexpr auto value = lexy::callback<CreateTable::PartitionKey>(
                [](DynamicArray<ColumnName>&& cols) -> CreateTable::PartitionKey {
                    return {.column_or_columns = move(cols)};
                },
                [](ColumnName&& col) -> CreateTable::PartitionKey {
                    return {.column_or_columns = move(col)};
                }
            );
        };
        struct opt_clustering_columns {
            static constexpr auto rule  = dsl::opt(dsl::lit_c<','> >> dsl::p<ws> + dsl::p<column_name_list>);
            static constexpr auto value = lexy::callback<CreateTable::ClusteringColumns>(
                [](lexy::nullopt) -> CreateTable::ClusteringColumns { return {}; },
                [](DynamicArray<ColumnName>&& cols) -> CreateTable::ClusteringColumns { return move(cols); }
            );
        };
        struct primary_key_clause {
            static constexpr auto rule = [] {
                return kw_primary >> dsl::p<ws> + kw_key + dsl::p<ws> + dsl::lit_c<'('> + dsl::p<ws> + dsl::p<table_primary_key> + dsl::p<ws> + dsl::p<opt_clustering_columns> + dsl::p<ws> + dsl::lit_c<')'>;
            }();
            static constexpr auto value = lexy::construct<CreateTable::PrimaryKey>;
        };
        struct col_leading_comma_opt : lexy::transparent_production {
            static constexpr auto rule  = dsl::opt(dsl::lit_c<','> >> dsl::p<ws>);
            static constexpr auto value = lexy::noop;
        };
        struct col_or_pk_el {
            static constexpr auto rule  = dsl::p<col_leading_comma_opt> + (dsl::p<primary_key_clause> | dsl::else_ >> dsl::p<column_definition_rule>);
            static constexpr auto value = lexy::forward<TaggedUnion<ColumnDefinition, CreateTable::PrimaryKey>>;
        };
        struct col_or_pk_list {
            static constexpr auto rule = dsl::list(
                dsl::peek_not(dsl::lit_c<')'>) >> dsl::p<col_or_pk_el> + dsl::p<ws>,
                dsl::trailing_sep(dsl::lit_c<','> >> dsl::p<ws>)
            );
            static constexpr auto value = as_dyn_arr<TaggedUnion<ColumnDefinition, CreateTable::PrimaryKey>>;
        };
        struct column_def_list {
            static constexpr auto rule = [] {
                return dsl::parenthesized(dsl::p<ws> + dsl::p<col_or_pk_list> + dsl::p<ws>);
            }();
            static constexpr auto value = lexy::callback<Pair<DynamicArray<ColumnDefinition>, Optional<CreateTable::PrimaryKey>>>(
                [](DynamicArray<TaggedUnion<ColumnDefinition, CreateTable::PrimaryKey>>&& els) {
                    DynamicArray<ColumnDefinition>    cols;
                    Optional<CreateTable::PrimaryKey> pk;
                    for (auto& el : els) {
                        visit(el, [&](auto& v) {
                            using T = Decay<decltype(v)>;
                            if constexpr (SameAs<T, ColumnDefinition>) {
                                push_back(cols, move(v));
                            } else if constexpr (SameAs<T, CreateTable::PrimaryKey>) {
                                pk = move(v);
                            }
                        });
                    }
                    return Pair<DynamicArray<ColumnDefinition>, Optional<CreateTable::PrimaryKey>>{move(cols), move(pk)};
                }
            );
        };

        using TableOption = decltype(CreateTable::TableOptions::value)::Element;
        struct compact_storage_option {
            static constexpr auto rule = [] {
                // Peek "compact" only when followed by non-identifier char (not "compaction" etc.)
                auto branch = dsl::peek(kw_compact + dsl::peek_not(dsl::ascii::alpha_digit_underscore));
                return branch >> kw_compact + dsl::p<ws> + kw_storage;
            }();
            static constexpr auto value = lexy::callback<TableOption>(
                []() -> TableOption { return TableOption{CreateTable::CompactStorage{}}; }
            );
        };
        struct sort_order {
            struct asc : lexy::transparent_production {
                static constexpr auto rule  = kw_asc;
                static constexpr auto value = lexy::constant(Sort::ASC);
            };
            struct desc : lexy::transparent_production {
                static constexpr auto rule  = kw_desc;
                static constexpr auto value = lexy::constant(Sort::DESC);
            };
            static constexpr auto rule  = dsl::opt(dsl::p<asc> | dsl::p<desc>);
            static constexpr auto value = lexy::callback<Sort>(
                // @note default ASC
                [](lexy::nullopt) { return Sort::ASC; },
                [](Sort s) { return s; }
            );
        };
        struct clustering_order_el {
            static constexpr auto rule  = dsl::p<column_name> + dsl::p<ws> + dsl::p<sort_order>;
            static constexpr auto value = lexy::construct<CreateTable::ColumnOrder>;
        };
        struct clustering_order_list {
            static constexpr auto rule  = dsl::list(dsl::p<clustering_order_el> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<CreateTable::ColumnOrder>;
        };
        struct clustering_order_option {
            static constexpr auto rule  = kw_clustering >> dsl::p<ws> + kw_order + dsl::p<ws> + kw_by + dsl::p<ws> + dsl::lit_c<'('> + dsl::p<ws> + dsl::p<clustering_order_list> + dsl::p<ws> + dsl::lit_c<')'>;
            static constexpr auto value = lexy::callback<TableOption>(
                [](DynamicArray<CreateTable::ColumnOrder>&& orders) -> TableOption {
                    return TableOption{CreateTable::ClusteringOrder{.column_orders = move(orders)}};
                }
            );
        };
        struct regular_option {
            static constexpr auto rule  = dsl::p<option_pair_rule>;
            static constexpr auto value = lexy::callback<TableOption>(
                [](OptionPair&& pair) -> TableOption { return TableOption{move(pair)}; }
            );
        };
        struct table_option_el {
            static constexpr auto rule  = dsl::p<compact_storage_option> | dsl::p<clustering_order_option> | dsl::else_ >> dsl::p<regular_option>;
            static constexpr auto value = lexy::forward<TableOption>;
        };
        struct table_options_list {
            static constexpr auto rule  = dsl::list(dsl::p<table_option_el> + dsl::p<ws>, dsl::sep(kw_and >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<TableOption>;
        };
        struct table_with_options {
            static constexpr auto rule = [] {
                return dsl::opt(kw_with >> dsl::p<ws> + dsl::p<table_options_list>);
            }();
            static constexpr auto value = lexy::callback<Optional<CreateTable::TableOptions>>(
                [](lexy::nullopt) -> Optional<CreateTable::TableOptions> { return {}; },
                [](DynamicArray<TableOption>&& opts) -> Optional<CreateTable::TableOptions> {
                    return CreateTable::TableOptions{.value = move(opts)};
                }
            );
        };
        struct create_table_stmt {
            static constexpr auto rule = [] {
                auto key = kw_create + dsl::p<ws> + (kw_table | kw_columnfamily);
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_not_exists> + dsl::p<ws> + dsl::p<table_name> + dsl::p<ws> + dsl::p<column_def_list> + dsl::p<ws> + dsl::p<table_with_options>;
            }();
            static constexpr auto value = lexy::callback<CreateTable>(
                [](bool ine, TableName&& name, Pair<DynamicArray<ColumnDefinition>, Optional<CreateTable::PrimaryKey>>&& cols_pk, Optional<CreateTable::TableOptions>&& opts) -> CreateTable {
                    CreateTable ct;
                    ct.if_not_exists      = ine;
                    ct.name               = move(name);
                    ct.column_definitions = move(cols_pk.first);
                    ct.primary_key        = move(cols_pk.second);
                    if (opts) {
                        ct.options = move(*opts);
                    }
                    return ct;
                }
            );
        };

        struct column_definition_list {
            static constexpr auto rule  = dsl::list(dsl::p<column_definition_rule> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<ColumnDefinition>;
        };
        // CREATE TYPE fields: `( ',' field? )*` after the first, so empty entries are skipped
        struct type_field_list {
            static constexpr auto rule = dsl::list(
                dsl::peek_not(dsl::lit_c<')'>) >> dsl::p<col_leading_comma_opt> + dsl::p<column_definition_rule> + dsl::p<ws>,
                dsl::trailing_sep(dsl::lit_c<','> >> dsl::p<ws>)
            );
            static constexpr auto value = as_dyn_arr<ColumnDefinition>;
        };
        struct added_columns {
            static constexpr auto rule =
                dsl::parenthesized(dsl::p<ws> + dsl::p<column_definition_list> + dsl::p<ws>) | dsl::else_ >> dsl::p<column_definition_list>;
            static constexpr auto value = lexy::forward<DynamicArray<ColumnDefinition>>;
        };
        struct alter_table_add {
            static constexpr auto rule  = kw_add >> dsl::p<ws> + dsl::p<if_not_exists> + dsl::p<ws> + dsl::p<added_columns>;
            static constexpr auto value = lexy::callback<AlterTable>(
                [](bool if_not_exists, DynamicArray<ColumnDefinition>&& cols) -> AlterTable {
                    return {
                        .if_exists               = {},
                        .table                   = {},
                        .alter_table_instruction = AlterTable::AddColumnInstruction{.if_not_exists = if_not_exists, .column_definitions = move(cols)}
                    };
                }
            );
        };
        struct drop_column_list {
            static constexpr auto rule =
                dsl::parenthesized(dsl::p<ws> + dsl::p<column_name_list> + dsl::p<ws>) | dsl::else_ >> dsl::p<column_name_list>;
            static constexpr auto value = lexy::forward<DynamicArray<ColumnName>>;
        };
        struct alter_table_drop {
            static constexpr auto rule  = kw_drop >> dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<drop_column_list> + dsl::p<ws> + dsl::p<using_clause>;
            static constexpr auto value = lexy::callback<AlterTable>(
                [](bool if_exists, DynamicArray<ColumnName>&& cols, DynamicArray<UpdateParameter>&& params) -> AlterTable {
                    Optional<S64> timestamp_us;
                    for (const UpdateParameter& p : params) {
                        if (p.kind == UpdateParameter::Kind::TIMESTAMP && type_matches_tag<S64>(p.value)) {
                            timestamp_us = get<S64>(p.value);
                        }
                    }
                    return {
                        .if_exists               = {},
                        .table                   = {},
                        .alter_table_instruction = AlterTable::DropColumnInstruction{.if_exists = if_exists, .columns = move(cols), .timestamp_us = timestamp_us}
                    };
                }
            );
        };
        struct rename_pair {
            static constexpr auto rule  = dsl::p<column_name> + dsl::p<ws> + kw_to + dsl::p<ws> + dsl::p<column_name>;
            static constexpr auto value = lexy::construct<Pair<ColumnName, ColumnName>>;
        };
        struct rename_pairs_list {
            static constexpr auto rule  = dsl::list(dsl::p<rename_pair> + dsl::p<ws>, dsl::sep(kw_and >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<Pair<ColumnName, ColumnName>>;
        };
        struct alter_table_rename {
            static constexpr auto rule = [] {
                return kw_rename >> dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<rename_pairs_list>;
            }();
            static constexpr auto value = lexy::callback<AlterTable>(
                [](bool if_exists, DynamicArray<Pair<ColumnName, ColumnName>>&& pairs) -> AlterTable {
                    return {
                        .if_exists               = {},
                        .table                   = {},
                        .alter_table_instruction = AlterTable::RenameColumnInstruction{.if_exists = if_exists, .old_to_new_columns = move(pairs)}
                    };
                }
            );
        };
        struct alter_table_alter {
            static constexpr auto rule = [] {
                auto masked_with = kw_masked >> dsl::p<ws> + dsl::p<with_mask_function_or_default>;
                auto drop_mask   = kw_drop >> dsl::p<ws> + kw_masked;
                return kw_alter >> dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<column_name> + dsl::p<ws> + (masked_with | drop_mask);
            }();
            static constexpr auto value = lexy::callback<AlterTable>(
                [](bool if_exists, ColumnName&& col, ColumnMask&& mask) -> AlterTable {
                    return {
                        .if_exists               = {},
                        .table                   = {},
                        .alter_table_instruction = AlterTable::AlterColumnInstruction{.if_exists = if_exists, .column = move(col), .column_mask = move(mask)}
                    };
                },
                [](bool if_exists, ColumnName&& col) -> AlterTable {
                    return {
                        .if_exists               = {},
                        .table                   = {},
                        .alter_table_instruction = AlterTable::AlterColumnInstruction{.if_exists = if_exists, .column = move(col), .column_mask = {}}
                    };
                }
            );
        };
        struct alter_table_with {
            static constexpr auto rule  = dsl::p<with_options>;
            static constexpr auto value = lexy::callback<AlterTable>(
                [](Options&& opts) -> AlterTable {
                    return {.if_exists = {}, .table = {}, .alter_table_instruction = move(opts)};
                }
            );
        };
        struct alter_table_stmt {
            static constexpr auto rule = [] {
                auto key         = kw_alter + dsl::p<ws> + (kw_table | kw_columnfamily);
                auto instruction = dsl::p<alter_table_add> | dsl::p<alter_table_drop> | dsl::p<alter_table_rename> | dsl::p<alter_table_alter> | dsl::else_ >> dsl::p<alter_table_with>;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<table_name> + dsl::p<ws> + instruction;
            }();
            static constexpr auto value = lexy::callback<AlterTable>(
                [](bool ie, TableName&& tbl, AlterTable&& at) -> AlterTable {
                    at.if_exists = ie;
                    at.table     = move(tbl);
                    return move(at);
                }
            );
        };

        struct drop_table_stmt {
            static constexpr auto rule = [] {
                auto key = kw_drop + dsl::p<ws> + (kw_table | kw_columnfamily);
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<table_name>;
            }();
            static constexpr auto value = lexy::construct<DropTable>;
        };

        struct truncate_stmt {
            static constexpr auto rule = [] {
                auto opt_table = dsl::opt(dsl::peek(kw_table | kw_columnfamily) >> (kw_table | kw_columnfamily) + dsl::p<ws>);
                return dsl::peek(kw_truncate) >> kw_truncate + dsl::p<ws> + opt_table + dsl::p<table_name>;
            }();
            static constexpr auto value = lexy::callback<TruncateTable>(
                [](lexy::nullopt, TableName&& tbl) -> TruncateTable { return {.table = move(tbl)}; },
                [](TableName&& tbl) -> TruncateTable { return {.table = move(tbl)}; }
            );
        };

        struct create_index_stmt {
            struct opt_custom_kw : lexy::transparent_production {
                static constexpr auto rule  = dsl::opt(dsl::peek(kw_custom) >> kw_custom + dsl::p<ws>);
                static constexpr auto value = lexy::callback<bool>(
                    [](lexy::nullopt) { return false; },
                    []() { return true; }
                );
            };
            // Only consume an identifier as the index name when the token after it is ON.
            struct opt_index_name : lexy::transparent_production {
                static constexpr auto rule = dsl::opt(
                    dsl::peek(dsl::p<identifier> + dsl::p<ws> + kw_on) >> dsl::p<identifier>
                );
                static constexpr auto value = lexy::callback<Optional<AutoString8>>(
                    [](lexy::nullopt) -> Optional<AutoString8> { return {}; },
                    [](AutoString8&& name) -> Optional<AutoString8> { return move(name); }
                );
            };
            // Index column specifier: identifier or func(identifier) — returns (selector, col_name).
            struct index_col_spec : lexy::transparent_production {
                using Result               = Pair<Optional<AutoString8>, AutoString8>;
                static constexpr auto rule = [] {
                    auto fn_form = dsl::peek(dsl::p<any_unquoted_identifier> + dsl::p<ws> + dsl::lit_c<'('>) >> dsl::p<any_unquoted_identifier> + dsl::p<ws> + dsl::lit_c<'('> + dsl::p<ws> + dsl::p<identifier> + dsl::p<ws> + dsl::lit_c<')'>;
                    return fn_form | dsl::else_ >> dsl::p<identifier>;
                }();
                static constexpr auto value = lexy::callback<Result>(
                    [](AutoString8&& selector, AutoString8&& col_name) -> Result { return {Optional<AutoString8>{move(selector)}, move(col_name)}; },
                    [](AutoString8&& col_name) -> Result { return {Optional<AutoString8>{}, move(col_name)}; }
                );
            };

            static constexpr auto rule = [] {
                auto key_no_custom = kw_create + dsl::p<ws> + kw_index;
                auto key_custom    = kw_create + dsl::p<ws> + kw_custom + dsl::p<ws> + kw_index;
                auto cols          = dsl::parenthesized(dsl::p<ws> + dsl::p<index_col_spec> + dsl::p<ws>);
                return (dsl::peek(key_custom) | dsl::peek(key_no_custom)) >> kw_create + dsl::p<ws> + dsl::p<opt_custom_kw> + kw_index + dsl::p<ws> + dsl::p<if_not_exists> + dsl::p<ws> + dsl::p<opt_index_name> + dsl::p<ws> + kw_on + dsl::p<ws> + dsl::p<table_name> + dsl::p<ws> + cols;
            }();
            static constexpr auto value = lexy::callback<CreateIndex>(
                [](bool custom, bool if_not_exists, Optional<AutoString8>&& index_name, TableName&& table, Pair<Optional<AutoString8>, AutoString8>&& col_spec) -> CreateIndex {
                    return {.custom = custom, .if_not_exists = if_not_exists, .index_name = move(index_name), .table = move(table), .column_name = move(col_spec.second), .selector = move(col_spec.first)};
                }
            );
        };

        struct drop_index_stmt {
            static constexpr auto rule = [] {
                auto key = kw_drop + dsl::p<ws> + kw_index;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<table_name>;
            }();
            static constexpr auto value = lexy::construct<DropIndex>;
        };

        struct err_native_type_name {
            static constexpr auto name = "a user type cannot have the name of a native type";
        };
        struct create_type_stmt {
            static constexpr auto rule = [] {
                auto key         = kw_create + dsl::p<ws> + kw_type;
                auto native_name = dsl::peek(dsl::p<basic_type> + dsl::p<ws> + dsl::lit_c<'('>) >> dsl::error<err_native_type_name>;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_not_exists> + dsl::p<ws> + (native_name | dsl::else_ >> dsl::p<table_name>)+dsl::p<ws> + dsl::parenthesized(dsl::p<ws> + dsl::p<type_field_list> + dsl::p<ws>);
            }();
            static constexpr auto value = lexy::callback<CreateType>(
                [](bool if_not_exists, TableName&& name, DynamicArray<ColumnDefinition>&& fields) -> CreateType {
                    return {.if_not_exists = if_not_exists, .name = move(name), .fields = move(fields)};
                }
            );
        };

        struct drop_type_stmt {
            static constexpr auto rule = [] {
                auto key = kw_drop + dsl::p<ws> + kw_type;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<table_name>;
            }();
            static constexpr auto value = lexy::construct<DropType>;
        };

        struct alter_type_add {
            static constexpr auto rule  = kw_add >> dsl::p<ws> + dsl::p<column_definition_list>;
            static constexpr auto value = lexy::callback<AlterType::AddFieldInstruction>(
                [](DynamicArray<ColumnDefinition>&& fields) -> AlterType::AddFieldInstruction {
                    return {.fields = move(fields)};
                }
            );
        };
        struct alter_type_rename_pair {
            static constexpr auto rule  = dsl::p<column_name> + dsl::p<ws> + kw_to + dsl::p<ws> + dsl::p<column_name>;
            static constexpr auto value = lexy::construct<Pair<ColumnName, ColumnName>>;
        };
        struct alter_type_rename_list {
            static constexpr auto rule  = dsl::list(dsl::p<alter_type_rename_pair> + dsl::p<ws>, dsl::sep(kw_and >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<Pair<ColumnName, ColumnName>>;
        };
        struct alter_type_rename {
            static constexpr auto rule  = kw_rename >> dsl::p<ws> + dsl::p<alter_type_rename_list>;
            static constexpr auto value = lexy::callback<AlterType::RenameFieldInstruction>(
                [](DynamicArray<Pair<ColumnName, ColumnName>>&& pairs) -> AlterType::RenameFieldInstruction {
                    return {.old_to_new_fields = move(pairs)};
                }
            );
        };
        struct alter_type_stmt {
            static constexpr auto rule = [] {
                auto key         = kw_alter + dsl::p<ws> + kw_type;
                auto instruction = dsl::p<alter_type_add> | dsl::else_ >> dsl::p<alter_type_rename>;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<table_name> + dsl::p<ws> + instruction;
            }();
            static constexpr auto value = lexy::callback<AlterType>(
                [](TableName&& name, AlterType::AddFieldInstruction&& ins) -> AlterType {
                    return {.name = move(name), .instruction = move(ins)};
                },
                [](TableName&& name, AlterType::RenameFieldInstruction&& ins) -> AlterType {
                    return {.name = move(name), .instruction = move(ins)};
                }
            );
        };

        // ====================================================================
        // Data manipulation (DML)
        // ====================================================================

        struct insert_names_values {
            static constexpr auto rule = [] {
                auto names  = dsl::parenthesized(dsl::p<ws> + dsl::p<column_name_list> + dsl::p<ws>);
                auto values = dsl::parenthesized(dsl::p<ws> + dsl::p<term_args_list> + dsl::p<ws>);
                return names + dsl::p<ws> + kw_values + dsl::p<ws> + values;
            }();
            static constexpr auto value = lexy::construct<Insert::NamesValues>;
        };
        struct insert_positional_values {
            static constexpr auto rule = [] {
                auto values = dsl::parenthesized(dsl::p<ws> + dsl::p<term_args_list> + dsl::p<ws>);
                return kw_values >> dsl::p<ws> + values;
            }();
            static constexpr auto value = lexy::callback<Insert::NamesValues>(
                [](DynamicArray<Term>&& vals) -> Insert::NamesValues {
                    return {.names = {}, .values = move(vals)};
                }
            );
        };
        struct json_default_kind {
            struct null_default : lexy::transparent_production {
                static constexpr auto rule  = kw_null;
                static constexpr auto value = lexy::constant(Insert::JsonClause::Default::NUL);
            };
            struct unset_default : lexy::transparent_production {
                static constexpr auto rule  = kw_unset;
                static constexpr auto value = lexy::constant(Insert::JsonClause::Default::UNSET);
            };
            static constexpr auto rule  = dsl::p<null_default> | dsl::p<unset_default>;
            static constexpr auto value = lexy::forward<Insert::JsonClause::Default>;
        };
        struct insert_json {
            static constexpr auto rule = [] {
                auto default_clause = dsl::opt(kw_default >> dsl::p<ws> + dsl::p<json_default_kind>);
                auto value          = dsl::p<bind_marker> | dsl::else_ >> dsl::p<string_literal>;
                return kw_json >> dsl::p<ws> + value + dsl::p<ws> + default_clause;
            }();
            static constexpr auto value = lexy::callback<Insert::JsonClause>(
                [](AutoString8&& json, lexy::nullopt) -> Insert::JsonClause {
                    return {.value = Term{.value = Literal{.value = move(json)}}, .default_ = Insert::JsonClause::Default::NUL};
                },
                [](AutoString8&& json, Insert::JsonClause::Default d) -> Insert::JsonClause {
                    return {.value = Term{.value = Literal{.value = move(json)}}, .default_ = d};
                },
                [](Term&& marker, lexy::nullopt) -> Insert::JsonClause {
                    return {.value = move(marker), .default_ = Insert::JsonClause::Default::NUL};
                },
                [](Term&& marker, Insert::JsonClause::Default d) -> Insert::JsonClause {
                    return {.value = move(marker), .default_ = d};
                }
            );
        };
        struct insert_stmt {
            static constexpr auto rule = [] {
                auto key    = kw_insert + dsl::p<ws> + kw_into;
                auto clause = dsl::p<insert_json> | dsl::p<insert_names_values> | dsl::p<insert_positional_values>;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<table_name> + dsl::p<ws> + clause + dsl::p<ws> + dsl::p<if_not_exists> + dsl::p<ws> + dsl::p<using_clause>;
            }();
            static constexpr auto value = lexy::construct<Insert>;
        };

        // `c += x` is `c = c + x`
        struct compound_operator {
            struct add : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT("+=");
                static constexpr auto value = lexy::constant(ArithmeticOperator::plus);
            };
            struct subtract : lexy::transparent_production {
                static constexpr auto rule  = LEXY_LIT("-=");
                static constexpr auto value = lexy::constant(ArithmeticOperator::minus);
            };
            static constexpr auto rule  = dsl::p<add> | dsl::p<subtract>;
            static constexpr auto value = lexy::forward<ArithmeticOperator>;
        };
        struct assignment_rule {
            static constexpr auto rule = [] {
                auto assigns = dsl::lit_c<'='> >> dsl::p<ws> + dsl::p<term_with_identifiers_expr>;
                return dsl::p<simple_selection_rule> + dsl::p<ws> + (assigns | dsl::p<compound_operator> >> dsl::p<ws> + dsl::p<term_with_identifiers_expr>);
            }();
            static constexpr auto value = lexy::callback<Update::Assignment>(
                [](SimpleSelection&& target, TermWithIdentifiers&& value) -> Update::Assignment {
                    return {.target = move(target), .value = move(value)};
                },
                [](SimpleSelection&& target, ArithmeticOperator op, TermWithIdentifiers&& value) -> Update::Assignment {
                    TOIBinaryArithmetic sum{TermWithIdentifiers{AutoString8(target.column.identifier)}, op, move(value)};
                    return {.target = move(target), .value = TermWithIdentifiers{TOIArithmeticOperation{.value = move(sum)}}};
                }
            );
        };
        struct assignment_list {
            static constexpr auto rule  = dsl::list(dsl::p<assignment_rule> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<Update::Assignment>;
        };
        struct opt_if_clause {
            static constexpr auto rule  = dsl::opt(dsl::p<if_clause>);
            static constexpr auto value = lexy::callback<Optional<IfClause>>(
                [](lexy::nullopt) -> Optional<IfClause> { return {}; },
                [](IfClause&& ifc) -> Optional<IfClause> { return move(ifc); }
            );
        };
        struct update_stmt {
            static constexpr auto rule = [] {
                auto key = kw_update;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<table_name> + dsl::p<ws> + dsl::p<using_clause> + dsl::p<ws> + kw_set + dsl::p<ws> + dsl::p<assignment_list> + dsl::p<ws> + dsl::p<where_clause> + dsl::p<ws> + dsl::p<opt_if_clause>;
            }();
            static constexpr auto value = lexy::construct<Update>;
        };

        struct simple_selection_list {
            static constexpr auto rule  = dsl::list(dsl::p<simple_selection_rule> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<SimpleSelection>;
        };
        struct delete_selections {
            static constexpr auto rule = [] {
                return dsl::opt(dsl::peek_not(kw_from) >> dsl::p<simple_selection_list>);
            }();
            static constexpr auto value = lexy::callback<DynamicArray<SimpleSelection>>(
                [](lexy::nullopt) -> DynamicArray<SimpleSelection> { return {}; },
                [](DynamicArray<SimpleSelection>&& sels) -> DynamicArray<SimpleSelection> { return move(sels); }
            );
        };
        struct delete_stmt {
            static constexpr auto rule = [] {
                auto key = kw_delete;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<delete_selections> + dsl::p<ws> + kw_from + dsl::p<ws> + dsl::p<table_name> + dsl::p<ws> + dsl::p<using_clause> + dsl::p<ws> + dsl::p<where_clause> + dsl::p<ws> + dsl::p<opt_if_clause>;
            }();
            static constexpr auto value = lexy::construct<Delete>;
        };

        struct batch_kind {
            struct logged : lexy::transparent_production {
                static constexpr auto rule  = kw_logged;
                static constexpr auto value = lexy::constant(Batch::Kind::LOGGED);
            };
            struct unlogged : lexy::transparent_production {
                static constexpr auto rule  = kw_unlogged;
                static constexpr auto value = lexy::constant(Batch::Kind::UNLOGGED);
            };
            struct counter : lexy::transparent_production {
                static constexpr auto rule  = kw_counter;
                static constexpr auto value = lexy::constant(Batch::Kind::COUNTER);
            };
            static constexpr auto rule  = dsl::opt(dsl::p<unlogged> | dsl::p<counter> | dsl::p<logged>);
            static constexpr auto value = lexy::callback<Batch::Kind>(
                // @note defaults to LOGGED
                [](lexy::nullopt) { return Batch::Kind::LOGGED; },
                [](Batch::Kind k) { return k; }
            );
        };
        struct batch_modification {
            static constexpr auto rule  = (dsl::p<insert_stmt> | dsl::p<update_stmt> | dsl::p<delete_stmt>)+dsl::p<ws> + dsl::opt(dsl::lit_c<';'>);
            static constexpr auto value = lexy::callback<Batch::ModificationStatement>(
                [](Insert&& s) -> Batch::ModificationStatement { return {.value = move(s)}; },
                [](Insert&& s, lexy::nullopt) -> Batch::ModificationStatement { return {.value = move(s)}; },
                [](Update&& s) -> Batch::ModificationStatement { return {.value = move(s)}; },
                [](Update&& s, lexy::nullopt) -> Batch::ModificationStatement { return {.value = move(s)}; },
                [](Delete&& s) -> Batch::ModificationStatement { return {.value = move(s)}; },
                [](Delete&& s, lexy::nullopt) -> Batch::ModificationStatement { return {.value = move(s)}; }
            );
        };
        struct batch_modifications_inner {
            static constexpr auto rule  = dsl::list(dsl::peek_not(dsl::p<ws> + kw_apply) >> dsl::p<ws> + dsl::p<batch_modification>);
            static constexpr auto value = as_dyn_arr<Batch::ModificationStatement>;
        };
        struct batch_modifications_list {
            static constexpr auto rule = dsl::opt(
                dsl::peek_not(dsl::p<ws> + kw_apply) >> dsl::p<batch_modifications_inner>
            );
            static constexpr auto value = lexy::callback<DynamicArray<Batch::ModificationStatement>>(
                [](lexy::nullopt) -> DynamicArray<Batch::ModificationStatement> { return {}; },
                [](DynamicArray<Batch::ModificationStatement>&& stmts) -> DynamicArray<Batch::ModificationStatement> { return move(stmts); }
            );
        };
        struct batch_stmt {
            static constexpr auto rule = [] {
                auto key = kw_begin;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<batch_kind> + dsl::p<ws> + kw_batch + dsl::p<ws> + dsl::p<using_clause> + dsl::p<ws> + dsl::p<batch_modifications_list> + dsl::p<ws> + kw_apply + dsl::p<ws> + kw_batch;
            }();
            static constexpr auto value = lexy::construct<Batch>;
        };

        // ====================================================================
        // Queries
        // ====================================================================
        struct selector_expr;
        struct count_selector {
            static constexpr auto rule = [] {
                auto star = kw_count + dsl::p<ws> + dsl::lit_c<'('> + dsl::p<ws> + dsl::lit_c<'*'>;
                return dsl::peek(star) >> star + dsl::p<ws> + dsl::lit_c<')'>;
            }();
            static constexpr auto value = lexy::callback<Select::Selector>(
                []() -> Select::Selector { return {.value = Select::Count{}}; }
            );
        };
        struct cast_selector {
            static constexpr auto rule  = kw_cast >> dsl::p<ws> + dsl::lit_c<'('> + dsl::p<ws> + dsl::recurse<selector_expr> + dsl::p<ws> + kw_as + dsl::p<ws> + dsl::p<data_type> + dsl::p<ws> + dsl::lit_c<')'>;
            static constexpr auto value = lexy::callback<Select::Selector>(
                [](Select::Selector&& sel, type::ast::Type type) -> Select::Selector {
                    return {
                        .value = Select::Cast{.column = move(sel), .to = move(type)}
                    };
                }
            );
        };
        struct selector_args_list {
            static constexpr auto rule  = dsl::list(dsl::recurse<selector_expr> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<Select::Selector>;
        };
        struct function_selector {
            static constexpr auto rule = [] {
                auto args     = dsl::opt(dsl::peek_not(dsl::lit_c<')'>) >> dsl::p<selector_args_list>);
                auto id_paren = dsl::peek(dsl::p<function_name> + dsl::p<ws> + dsl::lit_c<'('>);
                return id_paren >> dsl::p<function_name> + dsl::p<ws> + dsl::lit_c<'('> + dsl::p<ws> + args + dsl::p<ws> + dsl::lit_c<')'>;
            }();
            static constexpr auto value = lexy::callback<Select::Selector>(
                [](AutoString8&& name, lexy::nullopt) -> Select::Selector {
                    return {
                        .value = Select::Function{.function_name = move(name), .arguments = {}}
                    };
                },
                [](AutoString8&& name, DynamicArray<Select::Selector>&& args) -> Select::Selector {
                    return {
                        .value = Select::Function{.function_name = move(name), .arguments = move(args)}
                    };
                }
            );
        };
        struct column_selector {
            static constexpr auto rule  = dsl::p<column_name>;
            static constexpr auto value = lexy::construct<Select::Selector>;
        };
        struct term_selector {
            static constexpr auto rule = [] {
                auto bind  = dsl::p<bind_marker>;
                auto curly = dsl::p<curly_literal>;
                auto list  = dsl::p<list_literal>;
                auto cnst  = dsl::p<constant_term>;
                return bind | curly | list | cnst;
            }();
            static constexpr auto value = lexy::callback<Select::Selector>(
                [](Term&& t) -> Select::Selector { return {.value = move(t)}; }
            );
        };
        // `(selector)`, or a tuple of several; a tuple of terms is a term
        struct tuple_or_paren_selector {
            static constexpr auto rule  = dsl::lit_c<'('> >> dsl::p<ws> + dsl::p<selector_args_list> + dsl::p<ws> + dsl::lit_c<')'>;
            static constexpr auto value = lexy::callback<Select::Selector>(
                [](DynamicArray<Select::Selector>&& elements) -> Select::Selector {
                    if (elements.length == 1) {
                        elements[0].parentheses = U8(min(U32(elements[0].parentheses) + 1, U32(MAX_U8)));
                        return move(elements[0]);
                    }
                    TupleLiteral terms;
                    for (Select::Selector& element : elements) {
                        if (!type_matches_tag<Term>(element.value)) {
                            return {.value = Select::Tuple{.elements = move(elements)}};
                        }
                    }
                    for (Select::Selector& element : elements) {
                        push_back(terms.elements, move(get<Term>(element.value)));
                    }
                    return {.value = Term{.value = move(terms)}};
                }
            );
        };
        static Select::Selector negate_selector(Select::Selector&& operand) {
            // @note `-1` is a constant, unlike `-(1)`
            if (operand.parentheses == 0 && type_matches_tag<Term>(operand.value) && type_matches_tag<Literal>(get<Term>(operand.value).value)) {
                return {.value = Term{.value = ArithmeticOperation{.value = UnaryMinusArithmeticOperation{move(get<Term>(operand.value))}}}};
            }
            return {.value = Select::Negation{.operand = move(operand)}};
        }
        struct selector_primary;
        struct negated_selector {
            static constexpr auto rule  = dsl::recurse<selector_primary>;
            static constexpr auto value = lexy::callback<Select::Selector>([](Select::Selector&& s) { return negate_selector(move(s)); });
        };
        struct hinted_selector {
            static constexpr auto rule  = dsl::lit_c<'-'> >> dsl::p<ws> + dsl::p<negated_selector> | dsl::else_ >> dsl::recurse<selector_primary>;
            static constexpr auto value = lexy::forward<Select::Selector>;
        };
        struct type_hint_selector {
            static constexpr auto rule  = dsl::p<type_hint> >> dsl::p<hinted_selector>;
            static constexpr auto value = lexy::callback<Select::Selector>(
                [](type::ast::Type type, Select::Selector&& operand) -> Select::Selector {
                    if (!type_matches_tag<Term>(operand.value)) {
                        return {
                            .value = Select::Hint{.type = move(type), .operand = move(operand)}
                        };
                    }
                    Term& term       = get<Term>(operand.value);
                    term.parentheses = U8(min(U32(term.parentheses) + operand.parentheses, U32(MAX_U8)));
                    return {.value = Term{.value = TypeHint{move(type), move(term)}}};
                }
            );
        };
        struct selector_primary {
            static constexpr auto rule  = dsl::p<count_selector> | dsl::p<cast_selector> | dsl::p<function_selector> | dsl::p<term_selector> | dsl::p<type_hint_selector> | dsl::p<tuple_or_paren_selector> | dsl::p<column_selector>;
            static constexpr auto value = lexy::forward<Select::Selector>;
        };
        struct SelectorPostfix {
            Optional<AutoString8> field;
            Optional<Term>        from;
            Optional<Term>        to;
            bool                  slice = false;
        };
        struct selector_field {
            static constexpr auto rule  = dsl::lit_c<'.'> >> dsl::p<ws> + dsl::p<identifier>;
            static constexpr auto value = lexy::callback<SelectorPostfix>(
                [](AutoString8&& name) -> SelectorPostfix { return {.field = move(name), .from = {}, .to = {}, .slice = false}; }
            );
        };
        struct selector_slice_end {
            static constexpr auto rule  = LEXY_LIT("..") >> dsl::p<ws> + dsl::opt(dsl::peek_not(dsl::lit_c<']'>) >> dsl::recurse<term_expr>);
            static constexpr auto value = lexy::callback<Optional<Term>>(
                [](lexy::nullopt) -> Optional<Term> { return {}; },
                [](Term&& t) -> Optional<Term> { return move(t); }
            );
        };
        struct selector_subscript {
            static constexpr auto rule = [] {
                auto from = dsl::opt(dsl::peek_not(LEXY_LIT("..")) >> dsl::recurse<term_expr>);
                return dsl::lit_c<'['> >> dsl::p<ws> + from + dsl::p<ws> + dsl::opt(dsl::p<selector_slice_end>) + dsl::p<ws> + dsl::lit_c<']'>;
            }();
            static constexpr auto value = lexy::callback<SelectorPostfix>(
                [](lexy::nullopt, lexy::nullopt) -> SelectorPostfix { return {.field = {}, .from = {}, .to = {}, .slice = true}; },
                [](lexy::nullopt, Optional<Term>&& to) -> SelectorPostfix { return {.field = {}, .from = {}, .to = move(to), .slice = true}; },
                [](Term&& from, lexy::nullopt) -> SelectorPostfix { return {.field = {}, .from = move(from), .to = {}, .slice = false}; },
                [](Term&& from, Optional<Term>&& to) -> SelectorPostfix { return {.field = {}, .from = move(from), .to = move(to), .slice = true}; }
            );
        };
        struct selector_postfix {
            static constexpr auto rule  = dsl::p<selector_field> | dsl::p<selector_subscript>;
            static constexpr auto value = lexy::forward<SelectorPostfix>;
        };
        struct selector_postfix_list {
            static constexpr auto rule  = dsl::list(dsl::p<selector_postfix> >> dsl::p<ws>);
            static constexpr auto value = as_dyn_arr<SelectorPostfix>;
        };
        struct selector_operand {
            static constexpr auto rule  = dsl::p<selector_primary> + dsl::p<ws> + dsl::opt(dsl::peek(dsl::lit_c<'.'> / dsl::lit_c<'['>) >> dsl::p<selector_postfix_list>);
            static constexpr auto value = lexy::callback<Select::Selector>(
                [](Select::Selector&& sel, lexy::nullopt) -> Select::Selector { return move(sel); },
                [](Select::Selector&& sel, DynamicArray<SelectorPostfix>&& postfixes) -> Select::Selector {
                    for (auto& p : postfixes) {
                        if (p.field) {
                            sel = Select::Selector{
                                .value = Select::Field{.base = move(sel), .field = move(*p.field)}
                            };
                        } else {
                            sel = Select::Selector{
                                .value = Select::Element{.base = move(sel), .from = move(p.from), .to = move(p.to), .slice = p.slice}
                            };
                        }
                    }
                    return move(sel);
                }
            );
        };
        static Select::Selector arithmetic_selector(Select::Selector&& lhs, ArithmeticOperator op, Select::Selector&& rhs) {
            return {
                .value = Select::Arithmetic{.lhs = move(lhs), .op = op, .rhs = move(rhs)}
            };
        }
        struct selector_expr : lexy::expression_production {
            static constexpr auto whitespace = space_or_comment;
            static constexpr auto atom       = dsl::p<selector_operand>;

            struct negate : dsl::prefix_op {
                static constexpr auto op = op_neg;
                using operand            = dsl::atom;
            };
            struct mul_div : dsl::infix_op_left {
                static constexpr auto op = op_times / op_div / op_mod;
                using operand            = negate;
            };
            struct add_sub : dsl::infix_op_left {
                static constexpr auto op = op_plus / op_minus;
                using operand            = mul_div;
            };
            using operation = add_sub;

            using Selector              = Select::Selector;
            static constexpr auto value = lexy::callback<Selector>(
                [](Selector&& s) -> Selector { return move(s); },
                [](Selector&& lhs, lexy::op<op_plus>, Selector&& rhs) -> Selector { return arithmetic_selector(move(lhs), ArithmeticOperator::plus, move(rhs)); },
                [](Selector&& lhs, lexy::op<op_minus>, Selector&& rhs) -> Selector { return arithmetic_selector(move(lhs), ArithmeticOperator::minus, move(rhs)); },
                [](Selector&& lhs, lexy::op<op_times>, Selector&& rhs) -> Selector { return arithmetic_selector(move(lhs), ArithmeticOperator::times, move(rhs)); },
                [](Selector&& lhs, lexy::op<op_div>, Selector&& rhs) -> Selector { return arithmetic_selector(move(lhs), ArithmeticOperator::divide, move(rhs)); },
                [](Selector&& lhs, lexy::op<op_mod>, Selector&& rhs) -> Selector { return arithmetic_selector(move(lhs), ArithmeticOperator::mod, move(rhs)); },
                [](lexy::op<op_neg>, Selector&& s) -> Selector { return negate_selector(move(s)); }
            );
        };
        struct select_column {
            static constexpr auto rule = [] {
                return dsl::p<selector_expr> + dsl::p<ws> + dsl::opt(kw_as >> dsl::p<ws> + dsl::p<identifier>);
            }();
            static constexpr auto value = lexy::callback<Select::SelectColumn>(
                [](Select::Selector&& sel, lexy::nullopt) -> Select::SelectColumn { return {.column = move(sel), .as = {}}; },
                [](Select::Selector&& sel, AutoString8&& alias) -> Select::SelectColumn { return {.column = move(sel), .as = move(alias)}; }
            );
        };
        struct select_columns_list {
            static constexpr auto rule  = dsl::list(dsl::p<select_column> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<Select::SelectColumn>;
        };
        struct select_clause {
            struct star : lexy::transparent_production {
                static constexpr auto rule  = dsl::lit_c<'*'>;
                static constexpr auto value = lexy::construct<Select::SelectClause>;
            };
            struct columns {
                static constexpr auto rule  = dsl::p<select_columns_list>;
                static constexpr auto value = lexy::construct<Select::SelectClause>;
            };
            static constexpr auto rule  = dsl::p<star> | dsl::else_ >> dsl::p<columns>;
            static constexpr auto value = lexy::forward<Select::SelectClause>;
        };
        struct order_by_el {
            static constexpr auto rule  = (dsl::member<&Select::ColumnOrderBy::column> = dsl::p<column_name>)+dsl::p<ws> + (dsl::member<&Select::ColumnOrderBy::sort> = dsl::p<sort_order>);
            static constexpr auto value = lexy::as_aggregate<Select::ColumnOrderBy>;
        };
        struct order_by_list {
            static constexpr auto rule  = dsl::list(dsl::p<order_by_el> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<Select::ColumnOrderBy>;
        };
        struct order_by_clause {
            static constexpr auto rule = [] {
                return kw_order >> dsl::p<ws> + kw_by + dsl::p<ws> + dsl::p<order_by_list>;
            }();
            static constexpr auto value = lexy::construct<Select::OrderByClause>;
        };
        struct group_by_clause {
            static constexpr auto rule = [] {
                return kw_group >> dsl::p<ws> + kw_by + dsl::p<ws> + dsl::p<column_name_list>;
            }();
            static constexpr auto value = lexy::construct<Select::GroupByClause>;
        };
        struct limit_value {
            static constexpr auto rule  = dsl::p<bind_marker> | dsl::p<integer_literal>;
            static constexpr auto value = lexy::callback<Select::Limit>(
                [](Term&& t) -> Select::Limit { return Select::Limit{get<BindMarker>(t.value)}; },
                [](S64 val) -> Select::Limit { return Select::Limit{val}; }
            );
        };
        struct per_partition_limit_value {
            static constexpr auto rule  = dsl::p<bind_marker> | dsl::p<integer_literal>;
            static constexpr auto value = lexy::callback<Select::PerPartitionLimit>(
                [](Term&& t) -> Select::PerPartitionLimit { return Select::PerPartitionLimit{get<BindMarker>(t.value)}; },
                [](S64 val) -> Select::PerPartitionLimit { return Select::PerPartitionLimit{val}; }
            );
        };
        struct allow_filtering_clause {
            static constexpr auto rule = [] {
                auto key = kw_allow + dsl::p<ws> + kw_filtering;
                return dsl::opt(dsl::peek(key) >> key);
            }();
            static constexpr auto value = lexy::callback<bool>(
                [](lexy::nullopt) { return false; },
                []() { return true; }
            );
        };
        // @note json/distinct are column names, not modifiers, when immediately followed by ','
        struct select_json {
            static constexpr auto rule  = dsl::opt(dsl::peek(kw_json + dsl::peek_not(dsl::lit_c<','>)) >> kw_json);
            static constexpr auto value = lexy::callback<bool>(
                [](lexy::nullopt) { return false; },
                []() { return true; }
            );
        };
        struct select_distinct {
            static constexpr auto rule  = dsl::opt(dsl::peek(kw_distinct + dsl::peek_not(dsl::lit_c<','>)) >> kw_distinct);
            static constexpr auto value = select_json::value;
        };
        struct select_stmt {
            static constexpr auto rule = [] {
                auto key = kw_select;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<select_json> + dsl::p<ws> + dsl::p<select_distinct> + dsl::p<ws> + dsl::p<select_clause> + dsl::p<ws> + kw_from + dsl::p<ws> + dsl::p<table_name> + dsl::p<ws> + dsl::opt(dsl::p<where_clause>) + dsl::p<ws> + dsl::opt(dsl::p<group_by_clause>) + dsl::p<ws> + dsl::opt(dsl::p<order_by_clause>) + dsl::p<ws> + dsl::opt(kw_per >> dsl::p<ws> + kw_partition + dsl::p<ws> + kw_limit + dsl::p<ws> + dsl::p<per_partition_limit_value>) + dsl::p<ws> + dsl::opt(kw_limit >> dsl::p<ws> + dsl::p<limit_value>) + dsl::p<ws> + dsl::p<allow_filtering_clause>;
            }();
            static constexpr auto value = lexy::callback<Select>(
                [](bool json, bool distinct, Select::SelectClause&& sel, TableName&& from,
                   auto&&... rest) -> Select {
                    Select s;
                    s.json     = json;
                    s.distinct = distinct;
                    s.select   = move(sel);
                    s.from     = move(from);

                    auto process = [&](auto&& arg) {
                        using T = Decay<decltype(arg)>;
                        if constexpr (SameAs<T, WhereClause>) {
                            s.where = move(arg);
                        } else if constexpr (SameAs<T, Select::GroupByClause>) {
                            s.group_by = move(arg);
                        } else if constexpr (SameAs<T, Select::OrderByClause>) {
                            s.order_by = move(arg);
                        } else if constexpr (SameAs<T, Select::PerPartitionLimit>) {
                            s.per_partition_limit = move(arg);
                        } else if constexpr (SameAs<T, Select::Limit>) {
                            s.limit = move(arg);
                        } else if constexpr (SameAs<T, bool>) {
                            s.allow_filtering = arg;
                        }
                    };
                    (process(rest), ...);
                    return s;
                }
            );
        };

        // ====================================================================
        // top-level
        // ====================================================================
        // ====================================================================
        // roles and permissions
        // ====================================================================
        constexpr auto word_end        = dsl::peek_not(dsl::ascii::alpha_digit_underscore);
        constexpr auto w_role          = LEXY_LIT_CI("role") + word_end;
        constexpr auto w_roles         = LEXY_LIT_CI("roles") + word_end;
        constexpr auto w_user          = LEXY_LIT_CI("user") + word_end;
        constexpr auto w_users         = LEXY_LIT_CI("users") + word_end;
        constexpr auto w_with          = LEXY_LIT_CI("with") + word_end;
        constexpr auto w_and           = LEXY_LIT_CI("and") + word_end;
        constexpr auto w_password      = LEXY_LIT_CI("password") + word_end;
        constexpr auto w_hashed        = LEXY_LIT_CI("hashed") + word_end;
        constexpr auto w_login         = LEXY_LIT_CI("login") + word_end;
        constexpr auto w_superuser     = LEXY_LIT_CI("superuser") + word_end;
        constexpr auto w_nosuperuser   = LEXY_LIT_CI("nosuperuser") + word_end;
        constexpr auto w_options       = LEXY_LIT_CI("options") + word_end;
        constexpr auto w_access        = LEXY_LIT_CI("access") + word_end;
        constexpr auto w_to            = LEXY_LIT_CI("to") + word_end;
        constexpr auto w_from          = LEXY_LIT_CI("from") + word_end;
        constexpr auto w_all           = LEXY_LIT_CI("all") + word_end;
        constexpr auto w_datacenters   = LEXY_LIT_CI("datacenters") + word_end;
        constexpr auto w_grant         = LEXY_LIT_CI("grant") + word_end;
        constexpr auto w_revoke        = LEXY_LIT_CI("revoke") + word_end;
        constexpr auto w_list          = LEXY_LIT_CI("list") + word_end;
        constexpr auto w_of            = LEXY_LIT_CI("of") + word_end;
        constexpr auto w_on            = LEXY_LIT_CI("on") + word_end;
        constexpr auto w_in            = LEXY_LIT_CI("in") + word_end;
        constexpr auto w_norecursive   = LEXY_LIT_CI("norecursive") + word_end;
        constexpr auto w_permission    = LEXY_LIT_CI("permission") + word_end;
        constexpr auto w_permissions   = LEXY_LIT_CI("permissions") + word_end;
        constexpr auto w_keyspace      = LEXY_LIT_CI("keyspace") + word_end;
        constexpr auto w_keyspaces     = LEXY_LIT_CI("keyspaces") + word_end;
        constexpr auto w_table         = LEXY_LIT_CI("table") + word_end;
        constexpr auto w_function      = LEXY_LIT_CI("function") + word_end;
        constexpr auto w_functions     = LEXY_LIT_CI("functions") + word_end;
        constexpr auto w_create        = LEXY_LIT_CI("create") + word_end;
        constexpr auto w_alter         = LEXY_LIT_CI("alter") + word_end;
        constexpr auto w_drop          = LEXY_LIT_CI("drop") + word_end;
        constexpr auto w_select        = LEXY_LIT_CI("select") + word_end;
        constexpr auto w_select_masked = LEXY_LIT_CI("select_masked") + word_end;
        constexpr auto w_modify        = LEXY_LIT_CI("modify") + word_end;
        constexpr auto w_authorize     = LEXY_LIT_CI("authorize") + word_end;
        constexpr auto w_describe      = LEXY_LIT_CI("describe") + word_end;
        constexpr auto w_execute       = LEXY_LIT_CI("execute") + word_end;
        constexpr auto w_unmask        = LEXY_LIT_CI("unmask") + word_end;

        // a role's name: an identifier, a quoted name, or a string constant
        struct role_name {
            static constexpr auto rule  = dsl::p<quoted_identifier> | dsl::peek(dsl::lit_c<'\''>) >> dsl::p<string_literal> | dsl::peek(LEXY_LIT("$$")) >> dsl::p<dollar_string_literal> | dsl::p<unquoted_identifier>;
            static constexpr auto value = lexy::forward<AutoString8>;
        };

        // a user's name, which may not be a quoted name
        struct user_name {
            static constexpr auto rule  = dsl::peek(dsl::lit_c<'\''>) >> dsl::p<string_literal> | dsl::peek(LEXY_LIT("$$")) >> dsl::p<dollar_string_literal> | dsl::p<unquoted_identifier>;
            static constexpr auto value = lexy::forward<AutoString8>;
        };

        struct string_constant {
            static constexpr auto rule  = dsl::peek(dsl::lit_c<'\''>) >> dsl::p<string_literal> | dsl::peek(LEXY_LIT("$$")) >> dsl::p<dollar_string_literal>;
            static constexpr auto value = lexy::forward<AutoString8>;
        };

        struct role_option {
            struct password {
                static constexpr auto rule  = dsl::peek(w_password) >> w_password + dsl::p<ws> + dsl::lit_c<'='> + dsl::p<ws> + dsl::p<string_constant>;
                static constexpr auto value = lexy::callback<RoleOption>([](AutoString8&& text) { return RoleOption{.kind = RoleOption::Kind::Password, .text = move(text), .flag = false}; });
            };
            struct hashed_password {
                static constexpr auto rule  = dsl::peek(w_hashed) >> w_hashed + dsl::p<ws> + w_password + dsl::p<ws> + dsl::lit_c<'='> + dsl::p<ws> + dsl::p<string_constant>;
                static constexpr auto value = lexy::callback<RoleOption>([](AutoString8&& text) { return RoleOption{.kind = RoleOption::Kind::HashedPassword, .text = move(text), .flag = false}; });
            };
            struct login {
                static constexpr auto rule  = dsl::peek(w_login) >> w_login + dsl::p<ws> + dsl::lit_c<'='> + dsl::p<ws> + dsl::p<boolean_literal>;
                static constexpr auto value = lexy::callback<RoleOption>([](bool flag) { return RoleOption{.kind = RoleOption::Kind::Login, .text = {}, .flag = flag}; });
            };
            struct superuser {
                static constexpr auto rule  = dsl::peek(w_superuser) >> w_superuser + dsl::p<ws> + dsl::lit_c<'='> + dsl::p<ws> + dsl::p<boolean_literal>;
                static constexpr auto value = lexy::callback<RoleOption>([](bool flag) { return RoleOption{.kind = RoleOption::Kind::Superuser, .text = {}, .flag = flag}; });
            };
            struct options {
                static constexpr auto rule = [] {
                    auto entries = dsl::opt(dsl::peek_not(dsl::lit_c<'}'>) >> dsl::p<map_literal_inner>);
                    return dsl::peek(w_options) >> w_options + dsl::p<ws> + dsl::lit_c<'='> + dsl::p<ws> + dsl::lit_c<'{'> + dsl::p<ws> + entries + dsl::p<ws> + dsl::lit_c<'}'>;
                }();
                static constexpr auto value = lexy::callback<RoleOption>(
                    [](lexy::nullopt) { return RoleOption{.kind = RoleOption::Kind::Options, .text = {}, .flag = false}; },
                    [](DynamicArray<Pair<Term, Term>>&&) { return RoleOption{.kind = RoleOption::Kind::Options, .text = {}, .flag = false}; }
                );
            };
            // @note accepted and ignored: one node has one datacenter
            struct access {
                static constexpr auto rule = [] {
                    auto all     = dsl::peek(w_all) >> w_all + dsl::p<ws> + w_datacenters;
                    auto entries = dsl::opt(dsl::peek_not(dsl::lit_c<'}'>) >> dsl::p<set_literal_inner>);
                    auto some    = dsl::peek(w_datacenters) >> w_datacenters + dsl::p<ws> + dsl::lit_c<'{'> + dsl::p<ws> + entries + dsl::p<ws> + dsl::lit_c<'}'>;
                    return dsl::peek(w_access) >> w_access + dsl::p<ws> + w_to + dsl::p<ws> + (all | some);
                }();
                static constexpr auto value = lexy::callback<RoleOption>(
                    []() { return RoleOption{.kind = RoleOption::Kind::Access, .text = {}, .flag = false}; },
                    [](lexy::nullopt) { return RoleOption{.kind = RoleOption::Kind::Access, .text = {}, .flag = false}; },
                    [](DynamicArray<Term>&&) { return RoleOption{.kind = RoleOption::Kind::Access, .text = {}, .flag = false}; }
                );
            };
            static constexpr auto rule  = dsl::p<password> | dsl::p<hashed_password> | dsl::p<login> | dsl::p<superuser> | dsl::p<options> | dsl::p<access>;
            static constexpr auto value = lexy::forward<RoleOption>;
        };

        struct role_option_list {
            static constexpr auto rule  = dsl::list(dsl::p<role_option> + dsl::p<ws>, dsl::sep(dsl::peek(w_and) >> w_and + dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<RoleOption>;
        };

        struct role_with {
            static constexpr auto rule  = dsl::opt(dsl::peek(w_with) >> w_with + dsl::p<ws> + dsl::p<role_option_list>);
            static constexpr auto value = lexy::callback<DynamicArray<RoleOption>>(
                [](lexy::nullopt) { return DynamicArray<RoleOption>{}; },
                [](DynamicArray<RoleOption>&& options) { return move(options); }
            );
        };

        // `[WITH [HASHED] PASSWORD 'p'] [SUPERUSER | NOSUPERUSER]`, the options of a USER statement
        struct user_options {
            struct hashed {
                static constexpr auto rule  = dsl::peek(w_hashed) >> w_hashed + dsl::p<ws> + w_password + dsl::p<ws> + dsl::p<string_constant>;
                static constexpr auto value = lexy::callback<RoleOption>([](AutoString8&& text) { return RoleOption{.kind = RoleOption::Kind::HashedPassword, .text = move(text), .flag = false}; });
            };
            struct plain {
                static constexpr auto rule  = dsl::peek(w_password) >> w_password + dsl::p<ws> + dsl::p<string_constant>;
                static constexpr auto value = lexy::callback<RoleOption>([](AutoString8&& text) { return RoleOption{.kind = RoleOption::Kind::Password, .text = move(text), .flag = false}; });
            };
            struct password {
                static constexpr auto rule  = dsl::opt(dsl::peek(w_with) >> w_with + dsl::p<ws> + (dsl::p<hashed> | dsl::p<plain>));
                static constexpr auto value = lexy::callback<Optional<RoleOption>>(
                    [](lexy::nullopt) { return Optional<RoleOption>{}; },
                    [](RoleOption&& option) { return Optional<RoleOption>{move(option)}; }
                );
            };
            struct superuser {
                struct yes : lexy::transparent_production {
                    static constexpr auto rule  = w_superuser;
                    static constexpr auto value = lexy::constant(true);
                };
                struct no : lexy::transparent_production {
                    static constexpr auto rule  = w_nosuperuser;
                    static constexpr auto value = lexy::constant(false);
                };
                static constexpr auto rule  = dsl::opt(dsl::peek(w_superuser) >> dsl::p<yes> | dsl::peek(w_nosuperuser) >> dsl::p<no>);
                static constexpr auto value = lexy::callback<Optional<RoleOption>>(
                    [](lexy::nullopt) { return Optional<RoleOption>{}; },
                    [](bool flag) { return Optional<RoleOption>{
                                        RoleOption{.kind = RoleOption::Kind::Superuser, .text = {}, .flag = flag}
 }; }
                );
            };
            static constexpr auto rule  = dsl::p<password> + dsl::p<ws> + dsl::p<superuser>;
            static constexpr auto value = lexy::callback<DynamicArray<RoleOption>>(
                [](Optional<RoleOption>&& password, Optional<RoleOption>&& superuser) {
                    DynamicArray<RoleOption> options;
                    if (password) {
                        push_back(options, move(*password));
                    }
                    if (superuser) {
                        push_back(options, move(*superuser));
                    }
                    return options;
                }
            );
        };

        struct create_role_stmt {
            static constexpr auto rule = [] {
                auto key = kw_create + dsl::p<ws> + w_role;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_not_exists> + dsl::p<ws> + dsl::p<role_name> + dsl::p<ws> + dsl::p<role_with>;
            }();
            static constexpr auto value = lexy::callback<CreateRole>([](bool if_not_exists, AutoString8&& name, DynamicArray<RoleOption>&& options) {
                return CreateRole{.user_syntax = false, .if_not_exists = if_not_exists, .name = move(name), .options = move(options)};
            });
        };

        struct create_user_stmt {
            static constexpr auto rule = [] {
                auto key = kw_create + dsl::p<ws> + w_user;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_not_exists> + dsl::p<ws> + dsl::p<user_name> + dsl::p<ws> + dsl::p<user_options>;
            }();
            static constexpr auto value = lexy::callback<CreateRole>([](bool if_not_exists, AutoString8&& name, DynamicArray<RoleOption>&& options) {
                return CreateRole{.user_syntax = true, .if_not_exists = if_not_exists, .name = move(name), .options = move(options)};
            });
        };

        struct alter_role_stmt {
            static constexpr auto rule = [] {
                auto key = kw_alter + dsl::p<ws> + w_role;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<role_name> + dsl::p<ws> + dsl::p<role_with>;
            }();
            static constexpr auto value = lexy::callback<AlterRole>([](bool if_exists, AutoString8&& name, DynamicArray<RoleOption>&& options) {
                return AlterRole{.user_syntax = false, .if_exists = if_exists, .name = move(name), .options = move(options)};
            });
        };

        struct alter_user_stmt {
            static constexpr auto rule = [] {
                auto key = kw_alter + dsl::p<ws> + w_user;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<user_name> + dsl::p<ws> + dsl::p<user_options>;
            }();
            static constexpr auto value = lexy::callback<AlterRole>([](bool if_exists, AutoString8&& name, DynamicArray<RoleOption>&& options) {
                return AlterRole{.user_syntax = true, .if_exists = if_exists, .name = move(name), .options = move(options)};
            });
        };

        struct drop_role_stmt {
            static constexpr auto rule = [] {
                auto key = kw_drop + dsl::p<ws> + w_role;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<role_name>;
            }();
            static constexpr auto value = lexy::callback<DropRole>([](bool if_exists, AutoString8&& name) {
                return DropRole{.user_syntax = false, .if_exists = if_exists, .name = move(name)};
            });
        };

        struct drop_user_stmt {
            static constexpr auto rule = [] {
                auto key = kw_drop + dsl::p<ws> + w_user;
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::p<if_exists> + dsl::p<ws> + dsl::p<user_name>;
            }();
            static constexpr auto value = lexy::callback<DropRole>([](bool if_exists, AutoString8&& name) {
                return DropRole{.user_syntax = true, .if_exists = if_exists, .name = move(name)};
            });
        };

        struct permission_name {
            template<U16 Bit, typename Word>
            struct named : lexy::transparent_production {
                static constexpr auto rule  = Word{};
                static constexpr auto value = lexy::constant(Bit);
            };
            static constexpr auto rule = [] {
                auto name = dsl::peek(w_create) >> dsl::p<named<permission::CREATE, decltype(w_create)>>
                          | dsl::peek(w_alter) >> dsl::p<named<permission::ALTER, decltype(w_alter)>>
                          | dsl::peek(w_drop) >> dsl::p<named<permission::DROP, decltype(w_drop)>>
                          | dsl::peek(w_select_masked) >> dsl::p<named<permission::SELECT_MASKED, decltype(w_select_masked)>>
                          | dsl::peek(w_select) >> dsl::p<named<permission::SELECT, decltype(w_select)>>
                          | dsl::peek(w_modify) >> dsl::p<named<permission::MODIFY, decltype(w_modify)>>
                          | dsl::peek(w_authorize) >> dsl::p<named<permission::AUTHORIZE, decltype(w_authorize)>>
                          | dsl::peek(w_describe) >> dsl::p<named<permission::DESCRIBE, decltype(w_describe)>>
                          | dsl::peek(w_execute) >> dsl::p<named<permission::EXECUTE, decltype(w_execute)>>
                          | dsl::peek(w_unmask) >> dsl::p<named<permission::UNMASK, decltype(w_unmask)>>;
                return name + dsl::p<ws> + dsl::opt(dsl::peek(w_permission) >> w_permission);
            }();
            static constexpr auto value = lexy::callback<U16>(
                [](U16 bit, lexy::nullopt) { return bit; },
                [](U16 bit) { return bit; }
            );
        };

        struct permission_list {
            static constexpr auto rule  = dsl::list(dsl::p<permission_name> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = lexy::fold_inplace<U16>(U16(0), [](U16& bits, U16 bit) { bits |= bit; });
        };

        // a permission list, or ALL [PERMISSIONS]: `all` with no bits
        struct permissions_or_all {
            static constexpr auto rule = [] {
                auto all = dsl::peek(w_all) >> w_all + dsl::p<ws> + dsl::opt(dsl::peek(w_permissions) >> w_permissions);
                return all | dsl::else_ >> dsl::p<permission_list>;
            }();
            static constexpr auto value = lexy::callback<Pair<U16, bool>>(
                [](lexy::nullopt) { return Pair<U16, bool>{U16(0), true}; },
                []() { return Pair<U16, bool>{U16(0), true}; },
                [](U16 bits) { return Pair<U16, bool>{bits, false}; }
            );
        };

        struct function_argument_types {
            static constexpr auto rule  = dsl::list(dsl::p<data_type> + dsl::p<ws>, dsl::sep(dsl::lit_c<','> >> dsl::p<ws>));
            static constexpr auto value = as_dyn_arr<type::ast::Type>;
        };

        static AuthResource make(AuthResource::Kind kind, TableName&& name, DynamicArray<type::ast::Type>&& arguments) {
            return AuthResource{.kind = kind, .name = move(name), .arguments = move(arguments)};
        }

        struct auth_resource {
            struct all_resource {
                struct keyspaces : lexy::transparent_production {
                    static constexpr auto rule  = w_keyspaces;
                    static constexpr auto value = lexy::constant(AuthResource::Kind::AllKeyspaces);
                };
                struct roles : lexy::transparent_production {
                    static constexpr auto rule  = w_roles;
                    static constexpr auto value = lexy::constant(AuthResource::Kind::AllRoles);
                };
                static constexpr auto rule = [] {
                    auto in_keyspace = dsl::opt(dsl::peek(dsl::p<ws> + w_in) >> dsl::p<ws> + w_in + dsl::p<ws> + w_keyspace + dsl::p<ws> + dsl::p<identifier>);
                    auto functions   = dsl::peek(w_functions) >> w_functions + in_keyspace;
                    return dsl::peek(w_all) >> w_all + dsl::p<ws> + (dsl::peek(w_keyspaces) >> dsl::p<keyspaces> | dsl::peek(w_roles) >> dsl::p<roles> | functions);
                }();
                static constexpr auto value = lexy::callback<AuthResource>(
                    [](AuthResource::Kind kind) { return make(kind, {}, {}); },
                    [](lexy::nullopt) { return make(AuthResource::Kind::AllFunctions, {}, {}); },
                    [](AutoString8&& keyspace) { return make(AuthResource::Kind::KeyspaceFunctions, TableName{.keyspace_name = move(keyspace), .table_name = {}}, {}); }
                );
            };
            struct keyspace {
                static constexpr auto rule  = dsl::peek(w_keyspace) >> w_keyspace + dsl::p<ws> + dsl::p<identifier>;
                static constexpr auto value = lexy::callback<AuthResource>([](AutoString8&& name) {
                    return make(AuthResource::Kind::Keyspace, TableName{.keyspace_name = move(name), .table_name = {}}, {});
                });
            };
            struct role {
                static constexpr auto rule  = dsl::peek(w_role) >> w_role + dsl::p<ws> + dsl::p<role_name>;
                static constexpr auto value = lexy::callback<AuthResource>([](AutoString8&& name) {
                    return make(AuthResource::Kind::Role, TableName{.keyspace_name = {}, .table_name = move(name)}, {});
                });
            };
            struct function {
                static constexpr auto rule = [] {
                    auto arguments = dsl::opt(dsl::peek_not(dsl::lit_c<')'>) >> dsl::p<function_argument_types>);
                    return dsl::peek(w_function) >> w_function + dsl::p<ws> + dsl::p<table_name> + dsl::p<ws> + dsl::lit_c<'('> + dsl::p<ws> + arguments + dsl::p<ws> + dsl::lit_c<')'>;
                }();
                static constexpr auto value = lexy::callback<AuthResource>(
                    [](TableName&& name, lexy::nullopt) { return make(AuthResource::Kind::Function, move(name), {}); },
                    [](TableName&& name, DynamicArray<type::ast::Type>&& arguments) { return make(AuthResource::Kind::Function, move(name), move(arguments)); }
                );
            };
            struct table {
                static constexpr auto rule  = dsl::opt(dsl::peek(w_table) >> w_table + dsl::p<ws>) + dsl::p<table_name>;
                static constexpr auto value = lexy::callback<AuthResource>(
                    [](lexy::nullopt, TableName&& name) { return make(AuthResource::Kind::Table, move(name), {}); },
                    [](TableName&& name) { return make(AuthResource::Kind::Table, move(name), {}); }
                );
            };
            static constexpr auto rule  = dsl::p<all_resource> | dsl::p<keyspace> | dsl::p<role> | dsl::p<function> | dsl::else_ >> dsl::p<table>;
            static constexpr auto value = lexy::forward<AuthResource>;
        };

        struct permission_grant_stmt {
            static constexpr auto rule = [] {
                auto grant  = dsl::peek(w_grant + dsl::p<ws> + dsl::p<permissions_or_all> + dsl::p<ws> + w_on) >> w_grant + dsl::p<ws> + dsl::p<permissions_or_all> + dsl::p<ws> + w_on + dsl::p<ws> + dsl::p<auth_resource> + dsl::p<ws> + w_to + dsl::p<ws> + dsl::p<role_name> + dsl::nullopt;
                auto revoke = dsl::peek(w_revoke + dsl::p<ws> + dsl::p<permissions_or_all> + dsl::p<ws> + w_on) >> w_revoke + dsl::p<ws> + dsl::p<permissions_or_all> + dsl::p<ws> + w_on + dsl::p<ws> + dsl::p<auth_resource> + dsl::p<ws> + w_from + dsl::p<ws> + dsl::p<role_name>;
                return grant | revoke;
            }();
            static constexpr auto value = lexy::callback<PermissionGrant>(
                [](Pair<U16, bool>&& permissions, AuthResource&& resource, AutoString8&& grantee, lexy::nullopt) {
                    return PermissionGrant{.revoke = false, .permissions = permissions.first, .all = permissions.second, .resource = move(resource), .grantee = move(grantee)};
                },
                [](Pair<U16, bool>&& permissions, AuthResource&& resource, AutoString8&& grantee) {
                    return PermissionGrant{.revoke = true, .permissions = permissions.first, .all = permissions.second, .resource = move(resource), .grantee = move(grantee)};
                }
            );
        };

        struct role_grant_stmt {
            static constexpr auto rule = [] {
                auto grant  = dsl::peek(w_grant) >> w_grant + dsl::p<ws> + dsl::p<role_name> + dsl::p<ws> + w_to + dsl::p<ws> + dsl::p<role_name> + dsl::nullopt;
                auto revoke = dsl::peek(w_revoke) >> w_revoke + dsl::p<ws> + dsl::p<role_name> + dsl::p<ws> + w_from + dsl::p<ws> + dsl::p<role_name>;
                return grant | revoke;
            }();
            static constexpr auto value = lexy::callback<RoleGrant>(
                [](AutoString8&& role, AutoString8&& grantee, lexy::nullopt) { return RoleGrant{.revoke = false, .role = move(role), .grantee = move(grantee)}; },
                [](AutoString8&& role, AutoString8&& grantee) { return RoleGrant{.revoke = true, .role = move(role), .grantee = move(grantee)}; }
            );
        };

        struct of_role {
            static constexpr auto rule  = dsl::opt(dsl::peek(w_of) >> w_of + dsl::p<ws> + dsl::p<role_name>);
            static constexpr auto value = lexy::callback<Optional<AutoString8>>(
                [](lexy::nullopt) { return Optional<AutoString8>{}; },
                [](AutoString8&& name) { return Optional<AutoString8>{move(name)}; }
            );
        };

        struct recursive {
            static constexpr auto rule  = dsl::opt(dsl::peek(w_norecursive) >> w_norecursive);
            static constexpr auto value = lexy::callback<bool>(
                [](lexy::nullopt) { return true; },
                []() { return false; }
            );
        };

        struct list_roles_stmt {
            static constexpr auto rule = [] {
                auto roles = dsl::peek(w_list + dsl::p<ws> + w_roles) >> w_list + dsl::p<ws> + w_roles + dsl::p<ws> + dsl::p<of_role> + dsl::p<ws> + dsl::p<recursive>;
                auto users = dsl::peek(w_list + dsl::p<ws> + w_users) >> w_list + dsl::p<ws> + w_users;
                return roles | users;
            }();
            static constexpr auto value = lexy::callback<ListRoles>(
                [](Optional<AutoString8>&& of, bool recursive) { return ListRoles{.user_syntax = false, .of = move(of), .recursive = recursive}; },
                []() { return ListRoles{.user_syntax = true, .of = {}, .recursive = true}; }
            );
        };

        struct on_resource {
            static constexpr auto rule  = dsl::opt(dsl::peek(w_on) >> w_on + dsl::p<ws> + dsl::p<auth_resource>);
            static constexpr auto value = lexy::callback<Optional<AuthResource>>(
                [](lexy::nullopt) { return Optional<AuthResource>{}; },
                [](AuthResource&& resource) { return Optional<AuthResource>{move(resource)}; }
            );
        };

        struct list_permissions_stmt {
            static constexpr auto rule = [] {
                return dsl::peek(w_list) >> w_list + dsl::p<ws> + dsl::p<permissions_or_all> + dsl::p<ws> + dsl::p<on_resource> + dsl::p<ws> + dsl::p<of_role> + dsl::p<ws> + dsl::p<recursive>;
            }();
            static constexpr auto value = lexy::callback<ListPermissions>(
                [](Pair<U16, bool>&& permissions, Optional<AuthResource>&& resource, Optional<AutoString8>&& of, bool recursive) {
                    return ListPermissions{.permissions = permissions.first, .all = permissions.second, .resource = move(resource), .of = move(of), .recursive = recursive};
                }
            );
        };

        // ====================================================================
        // description
        // ====================================================================
        // a kind that names no element
        struct describe_listing {
            static constexpr auto kinds = lexy::symbol_table<Describe::Kind>.case_folding(dsl::ascii::case_folding).map<LEXY_SYMBOL("cluster")>(Describe::Kind::Cluster).map<LEXY_SYMBOL("schema")>(Describe::Kind::Schema).map<LEXY_SYMBOL("keyspaces")>(Describe::Kind::Keyspaces).map<LEXY_SYMBOL("tables")>(Describe::Kind::Tables).map<LEXY_SYMBOL("columnfamilies")>(Describe::Kind::Tables).map<LEXY_SYMBOL("types")>(Describe::Kind::Types).map<LEXY_SYMBOL("functions")>(Describe::Kind::Functions).map<LEXY_SYMBOL("aggregates")>(Describe::Kind::Aggregates);

            static constexpr auto rule  = dsl::symbol<kinds>(dsl::identifier(dsl::ascii::alpha_digit_underscore));
            static constexpr auto value = lexy::callback<Describe>([](Describe::Kind kind) { return Describe{.kind = kind}; });
        };
        struct describe_element {
            static constexpr auto kinds = lexy::symbol_table<Describe::Kind>.case_folding(dsl::ascii::case_folding).map<LEXY_SYMBOL("table")>(Describe::Kind::Table).map<LEXY_SYMBOL("columnfamily")>(Describe::Kind::Table).map<LEXY_SYMBOL("type")>(Describe::Kind::Type).map<LEXY_SYMBOL("index")>(Describe::Kind::Index).map<LEXY_SYMBOL("function")>(Describe::Kind::Function).map<LEXY_SYMBOL("aggregate")>(Describe::Kind::Aggregate);

            static constexpr auto rule  = dsl::symbol<kinds>(dsl::identifier(dsl::ascii::alpha_digit_underscore)) >> dsl::p<ws> + dsl::p<table_name>;
            static constexpr auto value = lexy::callback<Describe>(
                [](Describe::Kind kind, TableName&& name) { return Describe{.kind = kind, .name = move(name)}; }
            );
        };
        struct describe_full_schema {
            static constexpr auto rule = [] {
                auto key = LEXY_LIT_CI("full") + dsl::p<ws> + LEXY_LIT_CI("schema") + word_end;
                return dsl::peek(key) >> key;
            }();
            static constexpr auto value = lexy::callback<Describe>([] { return Describe{.kind = Describe::Kind::Schema, .with_builtin = true}; });
        };
        struct only_modifier {
            static constexpr auto rule = [] {
                auto key = LEXY_LIT_CI("only") + word_end;
                return dsl::opt(dsl::peek(key + dsl::p<ws> + kw_keyspace) >> key);
            }();
            static constexpr auto value = lexy::callback<bool>([](lexy::nullopt) { return false; }, [] { return true; });
        };
        struct describe_keyspace {
            static constexpr auto rule = [] {
                auto key  = dsl::p<only_modifier> + dsl::p<ws> + kw_keyspace + word_end;
                auto name = dsl::peek_not(kw_with + word_end) + dsl::peek_not(dsl::lit_c<';'>) + dsl::peek_not(dsl::eof);
                return dsl::peek(key) >> key + dsl::p<ws> + dsl::opt(dsl::peek(name) >> dsl::p<identifier>);
            }();
            static constexpr auto value = lexy::callback<Describe>(
                [](bool only, lexy::nullopt) { return Describe{.kind = Describe::Kind::Keyspace, .only_keyspace = only}; },
                [](bool only, AutoString8&& name) {
                    return Describe{
                        .kind = Describe::Kind::Keyspace, .name = TableName{.keyspace_name = {}, .table_name = move(name)},
                             .only_keyspace = only
                    };
                }
            );
        };
        struct describe_view {
            static constexpr auto rule = [] {
                auto key = kw_materialized + dsl::p<ws> + kw_view + word_end;
                return dsl::peek(kw_materialized + word_end) >> key + dsl::p<ws> + dsl::p<table_name>;
            }();
            static constexpr auto value = lexy::callback<Describe>(
                [](TableName&& name) { return Describe{.kind = Describe::Kind::MaterializedView, .name = move(name)}; }
            );
        };
        struct describe_any {
            static constexpr auto rule  = dsl::p<table_name>;
            static constexpr auto value = lexy::callback<Describe>(
                [](TableName&& name) { return Describe{.kind = Describe::Kind::Any, .name = move(name)}; }
            );
        };
        struct with_internals {
            static constexpr auto rule  = dsl::opt(kw_with >> dsl::p<ws> + LEXY_LIT_CI("internals") + word_end);
            static constexpr auto value = lexy::callback<bool>([](lexy::nullopt) { return false; }, [] { return true; });
        };
        struct describe_stmt {
            static constexpr auto rule = [] {
                auto key    = LEXY_LIT_CI("desc") + dsl::if_(LEXY_LIT_CI("ribe")) + word_end;
                auto target = dsl::p<describe_full_schema> | dsl::p<describe_keyspace> | dsl::p<describe_view> | dsl::p<describe_listing> | dsl::p<describe_element> | dsl::else_ >> dsl::p<describe_any>;
                return dsl::peek(key) >> key + dsl::p<ws> + target + dsl::p<ws> + dsl::p<with_internals>;
            }();
            static constexpr auto value = lexy::callback<Describe>(
                [](Describe&& describe, bool with_internals) {
                    describe.with_internals = with_internals;
                    return move(describe);
                }
            );
        };

        struct statement {
            // @note a level takes about 8 KB of stack in a debug build
            static constexpr auto max_recursion_depth = 256;

            static constexpr auto rule = [] {
                auto stmt = dsl::p<use_stmt> | dsl::p<create_keyspace_stmt> | dsl::p<alter_keyspace_stmt> | dsl::p<drop_keyspace_stmt> | dsl::p<create_table_stmt> | dsl::p<create_index_stmt> | dsl::p<drop_index_stmt> | dsl::p<create_type_stmt> | dsl::p<alter_type_stmt> | dsl::p<drop_type_stmt> | dsl::p<alter_table_stmt> | dsl::p<drop_table_stmt> | dsl::p<truncate_stmt> | dsl::p<batch_stmt> | dsl::p<insert_stmt> | dsl::p<update_stmt> | dsl::p<delete_stmt> | dsl::p<select_stmt> | dsl::p<create_role_stmt> | dsl::p<create_user_stmt> | dsl::p<alter_role_stmt> | dsl::p<alter_user_stmt> | dsl::p<drop_role_stmt> | dsl::p<drop_user_stmt> | dsl::p<permission_grant_stmt> | dsl::p<role_grant_stmt> | dsl::p<list_roles_stmt> | dsl::p<list_permissions_stmt> | dsl::p<describe_stmt>;
                return dsl::p<ws> + stmt + dsl::p<ws> + dsl::while_(dsl::lit_c<';'> >> dsl::p<ws>) + dsl::eof;
            }();

            static constexpr auto value = lexy::callback<Statement>(
                [](CreateKeyspace&& s) -> Statement { return {.value = move(s)}; },
                [](UseKeyspace&& s) -> Statement { return {.value = move(s)}; },
                [](AlterKeyspace&& s) -> Statement { return {.value = move(s)}; },
                [](DropKeyspace&& s) -> Statement { return {.value = move(s)}; },
                [](CreateTable&& s) -> Statement { return {.value = move(s)}; },
                [](AlterTable&& s) -> Statement { return {.value = move(s)}; },
                [](DropTable&& s) -> Statement { return {.value = move(s)}; },
                [](TruncateTable&& s) -> Statement { return {.value = move(s)}; },
                [](CreateIndex&& s) -> Statement { return {.value = move(s)}; },
                [](DropIndex&& s) -> Statement { return {.value = move(s)}; },
                [](CreateType&& s) -> Statement { return {.value = move(s)}; },
                [](AlterType&& s) -> Statement { return {.value = move(s)}; },
                [](DropType&& s) -> Statement { return {.value = move(s)}; },
                [](Select&& s) -> Statement { return {.value = move(s)}; },
                [](Insert&& s) -> Statement { return {.value = move(s)}; },
                [](Update&& s) -> Statement { return {.value = move(s)}; },
                [](Delete&& s) -> Statement { return {.value = move(s)}; },
                [](Batch&& s) -> Statement { return {.value = move(s)}; },
                [](CreateRole&& s) -> Statement { return {.value = move(s)}; },
                [](AlterRole&& s) -> Statement { return {.value = move(s)}; },
                [](DropRole&& s) -> Statement { return {.value = move(s)}; },
                [](RoleGrant&& s) -> Statement { return {.value = move(s)}; },
                [](PermissionGrant&& s) -> Statement { return {.value = move(s)}; },
                [](ListRoles&& s) -> Statement { return {.value = move(s)}; },
                [](ListPermissions&& s) -> Statement { return {.value = move(s)}; },
                [](Describe&& s) -> Statement { return {.value = move(s)}; }
            );
        };

        // Recognisers for statements plexdb does not support. Each matches only enough of the
        // statement to name the feature; the rest is not parsed.

        // Skips code points until `rule` matches, then consumes it; fails at the end of input.
        constexpr auto skip_to(auto rule) {
            return dsl::loop(dsl::peek(rule) >> rule + dsl::break_ | dsl::else_ >> dsl::code_point);
        }

        struct user_function_stmt {
            static constexpr auto rule = [] {
                auto kind    = (kw_function | kw_aggregate) + word_end;
                auto replace = dsl::opt(dsl::peek(kw_or) >> kw_or + dsl::p<ws> + kw_replace + dsl::p<ws>);
                auto create  = dsl::peek(kw_create) >> kw_create + dsl::p<ws> + replace + kind;
                auto drop    = dsl::peek(kw_drop) >> kw_drop + dsl::p<ws> + kind;
                return dsl::p<ws> + (create | drop);
            }();
            static constexpr auto value = lexy::noop;
        };

        struct materialized_view_stmt {
            static constexpr auto rule = [] {
                auto verb = kw_create | kw_alter | kw_drop;
                return dsl::p<ws> + verb + dsl::p<ws> + kw_materialized + dsl::p<ws> + kw_view + word_end;
            }();
            static constexpr auto value = lexy::noop;
        };

        // `CREATE CUSTOM INDEX`, or `CREATE INDEX ... USING 'class'` (storage-attached indexes)
        struct custom_index_stmt {
            static constexpr auto rule = [] {
                auto custom = dsl::peek(kw_custom) >> kw_custom + dsl::p<ws> + kw_index;
                auto using_ = dsl::peek(kw_index) >> kw_index + skip_to(dsl::ascii::space + kw_using + dsl::p<ws> + dsl::lit_c<'\''>);
                return dsl::p<ws> + kw_create + dsl::p<ws> + (custom | using_);
            }();
            static constexpr auto value = lexy::noop;
        };

        // a column of a table or field of a type declared as `name 'class'`
        struct custom_type_stmt {
            static constexpr auto rule = [] {
                auto name_end   = dsl::ascii::alnum / dsl::lit_c<'_'> / dsl::lit_c<'"'>;
                auto class_name = name_end + dsl::ascii::space + dsl::p<ws> + dsl::lit_c<'\''>;
                return dsl::p<ws> + (kw_create | kw_alter) + dsl::p<ws> + (kw_table | kw_type) + word_end + skip_to(class_name);
            }();
            static constexpr auto value = lexy::noop;
        };

        // `ALTER TABLE ... ALTER c TYPE t`, or `ALTER TYPE ... ALTER f TYPE t`
        struct type_change_stmt {
            static constexpr auto rule = [] {
                auto change = dsl::ascii::space + kw_alter + dsl::p<ws> + dsl::p<identifier> + dsl::p<ws> + kw_type + word_end;
                return dsl::p<ws> + kw_alter + dsl::p<ws> + (kw_table | kw_type) + skip_to(change);
            }();
            static constexpr auto value = lexy::noop;
        };

        // `ORDER BY ... ANN OF`
        struct vector_search_stmt {
            static constexpr auto rule = [] {
                auto ann_of = dsl::ascii::space + kw_ann + dsl::p<ws> + kw_of + word_end;
                return dsl::p<ws> + kw_select + skip_to(ann_of);
            }();
            static constexpr auto value = lexy::noop;
        };

        struct query_complete_scanner {
            static constexpr auto rule  = dsl::until(dsl::lit_c<';'>);
            static constexpr auto value = lexy::noop;
        };
    }

    template<typename Input>
    static const char* unsupported_feature(const Input& input) {
        if (lexy::match<grammar::user_function_stmt>(input)) {
            return UNSUPPORTED_USER_FUNCTIONS;
        }
        if (lexy::match<grammar::materialized_view_stmt>(input)) {
            return UNSUPPORTED_MATERIALIZED_VIEWS;
        }
        if (lexy::match<grammar::custom_index_stmt>(input)) {
            return UNSUPPORTED_CUSTOM_INDEXES;
        }
        if (lexy::match<grammar::vector_search_stmt>(input)) {
            return UNSUPPORTED_VECTOR_SEARCH;
        }
        if (lexy::match<grammar::type_change_stmt>(input)) {
            return UNSUPPORTED_TYPE_CHANGES;
        }
        if (lexy::match<grammar::custom_type_stmt>(input)) {
            return UNSUPPORTED_CUSTOM_TYPES;
        }
        return nullptr;
    }

    ParseResult parse(String8 bytes) {
        ZoneScopedN("parsers::parse");
        auto input = lexy::string_input<lexy::utf8_char_encoding>(bytes.data, bytes.length);

        ParseResult pr;
        auto        result = lexy::parse<grammar::statement>(input, support::lexy::FirstErrorSink{&pr.err});
        if (result.is_success()) {
            pr.statement = result.value();
        }
        if (log::listening()) {
            log::db_query_text(recorded_text(bytes, pr.statement ? &*pr.statement : nullptr));
        }
        if (pr.statement) {
            return pr;
        }
        if (const char* unsupported = unsupported_feature(input)) {
            pr.err         = AutoString8(unsupported);
            pr.unsupported = true;
            return pr;
        }
        if (pr.err.length > 0) {
            log::cql_parse_error(pr.err);
        }
        return pr;
    }

    Optional<Literal> parse_constant(String8 text) {
        auto        input = lexy::string_input<lexy::utf8_char_encoding>(text.data, text.length);
        AutoString8 err;
        auto        result = lexy::parse<grammar::standalone_constant>(input, support::lexy::FirstErrorSink{&err});
        if (!result.is_success()) {
            return {};
        }
        return result.value();
    }

    Optional<type::ast::Type> parse_type(String8 text) {
        auto        input = lexy::string_input<lexy::utf8_char_encoding>(text.data, text.length);
        AutoString8 err;
        auto        result = lexy::parse<grammar::standalone_type>(input, support::lexy::FirstErrorSink{&err});
        if (!result.is_success()) {
            return {};
        }
        return result.value();
    }
}
