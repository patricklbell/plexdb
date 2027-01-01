module cql.language.codec;

import plexdb.base;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.dynamic.containers;

import cql.column_types.io;
import cql.column_types.twos_complement;
import cql.column_types.vint;
import cql.language.column_value;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

namespace cql::codec {
    U64 fixed_width(type::Basic b) {
        switch (b) {
            case type::Basic::boolean:
            case type::Basic::tinyint:
                return 1;
            case type::Basic::smallint:
                return 2;
            case type::Basic::int_:
            case type::Basic::date:
            case type::Basic::float_:
                return 4;
            case type::Basic::bigint:
            case type::Basic::timestamp:
            case type::Basic::counter:
            case type::Basic::time:
            case type::Basic::double_:
                return 8;
            case type::Basic::uuid:
            case type::Basic::timeuuid:
                return UUID::length;
            case type::Basic::ascii:
            case type::Basic::text:
            case type::Basic::varchar:
            case type::Basic::blob:
            case type::Basic::hex:
            case type::Basic::inet:
            case type::Basic::varint:
            case type::Basic::decimal:
            case type::Basic::duration:
                return 0;
            case type::Basic::COUNT:
                break;
        }
        assert_true(false, "invalid basic type");
        return 0;
    }

    U64 fixed_width(const type::Type& t) {
        return type_matches_tag<type::Basic>(t.value) ? fixed_width(get<type::Basic>(t.value)) : 0;
    }

    U64 vector_element_width(const type::Type& t) {
        if (type_matches_tag<type::Vector>(t.value)) {
            const type::Vector& v = get<type::Vector>(t.value);
            return U64(v.count) * vector_element_width(v.element);
        }
        if (!type_matches_tag<type::Basic>(t.value)) {
            return 0;
        }
        switch (get<type::Basic>(t.value)) {
            case type::Basic::boolean:
            case type::Basic::int_:
            case type::Basic::float_:
            case type::Basic::bigint:
            case type::Basic::timestamp:
            case type::Basic::counter:
            case type::Basic::double_:
            case type::Basic::uuid:
            case type::Basic::timeuuid:
                return fixed_width(get<type::Basic>(t.value));
            default:
                return 0;
        }
    }

    bool holds(const ColumnValue& v, type::Basic b) {
        switch (b) {
            case type::Basic::boolean:
            case type::Basic::tinyint:
                return type_matches_tag<U8>(v);
            case type::Basic::smallint:
                return type_matches_tag<S16>(v);
            case type::Basic::int_:
            case type::Basic::date:
                return type_matches_tag<S32>(v);
            case type::Basic::bigint:
            case type::Basic::timestamp:
            case type::Basic::counter:
            case type::Basic::time:
                return type_matches_tag<S64>(v);
            case type::Basic::float_:
                return type_matches_tag<F32>(v);
            case type::Basic::double_:
                return type_matches_tag<F64>(v);
            case type::Basic::ascii:
            case type::Basic::text:
            case type::Basic::varchar:
                return type_matches_tag<AutoString8>(v);
            case type::Basic::blob:
            case type::Basic::hex:
                return type_matches_tag<Blob>(v);
            case type::Basic::uuid:
            case type::Basic::timeuuid:
                return type_matches_tag<UUID>(v);
            case type::Basic::inet:
                return type_matches_tag<Inet>(v);
            case type::Basic::varint:
                return type_matches_tag<VarInt>(v);
            case type::Basic::decimal:
                return type_matches_tag<Decimal>(v);
            case type::Basic::duration:
                return type_matches_tag<Duration>(v);
            case type::Basic::COUNT:
                break;
        }
        return false;
    }

    // ========================================================================
    // encode
    // ========================================================================
    template<typename T>
    static void append_be(DynamicArray<U8>& out, T v) {
        U8 bytes[sizeof(T)];
        store_be(bytes, v);
        put_bytes(out, bytes, sizeof(T));
    }

    static U64 begin_length(DynamicArray<U8>& out) {
        U64 at = out.length;
        resize(out, at + LENGTH_PREFIX_BYTES);
        return at;
    }

    static void end_length(DynamicArray<U8>& out, U64 at) {
        U64 length = out.length - at - LENGTH_PREFIX_BYTES;
        assert_true(length <= U64(MAX_S32), "value longer than a native [bytes] length can hold");
        store_be(out.ptr + at, S32(length));
    }

    static void append_varint(DynamicArray<U8>& out, const VarInt& v) {
        auto sink = io::sync_buffer_writer(out);
        twos_complement::write(io::to_writer(sink), v.negative, v.magnitude.ptr, v.magnitude.length);
    }

    static void append_vector_element(DynamicArray<U8>& out, const ColumnValue& v, const type::Type& element) {
        assert_true(!type_matches_tag<Null>(v), "vector elements cannot be null");
        if (vector_element_width(element) != 0) {
            append_body(out, v, element);
            return;
        }
        DynamicArray<U8> body;
        append_body(body, v, element);
        auto sink = io::sync_buffer_writer(out);
        vint::write_unsigned(io::to_writer(sink), body.length);
        put_bytes(out, body.ptr, body.length);
    }

    static void append_array(DynamicArray<U8>& out, const DynamicArray<NestedColumnValue>& v, const type::Type& t) {
        if (type_matches_tag<type::List>(t.value)) {
            const type::Type& element = get<type::List>(t.value).element;
            append_be(out, S32(v.length));
            for (const auto& e : v) {
                append_value(out, e.value, element);
            }
        } else if (type_matches_tag<type::Vector>(t.value)) {
            const auto& vec = get<type::Vector>(t.value);
            assert_true(v.length == vec.count, "vector value does not match its dimension");
            for (const auto& e : v) {
                append_vector_element(out, e.value, vec.element);
            }
        } else {
            // one [bytes] per field and no count
            // @note trailing null UDT fields are omitted so keys stay equal after ALTER TYPE ADD
            const bool        is_tuple    = type_matches_tag<type::Tuple>(t.value);
            const type::Type* field_types = is_tuple ? get<type::Tuple>(t.value).elements.ptr : get<type::UdtRef>(t.value).udt->field_types.ptr;
            U64               field_count = is_tuple ? get<type::Tuple>(t.value).elements.length : get<type::UdtRef>(t.value).udt->field_types.length;
            assert_true(v.length <= field_count, "tuple or UDT value has more fields than its type");
            U64 written = v.length;
            // @note the first field is always written: a value of zero bytes reads as null
            while (!is_tuple && written > 1 && type_matches_tag<Null>(v[written - 1].value)) {
                written--;
            }
            for (U64 i = 0; i < written; i++) {
                append_value(out, v[i].value, field_types[i]);
            }
        }
    }

    void append_body(DynamicArray<U8>& out, const ColumnValue& value, const type::Type& t) {
        visit(value, [&](const auto& v) {
            using T = Decay<decltype(v)>;
            if constexpr (SameAs<T, U8> || SameAs<T, S16> || SameAs<T, S32> || SameAs<T, S64>) {
                append_be(out, v);
            } else if constexpr (SameAs<T, F32>) {
                append_be(out, os::memory_cast<U32>(&v));
            } else if constexpr (SameAs<T, F64>) {
                append_be(out, os::memory_cast<U64>(&v));
            } else if constexpr (SameAs<T, AutoString8>) {
                put_bytes(out, v.c_str, v.length);
            } else if constexpr (SameAs<T, Blob>) {
                put_bytes(out, v.value.ptr, v.value.length);
            } else if constexpr (SameAs<T, UUID>) {
                put_bytes(out, &v.value[0], UUID::length);
            } else if constexpr (SameAs<T, Inet>) {
                put_bytes(out, v.is_v6 ? &v.v6[0] : &v.v4[0], v.is_v6 ? 16 : 4);
            } else if constexpr (SameAs<T, VarInt>) {
                append_varint(out, v);
            } else if constexpr (SameAs<T, Decimal>) {
                append_be(out, v.scale);
                append_varint(out, v.unscaled);
            } else if constexpr (SameAs<T, Duration>) {
                auto       sink = io::sync_buffer_writer(out);
                io::Writer w    = io::to_writer(sink);
                vint::write(w, S64(v.months));
                vint::write(w, S64(v.days));
                vint::write(w, v.nanoseconds);
            } else if constexpr (SameAs<T, DynamicArray<NestedColumnValue>>) {
                append_array(out, v, t);
            } else if constexpr (SameAs<T, DynamicTaggedSet<NestedColumnValue>>) {
                // @note sets and maps are hash containers; Cassandra orders them by key
                const type::Type& key = get<type::Set>(t.value).key;
                append_be(out, S32(length(v)));
                for (const auto* e : sorted_set_elements(v, key)) {
                    append_value(out, e->value, key);
                }
            } else if constexpr (SameAs<T, DynamicTaggedMap<NestedColumnValue, NestedColumnValue>>) {
                const auto& m = get<type::Map>(t.value);
                append_be(out, S32(length(v)));
                for (const auto* e : sorted_map_entries(v, m.key)) {
                    append_value(out, e->first.value, m.key);
                    append_value(out, e->second.value, m.value);
                }
            } else if constexpr (SameAs<T, Empty>) {
                // zero bytes
            } else if constexpr (SameAs<T, Null>) {
                assert_true(false, "null has no body");
            } else {
                static_assert(!SameAs<T, T>, "missing body encoding");
            }
        });
    }

    void append_stored(DynamicArray<U8>& out, const ColumnValue& v, const type::Type& t) {
        if (fixed_width(t) != 0) {
            append_body(out, v, t);
            return;
        }
        U64 at = begin_length(out);
        append_body(out, v, t);
        end_length(out, at);
    }

    void append_value(DynamicArray<U8>& out, const ColumnValue& v, const type::Type& t) {
        if (type_matches_tag<Null>(v)) {
            append_be(out, S32(-1));
            return;
        }
        U64 at = begin_length(out);
        append_body(out, v, t);
        end_length(out, at);
    }

    void append_value(DynamicArray<U8>& out, TArrayView<const U8> body) {
        assert_true(body.length <= U64(MAX_S32), "value longer than a native [bytes] length can hold");
        append_be(out, S32(body.length));
        put_bytes(out, body.ptr, body.length);
    }

    // ========================================================================
    // decode
    // ========================================================================
    U64 stored_size(const U8* p, type::Basic b) {
        U64 width = fixed_width(b);
        return width != 0 ? width : LENGTH_PREFIX_BYTES + load_be<U32>(p);
    }

    U64 stored_size(const U8* p, const type::Type& t) {
        U64 width = fixed_width(t);
        return width != 0 ? width : LENGTH_PREFIX_BYTES + load_be<U32>(p);
    }

    // size of the stored value `r` starts with, 0 when `r` ends before it does
    static U64 whole_stored_size(const ByteReader& r, const type::Type& t) {
        U64 left = remaining(r);
        U64 size = fixed_width(t);
        if (size == 0 && left >= LENGTH_PREFIX_BYTES) {
            size = LENGTH_PREFIX_BYTES + load_be<U32>(r.ptr);
        }
        return size <= left ? size : 0;
    }

    Optional<TArrayView<const U8>> try_take_stored(ByteReader& r, const type::Type& t) {
        U64 size = whole_stored_size(r, t);
        if (size == 0) {
            return {};
        }
        return take_bytes(r, size);
    }

    TArrayView<const U8> take_stored(ByteReader& r, const type::Type& t) {
        U64 size = whole_stored_size(r, t);
        assert_true_always(size != 0, "a stored value exceeds its record");
        return take_bytes(r, size);
    }

    TArrayView<const U8> stored_body(TArrayView<const U8> stored, const type::Type& t) {
        U64 prefix = fixed_width(t) != 0 ? 0 : LENGTH_PREFIX_BYTES;
        return {stored.ptr + prefix, stored.length - prefix};
    }

    static VarInt decode_varint(const U8* p, U64 len) {
        twos_complement::Decoded d = twos_complement::read(p, len);
        return VarInt{.negative = d.negative, .magnitude = move(d.magnitude)};
    }

    ColumnValue decode_body(const U8* p, U64 len, type::Basic b) {
        U64 width = fixed_width(b);
        assert_true(width == 0 || len == width, "fixed-width value has the wrong length");
        switch (b) {
            case type::Basic::boolean:
                return ColumnValue{U8(p[0] != 0)};
            case type::Basic::tinyint:
                return ColumnValue{p[0]};
            case type::Basic::smallint:
                return ColumnValue{load_be<S16>(p)};
            case type::Basic::int_:
            case type::Basic::date:
                return ColumnValue{load_be<S32>(p)};
            case type::Basic::bigint:
            case type::Basic::timestamp:
            case type::Basic::counter:
            case type::Basic::time:
                return ColumnValue{load_be<S64>(p)};
            case type::Basic::float_: {
                U32 bits = load_be<U32>(p);
                return ColumnValue{os::memory_cast<F32>(&bits)};
            }
            case type::Basic::double_: {
                U64 bits = load_be<U64>(p);
                return ColumnValue{os::memory_cast<F64>(&bits)};
            }
            case type::Basic::ascii:
            case type::Basic::text:
            case type::Basic::varchar:
                return ColumnValue{AutoString8(p, len)};
            case type::Basic::blob:
            case type::Basic::hex: {
                Blob v{};
                put_bytes(v.value, p, len);
                return ColumnValue{move(v)};
            }
            case type::Basic::uuid:
            case type::Basic::timeuuid: {
                UUID v{};
                os::memory_copy(&v.value[0], p, UUID::length);
                return ColumnValue{v};
            }
            case type::Basic::inet: {
                assert_true(len == 4 || len == 16, "inet value is neither 4 nor 16 bytes");
                Inet v{};
                v.is_v6 = len == 16;
                os::memory_copy(v.is_v6 ? &v.v6[0] : &v.v4[0], p, len);
                return ColumnValue{v};
            }
            case type::Basic::varint:
                return ColumnValue{decode_varint(p, len)};
            case type::Basic::decimal: {
                assert_true(len >= 4, "decimal value is missing its scale");
                return ColumnValue{
                    Decimal{.scale = load_be<S32>(p), .unscaled = decode_varint(p + 4, len - 4)}
                };
            }
            case type::Basic::duration: {
                const U8* q   = p;
                const U8* end = p + len;
                Duration  v{};
                v.months      = S32(vint::read(q, end));
                v.days        = S32(vint::read(q, end));
                v.nanoseconds = vint::read(q, end);
                assert_true(q == end, "duration value has trailing bytes");
                return ColumnValue{v};
            }
            case type::Basic::COUNT:
                break;
        }
        assert_true(false, "invalid basic type");
        return ColumnValue{Null{}};
    }

    ColumnValue decode_value(const U8*& p, const U8* end, const type::Type& t) {
        assert_true(U64(end - p) >= LENGTH_PREFIX_BYTES, "truncated value length");
        S32 len = load_be<S32>(p);
        p += LENGTH_PREFIX_BYTES;
        if (len < 0) {
            return ColumnValue{Null{}};
        }
        assert_true(U64(end - p) >= U64(len), "truncated value");
        ColumnValue v = decode_body(p, U64(len), t);
        p += len;
        return v;
    }

    static S32 decode_count(const U8*& p, const U8* end) {
        assert_true(U64(end - p) >= 4, "truncated collection count");
        S32 n = load_be<S32>(p);
        p += 4;
        assert_true(n >= 0, "negative collection count");
        return n;
    }

    static DynamicArray<NestedColumnValue> decode_fields(const U8* p, const U8* end, const type::Type* field_types, U64 field_count) {
        DynamicArray<NestedColumnValue> fields;
        while (p < end) {
            assert_true(fields.length < field_count, "tuple or UDT value has more fields than its type");
            push_back(fields, NestedColumnValue{decode_value(p, end, field_types[fields.length])});
        }
        while (fields.length < field_count) {
            push_back(fields, NestedColumnValue{ColumnValue{Null{}}});
        }
        return fields;
    }

    ColumnValue decode_body(const U8* p, U64 len, const type::Type& t) {
        const U8* end = p + len;
        return visit(t.value, [&](const auto& tv) -> ColumnValue {
            using T = RemoveCVRef<decltype(tv)>;
            if constexpr (SameAs<T, type::Basic>) {
                return decode_body(p, len, tv);
            } else if constexpr (SameAs<T, type::List>) {
                S32                             n = decode_count(p, end);
                DynamicArray<NestedColumnValue> out;
                for (S32 i = 0; i < n; i++) {
                    push_back(out, NestedColumnValue{decode_value(p, end, tv.element)});
                }
                assert_true(p == end, "list value has trailing bytes");
                return ColumnValue{move(out)};
            } else if constexpr (SameAs<T, type::Set>) {
                S32                                 n = decode_count(p, end);
                DynamicTaggedSet<NestedColumnValue> out{};
                for (S32 i = 0; i < n; i++) {
                    insert(out, NestedColumnValue{decode_value(p, end, tv.key)});
                }
                assert_true(p == end, "set value has trailing bytes");
                return ColumnValue{move(out)};
            } else if constexpr (SameAs<T, type::Map>) {
                S32                                                    n = decode_count(p, end);
                DynamicTaggedMap<NestedColumnValue, NestedColumnValue> out{};
                for (S32 i = 0; i < n; i++) {
                    NestedColumnValue k{decode_value(p, end, tv.key)};
                    NestedColumnValue v{decode_value(p, end, tv.value)};
                    insert(out, move(k), move(v));
                }
                assert_true(p == end, "map value has trailing bytes");
                return ColumnValue{move(out)};
            } else if constexpr (SameAs<T, type::Vector>) {
                U64                             width = vector_element_width(tv.element);
                DynamicArray<NestedColumnValue> out;
                for (U64 i = 0; i < tv.count; i++) {
                    U64 element_len = width;
                    if (width == 0) {
                        bool ok = vint::try_read_unsigned(p, end, element_len);
                        assert_true(ok, "truncated vector element length");
                    }
                    assert_true(U64(end - p) >= element_len, "truncated vector element");
                    push_back(out, NestedColumnValue{decode_body(p, element_len, tv.element)});
                    p += element_len;
                }
                assert_true(p == end, "vector value has trailing bytes");
                return ColumnValue{move(out)};
            } else if constexpr (SameAs<T, type::Tuple>) {
                return ColumnValue{decode_fields(p, end, tv.elements.ptr, tv.elements.length)};
            } else if constexpr (SameAs<T, type::UdtRef>) {
                return ColumnValue{decode_fields(p, end, tv.udt->field_types.ptr, tv.udt->field_types.length)};
            } else {
                static_assert(!SameAs<T, T>, "missing body decoding");
            }
        });
    }

    ColumnValue decode_stored(const U8* p, U64 size, type::Basic b) {
        U64 prefix = fixed_width(b) != 0 ? 0 : LENGTH_PREFIX_BYTES;
        return decode_body(p + prefix, size - prefix, b);
    }

    ColumnValue decode_stored(const U8* p, U64 size, const type::Type& t) {
        TArrayView<const U8> body = stored_body({p, size}, t);
        return decode_body(body.ptr, body.length, t);
    }

    // ========================================================================
    // compare
    // ========================================================================
    S32 compare_stored(const U8* a, U64 a_size, const U8* b, U64 b_size, type::Basic t) {
        switch (t) {
            case type::Basic::ascii:
            case type::Basic::text:
            case type::Basic::varchar:
            case type::Basic::blob:
            case type::Basic::hex: {
                U64 a_len = a_size - LENGTH_PREFIX_BYTES;
                U64 b_len = b_size - LENGTH_PREFIX_BYTES;
                U64 n     = min(a_len, b_len);
                S32 c     = n > 0 ? os::memory_compare(a + LENGTH_PREFIX_BYTES, b + LENGTH_PREFIX_BYTES, n) : 0;
                if (c != 0) {
                    return c < 0 ? -1 : 1;
                }
                return a_len < b_len ? -1 : (a_len > b_len ? 1 : 0);
            }
            default:
                return compare_column_value(decode_stored(a, a_size, t), decode_stored(b, b_size, t), t);
        }
    }
}
