export module cql.engine.language.literal_widen;

import plexdb.base;
import cql.column_types;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

// Widens a generic CQL literal (integer, float or string) into a type without literal syntax
// of its own: varint, decimal and inet.
export namespace cql {
    VarInt varint_from_s64(S64 v);
    // The low 64 bits of the magnitude, sign applied: an out-of-range literal wraps mod 2^64.
    S64 s64_from_varint_truncating(const VarInt& v);
    // Empty when `v` does not fit in S64.
    Optional<S64> try_s64_from_varint(const VarInt& v);
    // The shortest decimal that round-trips `v` (19.99, not its binary expansion).
    Decimal decimal_from_f64(F64 v);

    // Parses a dotted-quad IPv4 or colon-hex IPv6 address.
    Optional<Inet> inet_from_string(String8 s);
}
