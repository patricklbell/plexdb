export module plexdb.bytes;

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;

export namespace plexdb {
    // the bytes left to read of a serialized record
    // @note taking more than are left asserts, in release too
    struct ByteReader {
        const U8* ptr = nullptr;
        const U8* end = nullptr;
    };

    ByteReader reader_of(TArrayView<const U8> bytes);
    U64        remaining(const ByteReader& r);

    TArrayView<const U8> take_bytes(ByteReader& r, U64 length);

    template<typename T>
        requires TriviallyCopyable<T>
    T take(ByteReader& r) {
        assert_true_always(U64(r.end - r.ptr) >= sizeof(T), "read past the end of a record");
        T v = os::memory_cast<T>(r.ptr);
        r.ptr += sizeof(T);
        return v;
    }

    void put_bytes(DynamicArray<U8>& out, const void* src, U64 length);

    template<typename T>
        requires TriviallyCopyable<T>
    void put(DynamicArray<U8>& out, const T& v) {
        put_bytes(out, &v, sizeof(T));
    }
}
