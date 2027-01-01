export module cql.language.codec;

import plexdb.base;
import plexdb.bytes;
import plexdb.os;
import plexdb.dynamic.containers;

import cql.language.column_value;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

// A value's body is its CQL native protocol serialization (native protocol spec §6): big-endian
// integers and IEEE floats, raw text, blob, uuid and inet bytes, two's-complement varints, vint
// durations, and collections of [bytes] elements behind an [int] count.
//
// A stored value is its body, behind a 4-byte big-endian length unless its type has a fixed
// width, so a stored variable-width value is byte for byte a native [bytes] value.
export namespace cql::codec {
    constexpr U64 LENGTH_PREFIX_BYTES = 4;

    template<typename T>
    T host_to_big_endian(T v) {
        static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);
        if constexpr (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__ || sizeof(T) == 1) {
            return v;
        } else if constexpr (sizeof(T) == 2) {
            return T(__builtin_bswap16(U16(v)));
        } else if constexpr (sizeof(T) == 4) {
            return T(__builtin_bswap32(U32(v)));
        } else {
            return T(__builtin_bswap64(U64(v)));
        }
    }

    template<typename T>
    T load_be(const U8* p) {
        return host_to_big_endian(os::memory_cast<T>(p));
    }

    template<typename T>
    void store_be(U8* p, T v) {
        T be = host_to_big_endian(v);
        os::memory_copy(p, &be, sizeof(be));
    }

    // body width of a fixed-width type, 0 when it varies
    U64 fixed_width(type::Basic b);
    U64 fixed_width(const type::Type& t);
    // width of a vector element, 0 when each is preceded by its length as an unsigned vint
    // @note smallint, tinyint, date and time are written with lengths, as in cassandra
    U64 vector_element_width(const type::Type& t);

    // whether `v` is in the ColumnValue arm that holds values of `b`
    bool holds(const ColumnValue& v, type::Basic b);

    void append_body(DynamicArray<U8>& out, const ColumnValue& v, const type::Type& t);
    void append_stored(DynamicArray<U8>& out, const ColumnValue& v, const type::Type& t);
    // a native [bytes] value: an [int] length, -1 for null, then the body
    void append_value(DynamicArray<U8>& out, const ColumnValue& v, const type::Type& t);
    // the same from its body
    void append_value(DynamicArray<U8>& out, TArrayView<const U8> body);

    // takes the [bytes] value `r` starts with
    // @note asserts on a malformed value, in release too when it would read past the end
    ColumnValue take_value(ByteReader& r, const type::Type& t);

    // byte size of the stored value at `p`, which must hold its length prefix when variable-width
    U64 stored_size(const U8* p, type::Basic b);
    U64 stored_size(const U8* p, const type::Type& t);

    // the stored value `r` starts with; the first is empty, and takes nothing, when `r` ends before it does
    Optional<TArrayView<const U8>> try_take_stored(ByteReader& r, const type::Type& t);
    TArrayView<const U8>           take_stored(ByteReader& r, const type::Type& t);
    TArrayView<const U8>           stored_body(TArrayView<const U8> stored, const type::Type& t);

    // @note asserts on a malformed body, in release too when it would read past the end; validate
    // untrusted bytes first
    ColumnValue decode_body(const U8* p, U64 len, type::Basic b);
    ColumnValue decode_body(const U8* p, U64 len, const type::Type& t);
    ColumnValue decode_stored(const U8* p, U64 size, type::Basic b);
    ColumnValue decode_stored(const U8* p, U64 size, const type::Type& t);

    // compare_column_value over two stored values, without allocating except for varint and decimal
    S32 compare_stored(const U8* a, U64 a_size, const U8* b, U64 b_size, type::Basic t);
}
