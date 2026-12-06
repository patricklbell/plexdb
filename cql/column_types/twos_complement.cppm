export module cql.column_types.twos_complement;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.column_types.io;

using namespace plexdb;

// Minimal-length two's complement bytes: the `varint` wire format, and `decimal`'s unscaled
// value (native protocol spec §5.24). Partition tokens hash the same bytes.
export namespace cql::twos_complement {
    U64  length(bool negative, const U8* magnitude, U64 magnitude_len);
    void write(io::Writer w, bool negative, const U8* magnitude, U64 magnitude_len);

    struct Decoded {
        bool             negative;
        DynamicArray<U8> magnitude;
    };
    Decoded read(const U8* data, U64 len);
}
