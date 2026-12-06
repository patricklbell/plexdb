export module cql.column_types.vint;

import plexdb.base;

import cql.column_types.io;

using namespace plexdb;

// Cassandra's VIntCoding: a variable-length unsigned encoding whose first byte's leading run of
// 1-bits counts the extra bytes that follow (0 to 8). Signed values are zigzag-encoded first.
// The native protocol uses signed vints for duration fields and unsigned vints for the lengths
// of variable-width vector elements.
export namespace cql::vint {
    U64  encoded_length(S64 value);
    void write(io::Writer w, S64 value);
    S64  read(const U8*& p, const U8* end);

    void write_unsigned(io::Writer w, U64 value);
    // false, leaving `p` unspecified, when the encoding runs past `end`
    bool try_read_unsigned(const U8*& p, const U8* end, U64& out);
}
