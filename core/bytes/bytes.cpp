module plexdb.bytes;

namespace plexdb {
    ByteReader reader_of(TArrayView<const U8> bytes) {
        return {.ptr = bytes.ptr, .end = bytes.ptr + bytes.length};
    }

    U64 remaining(const ByteReader& r) {
        return U64(r.end - r.ptr);
    }

    TArrayView<const U8> take_bytes(ByteReader& r, U64 length) {
        assert_true_always(remaining(r) >= length, "read past the end of a record");
        TArrayView<const U8> bytes{r.ptr, length};
        r.ptr += length;
        return bytes;
    }

    // @profile copies into the array's spare capacity, where resize would clear it first
    void put_bytes(DynamicArray<U8>& out, const void* src, U64 length) {
        if (length == 0) {
            return;
        }
        U64 needed = out.length + length;
        if (needed > out.capacity) {
            reserve(out, max(needed, 2 * out.capacity));
        }
        os::memory_copy(out.ptr + out.length, src, length);
        out.length = needed;
    }
}
