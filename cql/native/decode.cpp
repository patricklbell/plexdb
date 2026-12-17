module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.native.decode;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.language;
import cql.prepared;
import cql.native.protocol;
import cql.column_types.vint;
import cql.language.codec;

using namespace cql::column_types;

namespace cql::native {
    // ========================================================================
    // input
    // ========================================================================
    U16 read_be_u16(const U8* p) {
        return U16((U16(p[0]) << 8) | p[1]);
    }

    S16 read_be_s16(const U8* p) {
        return S16(read_be_u16(p));
    }

    S32 read_be_s32(const U8* p) {
        return S32((U32(p[0]) << 24) | (U32(p[1]) << 16) | (U32(p[2]) << 8) | p[3]);
    }

    S64 read_be_s64(const U8* p) {
        return S64(
            (U64(p[0]) << 56) | (U64(p[1]) << 48) | (U64(p[2]) << 40) | (U64(p[3]) << 32) | (U64(p[4]) << 24) | (U64(p[5]) << 16) | (U64(p[6]) << 8) | U64(p[7])
        );
    }

    bool reader_ok(const Reader& r) {
        return r.protocol_error.length == 0 && r.invalid_error.length == 0;
    }

    void reader_fail_protocol(Reader& r, String8 message) {
        if (reader_ok(r)) {
            r.protocol_error = message;
        }
        r.p = r.end;
    }

    void reader_fail_invalid(Reader& r, String8 message) {
        if (reader_ok(r)) {
            r.invalid_error = message;
        }
        r.p = r.end;
    }

    static void reader_fail_invalid_owned(Reader& r, AutoString8&& message) {
        if (reader_ok(r)) {
            r.error_storage = move(message);
            r.invalid_error = String8(r.error_storage);
        }
        r.p = r.end;
    }

    bool reader_need(Reader& r, U64 n) {
        if (!reader_ok(r)) {
            return false;
        }
        if (U64(r.end - r.p) < n) {
            reader_fail_protocol(r, "Not enough bytes to read the message");
            return false;
        }
        return true;
    }

    U8 read_u8(Reader& r) {
        if (!reader_need(r, 1)) {
            return 0;
        }
        return *r.p++;
    }

    U16 read_u16(Reader& r) {
        if (!reader_need(r, 2)) {
            return 0;
        }
        U16 v = read_be_u16(r.p);
        r.p += 2;
        return v;
    }

    S32 read_s32(Reader& r) {
        if (!reader_need(r, 4)) {
            return 0;
        }
        S32 v = read_be_s32(r.p);
        r.p += 4;
        return v;
    }

    S64 read_s64(Reader& r) {
        if (!reader_need(r, 8)) {
            return 0;
        }
        S64 v = read_be_s64(r.p);
        r.p += 8;
        return v;
    }

    String8 read_string(Reader& r) {
        U16 len = read_u16(r);
        if (!reader_need(r, len)) {
            return String8{};
        }
        String8 s(reinterpret_cast<const char*>(r.p), U64(len));
        r.p += len;
        return s;
    }

    String8 read_long_string(Reader& r) {
        S32 len = read_s32(r);
        if (!reader_ok(r)) {
            return String8{};
        }
        if (len < 0) {
            reader_fail_protocol(r, "Invalid negative long string length");
            return String8{};
        }
        if (!reader_need(r, U64(len))) {
            return String8{};
        }
        String8 s(reinterpret_cast<const char*>(r.p), U64(len));
        r.p += len;
        return s;
    }

    TArrayView<const U8> read_short_bytes(Reader& r) {
        U16 len = read_u16(r);
        if (!reader_need(r, len)) {
            return TArrayView<const U8>{};
        }
        TArrayView<const U8> v(r.p, len);
        r.p += len;
        return v;
    }

    S32 read_bytes(Reader& r, const U8*& out_data) {
        out_data = nullptr;
        S32 len  = read_s32(r);
        if (!reader_ok(r)) {
            return -1;
        }
        if (len < 0) {
            if (len != -1 && len != -2) {
                reader_fail_protocol(r, "Invalid negative value length");
            }
            return len;
        }
        if (!reader_need(r, U64(len))) {
            return -1;
        }
        out_data = r.p;
        r.p += len;
        return len;
    }

    // [bytes map]: [short] n, then n ([string] key, [bytes] value)
    void skip_bytes_map(Reader& r) {
        U16 n = read_u16(r);
        for (U16 i = 0; i < n && reader_ok(r); i++) {
            (void)read_string(r);
            const U8* data = nullptr;
            (void)read_bytes(r, data);
        }
    }

    // ------------------------------------------------------------------------
    // value validation
    // ------------------------------------------------------------------------
    static bool is_valid_utf8(const U8* s, U64 n) {
        U64 i = 0;
        while (i < n) {
            U8 c = s[i];
            if (c < 0x80) {
                i++;
                continue;
            }
            U64 extra = 0;
            U32 cp    = 0;
            if ((c & 0xE0) == 0xC0) {
                extra = 1;
                cp    = c & 0x1F;
            } else if ((c & 0xF0) == 0xE0) {
                extra = 2;
                cp    = c & 0x0F;
            } else if ((c & 0xF8) == 0xF0) {
                extra = 3;
                cp    = c & 0x07;
            } else {
                return false;
            }
            if (i + extra >= n) {
                return false;
            }
            for (U64 k = 1; k <= extra; k++) {
                if ((s[i + k] & 0xC0) != 0x80) {
                    return false;
                }
                cp = (cp << 6) | (s[i + k] & 0x3F);
            }
            constexpr U32 min_for_len[4] = {0, 0x80, 0x800, 0x10000};
            if (cp < min_for_len[extra] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                return false;
            }
            i += extra + 1;
        }
        return true;
    }

    // Duration: three signed vints (months, days, nanoseconds) with a common sign.
    static bool validate_duration(Reader& r, const U8* data, S32 len) {
        const U8* p        = data;
        const U8* end      = data + len;
        S64       parts[3] = {};
        for (int i = 0; i < 3; i++) {
            U64 raw = 0;
            if (!vint::try_read_unsigned(p, end, raw)) {
                reader_fail_invalid(r, "Invalid duration value: truncated vint");
                return false;
            }
            parts[i] = S64(raw >> 1) ^ -S64(raw & 1);
        }
        if (p != end) {
            reader_fail_invalid(r, "Invalid duration value: unexpected trailing bytes");
            return false;
        }
        if (parts[0] < MIN_S32 || parts[0] > MAX_S32 || parts[1] < MIN_S32 || parts[1] > MAX_S32) {
            reader_fail_invalid(r, "Invalid duration value: months and days must fit in a 32-bit integer");
            return false;
        }
        bool any_neg = parts[0] < 0 || parts[1] < 0 || parts[2] < 0;
        bool any_pos = parts[0] > 0 || parts[1] > 0 || parts[2] > 0;
        if (any_neg && any_pos) {
            reader_fail_invalid_owned(r, fmt("The duration months, days and nanoseconds must be all of the same sign (%lld, %lld, %lld)", (long long)parts[0], (long long)parts[1], (long long)parts[2]));
            return false;
        }
        return true;
    }

    static bool validate_basic(Reader& r, type::Basic b, const U8* data, S32 len) {
        U64 width = codec::fixed_width(b);
        if (width > 0 && U64(len) != width) {
            reader_fail_invalid_owned(r, fmt("Expected %d bytes for this value type but got %d", S32(width), len));
            return false;
        }
        switch (b) {
            case type::Basic::timeuuid:
                if ((data[6] >> 4) != 1) {
                    reader_fail_invalid(r, "Unsupported UUID for timeuuid: expected a version 1 (time-based) UUID");
                    return false;
                }
                return true;
            case type::Basic::time: {
                S64 ns = read_be_s64(data);
                if (ns < 0 || ns > 86399999999999) {
                    reader_fail_invalid(r, "Invalid time value: must be between 0 and 86399999999999 nanoseconds");
                    return false;
                }
                return true;
            }
            case type::Basic::inet:
                if (len != 4 && len != 16) {
                    reader_fail_invalid_owned(r, fmt("Invalid inet value: expected 4 or 16 bytes but got %d", len));
                    return false;
                }
                return true;
            case type::Basic::decimal:
                if (len < 5) {
                    reader_fail_invalid_owned(r, fmt("Invalid decimal value: expected at least 5 bytes but got %d", len));
                    return false;
                }
                return true;
            case type::Basic::varint:
                if (len < 1) {
                    reader_fail_invalid(r, "Invalid varint value: empty value");
                    return false;
                }
                return true;
            case type::Basic::duration:
                return validate_duration(r, data, len);
            case type::Basic::ascii:
                for (S32 i = 0; i < len; i++) {
                    if (data[i] >= 0x80) {
                        reader_fail_invalid(r, "Invalid byte for ascii");
                        return false;
                    }
                }
                return true;
            case type::Basic::text:
            case type::Basic::varchar:
                if (!is_valid_utf8(data, U64(len))) {
                    reader_fail_invalid(r, "Invalid UTF-8 bytes");
                    return false;
                }
                return true;
            case type::Basic::hex:
            case type::Basic::COUNT:
                reader_fail_invalid(r, "Invalid bind type");
                return false;
            default:
                return true;
        }
    }

    enum class ValueContext : U8 {
        Top,     // a bind value: null and (v4+) unset allowed
        Element, // a collection element: neither null nor unset allowed
        Field,   // a tuple / UDT field: null allowed, unset not
        InList,  // an element of an IN list: null allowed, written by some drivers as an empty value
    };

    static Term read_value_in_context(Reader& r, const type::Type& dtype, U8 version, ValueContext ctx);

    // A Literal for kinds with literal syntax, so bound values widen as literals do; a ColumnValue
    // for inet and decimal, which have none.
    static Term basic_term(type::Basic b, const U8* data, S32 len) {
        ColumnValue cv = codec::decode_body(data, U64(len), b);
        return visit(cv, [&](auto& v) -> Term {
            using T = Decay<decltype(v)>;
            if constexpr (SameAs<T, U8>) {
                if (b == type::Basic::boolean) {
                    return Term{.value = Literal{.value = v != 0}};
                }
                return Term{.value = Literal{.value = S64(S8(v))}};
            } else if constexpr (SameAs<T, S16> || SameAs<T, S32> || SameAs<T, S64>) {
                // @note a date is its days since the epoch plus 2^31, unsigned
                return Term{.value = Literal{.value = b == type::Basic::date ? S64(U32(v)) : S64(v)}};
            } else if constexpr (SameAs<T, F32> || SameAs<T, F64>) {
                return Term{.value = Literal{.value = F64(v)}};
            } else if constexpr (SameAs<T, Blob>) {
                if (b == type::Basic::hex) {
                    return Term{.value = Literal{.value = Hex{.value = move(v.value)}}};
                }
                return Term{.value = Literal{.value = move(v)}};
            } else if constexpr (SameAs<T, Inet> || SameAs<T, Decimal>) {
                return Term{.value = ColumnValue{move(v)}};
            } else if constexpr (SameAs<T, AutoString8> || SameAs<T, UUID> || SameAs<T, VarInt> || SameAs<T, Duration>) {
                return Term{.value = Literal{.value = move(v)}};
            } else {
                assert_true(false, "a basic type decodes to a basic value");
                return Term{.value = Literal{.value = Null{}}};
            }
        });
    }

    // A collection's element count, checked against the bytes its elements need at the least:
    // each element is at least its [int] length.
    static S32 read_collection_size(Reader& cr, const char* kind, U64 min_element_bytes) {
        if (U64(cr.end - cr.p) < 4) {
            reader_fail_invalid_owned(cr, fmt("Not enough bytes to read a %s", kind));
            return 0;
        }
        S32 count = read_s32(cr);
        if (reader_ok(cr) && count < 0) {
            reader_fail_invalid_owned(cr, fmt("The data cannot be deserialized as a %s", kind));
            return 0;
        }
        if (reader_ok(cr) && U64(count) * min_element_bytes > U64(cr.end - cr.p)) {
            reader_fail_invalid_owned(cr, fmt("Not enough bytes to read a %s", kind));
            return 0;
        }
        return count;
    }

    // Decodes a non-null value body.
    static Term decode_value_body(Reader& r, const type::Type& dtype, const U8* data, S32 len, U8 version, ValueContext element_ctx = ValueContext::Element) {
        return visit(dtype.value, [&](const auto& v) -> Term {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, type::Basic>) {
                if (!validate_basic(r, v, data, len)) {
                    return Term{.value = Literal{.value = Null{}}};
                }
                return basic_term(v, data, len);
            } else if constexpr (SameAs<T, type::List> || SameAs<T, type::Set>) {
                constexpr bool    is_list = SameAs<T, type::List>;
                Reader            cr{.p = data, .end = data + len};
                S32               count         = read_collection_size(cr, is_list ? "list" : "set", 4);
                const type::Type* elem_type_ptr = nullptr;
                if constexpr (is_list) {
                    elem_type_ptr = &v.element;
                } else {
                    elem_type_ptr = &v.key;
                }
                const type::Type&  elem_type = *elem_type_ptr;
                DynamicArray<Term> elements;
                for (S32 i = 0; i < count && reader_ok(cr); i++) {
                    push_back(elements, read_value_in_context(cr, elem_type, version, element_ctx));
                }
                if (reader_ok(cr) && cr.p != cr.end) {
                    reader_fail_invalid(cr, "Unexpected extraneous bytes after collection value");
                }
                if (!reader_ok(cr)) {
                    reader_fail_invalid_owned(r, fmt("Invalid collection value: %s", (const char*)AutoString8(cr.invalid_error.length ? cr.invalid_error : cr.protocol_error).c_str));
                    return Term{.value = Literal{.value = Null{}}};
                }
                if constexpr (is_list) {
                    return Term{.value = ListOrVectorLiteral{.elements = move(elements)}};
                } else {
                    return Term{.value = SetLiteral{.keys = move(elements)}};
                }
            } else if constexpr (SameAs<T, type::Map>) {
                Reader     cr{.p = data, .end = data + len};
                S32        count = read_collection_size(cr, "map", 8);
                MapLiteral lit{};
                for (S32 i = 0; i < count && reader_ok(cr); i++) {
                    Term key = read_value_in_context(cr, v.key, version, ValueContext::Element);
                    Term val = read_value_in_context(cr, v.value, version, ValueContext::Element);
                    push_back(lit.key_values, Pair<Term, Term>{move(key), move(val)});
                }
                if (reader_ok(cr) && cr.p != cr.end) {
                    reader_fail_invalid(cr, "Unexpected extraneous bytes after map value");
                }
                if (!reader_ok(cr)) {
                    reader_fail_invalid_owned(r, fmt("Invalid map value: %s", (const char*)AutoString8(cr.invalid_error.length ? cr.invalid_error : cr.protocol_error).c_str));
                    return Term{.value = Literal{.value = Null{}}};
                }
                return Term{.value = move(lit)};
            } else if constexpr (SameAs<T, type::Tuple> || SameAs<T, type::UdtRef>) {
                constexpr bool    is_tuple    = SameAs<T, type::Tuple>;
                const type::Type* field_types = nullptr;
                U64               field_count = 0;
                if constexpr (is_tuple) {
                    field_types = v.elements.ptr;
                    field_count = v.elements.length;
                } else {
                    field_types = v.udt->field_types.ptr;
                    field_count = v.udt->field_types.length;
                }
                Reader             cr{.p = data, .end = data + len};
                DynamicArray<Term> fields;
                // @note trailing fields may be omitted (they read as null)
                for (U64 i = 0; cr.p < cr.end && reader_ok(cr); i++) {
                    if (i >= field_count) {
                        reader_fail_invalid(cr, "Too many fields in tuple or user type value");
                        break;
                    }
                    push_back(fields, read_value_in_context(cr, field_types[i], version, ValueContext::Field));
                }
                if (!reader_ok(cr)) {
                    reader_fail_invalid_owned(r, fmt("Invalid tuple or user type value: %s", (const char*)AutoString8(cr.invalid_error.length ? cr.invalid_error : cr.protocol_error).c_str));
                    return Term{.value = Literal{.value = Null{}}};
                }
                if constexpr (is_tuple) {
                    return Term{.value = TupleLiteral{.elements = move(fields)}};
                } else {
                    UdtLiteral lit{};
                    for (U64 i = 0; i < fields.length; i++) {
                        push_back(lit.identifier_values, Pair<AutoString8, Term>{AutoString8(v.udt->field_names[i]), move(fields[i])});
                    }
                    return Term{.value = move(lit)};
                }
            } else if constexpr (SameAs<T, type::Vector>) {
                if (!type_matches_tag<type::Basic>(v.element.value)) {
                    reader_fail_invalid(r, "Vectors of non-scalar elements are not supported as bind values");
                    return Term{.value = Literal{.value = Null{}}};
                }
                const type::Basic   eb    = get<type::Basic>(v.element.value);
                U64                 width = codec::fixed_width(eb);
                const U8*           p     = data;
                const U8*           end   = data + len;
                ListOrVectorLiteral lit{};
                for (U64 i = 0; i < v.count; i++) {
                    U64 elen = width;
                    if (width == 0 && !vint::try_read_unsigned(p, end, elen)) {
                        reader_fail_invalid(r, "Invalid vector value: truncated element length");
                        return Term{.value = Literal{.value = Null{}}};
                    }
                    if (U64(end - p) < elen || elen > U64(MAX_S32)) {
                        reader_fail_invalid(r, "Invalid vector value: not enough bytes for the declared dimension");
                        return Term{.value = Literal{.value = Null{}}};
                    }
                    Term t = decode_value_body(r, v.element, p, S32(elen), version);
                    p += elen;
                    if (!reader_ok(r)) {
                        return Term{.value = Literal{.value = Null{}}};
                    }
                    push_back(lit.elements, move(t));
                }
                if (p != end) {
                    reader_fail_invalid(r, "Invalid vector value: unexpected trailing bytes");
                    return Term{.value = Literal{.value = Null{}}};
                }
                return Term{.value = move(lit)};
            } else {
                static_assert(!SameAs<T, T>, "missing bind decode case");
            }
        });
    }

    static Term read_value_in_context(Reader& r, const type::Type& dtype, U8 version, ValueContext ctx) {
        const U8* data = nullptr;
        S32       len  = read_bytes(r, data);
        if (!reader_ok(r)) {
            return Term{.value = Literal{.value = Null{}}};
        }
        if (len == -2) {
            if (version < 4) {
                reader_fail_protocol(r, "Unset values are not supported before protocol v4");
            } else if (ctx != ValueContext::Top) {
                reader_fail_invalid(r, "Unset values are not allowed inside collections, tuples or user types");
            }
            return Term{.value = Literal{.value = Unset{}}};
        }
        if (len < 0) {
            if (ctx == ValueContext::Element) {
                reader_fail_invalid(r, "null is not supported inside collections");
            }
            return Term{.value = Literal{.value = Null{}}};
        }
        if (ctx == ValueContext::InList && len == 0 && type_matches_tag<type::Basic>(dtype.value) && codec::fixed_width(get<type::Basic>(dtype.value)) > 0) {
            return Term{.value = Literal{.value = Null{}}};
        }
        return decode_value_body(r, dtype, data, len, version);
    }

    Term read_value_as_term(Reader& r, const type::Type& dtype, U8 version, bool in_list) {
        if (!in_list) {
            return read_value_in_context(r, dtype, version, ValueContext::Top);
        }
        const U8* data = nullptr;
        S32       len  = read_bytes(r, data);
        if (!reader_ok(r) || len == -1) {
            return Term{.value = Literal{.value = Null{}}};
        }
        if (len < 0) {
            return Term{.value = Literal{.value = Unset{}}};
        }
        return decode_value_body(r, dtype, data, len, version, ValueContext::InList);
    }

    // ------------------------------------------------------------------------
    // query parameters
    // ------------------------------------------------------------------------
    void skip_value(Reader& r) {
        const U8* data = nullptr;
        (void)read_bytes(r, data);
    }

    // Structural pass over <query_parameters>; values are decoded later, once the
    // statement's keyspace (which follows them in v5) is known.
    RawQueryParameters read_raw_query_parameters(Reader& r, U8 version) {
        RawQueryParameters out{};
        out.params.consistency = read_u16(r);
        out.params.flags       = version >= 5 ? U32(read_s32(r)) : U32(read_u8(r));
        U32 flags              = out.params.flags;

        if (flags & query_flags::VALUES) {
            out.has_values = true;
            out.named      = (flags & query_flags::NAMES_FOR_VALUES) != 0;
            U16 n          = read_u16(r);
            for (U16 i = 0; i < n && reader_ok(r); i++) {
                RawValue rv{};
                if (out.named) {
                    rv.name = read_string(r);
                }
                rv.at = r.p;
                skip_value(r);
                push_back(out.raw_values, rv);
            }
        }
        out.params.skip_metadata = (flags & query_flags::SKIP_METADATA) != 0;
        if (flags & query_flags::PAGE_SIZE) {
            out.params.page_size = read_s32(r);
        }
        if (flags & query_flags::PAGING_STATE) {
            out.params.has_paging = true;
            skip_value(r);
        }
        if (flags & query_flags::SERIAL_CONSISTENCY) {
            (void)read_u16(r);
        }
        if (flags & query_flags::DEFAULT_TIMESTAMP) {
            out.params.timestamp = read_s64(r);
        }
        if (version >= 5) {
            if (flags & query_flags::KEYSPACE) {
                out.params.keyspace = read_string(r);
            }
            if (flags & query_flags::NOW_IN_SECONDS) {
                (void)read_s32(r);
            }
        }
        return out;
    }

    DynamicArray<Term> decode_bound_values(Reader& err, const RawQueryParameters& raw, const DynamicArray<prepared::BindVariable>& specs, U8 version) {
        DynamicArray<Term> values;
        if (!raw.named) {
            if (raw.raw_values.length != specs.length) {
                reader_fail_invalid_owned(err, fmt("Invalid amount of bind variables: expected %llu, got %llu", (unsigned long long)specs.length, (unsigned long long)raw.raw_values.length));
                return values;
            }
            for (U64 i = 0; i < specs.length && reader_ok(err); i++) {
                Reader vr{.p = raw.raw_values[i].at, .end = err.end};
                push_back(values, read_value_as_term(vr, specs[i].type, version, specs[i].in_list));
                if (!reader_ok(vr)) {
                    vr.invalid_error.length ? reader_fail_invalid_owned(err, AutoString8(vr.invalid_error)) : reader_fail_protocol(err, vr.protocol_error);
                }
            }
            return values;
        }

        DynamicArray<bool> filled;
        for (U64 i = 0; i < specs.length; i++) {
            push_back(values, Term{.value = Literal{.value = Unset{}}});
            push_back(filled, false);
        }
        for (const RawValue& rv : raw.raw_values) {
            bool matched = false;
            for (U64 i = 0; i < specs.length && reader_ok(err); i++) {
                if (String8(specs[i].name) != rv.name) {
                    continue;
                }
                matched = true;
                Reader vr{.p = rv.at, .end = err.end};
                values[i] = read_value_as_term(vr, specs[i].type, version, specs[i].in_list);
                filled[i] = true;
                if (!reader_ok(vr)) {
                    vr.invalid_error.length ? reader_fail_invalid_owned(err, AutoString8(vr.invalid_error)) : reader_fail_protocol(err, vr.protocol_error);
                }
            }
            if (!matched && reader_ok(err)) {
                reader_fail_invalid_owned(err, fmt("No bind variable named '%s'", (const char*)AutoString8(rv.name).c_str));
            }
        }
        for (U64 i = 0; i < specs.length && reader_ok(err); i++) {
            if (!filled[i] && version < 4) {
                reader_fail_invalid_owned(err, fmt("Missing value for bind variable '%s'", (const char*)specs[i].name.c_str));
            }
        }
        return values;
    }
}
