export module cql.engine.execute.literal_widen;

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

    // A date's stored value: its days since the epoch plus 2^31, as the native protocol sends it.
    constexpr S64 DATE_EPOCH_OFFSET_DAYS = S64(1) << 31;
    S32           date_from_days(S64 days_since_epoch);
    S64           days_from_date(S32 date);
    S64           days_from_civil(S64 year, U32 month, U32 day);
    void          civil_from_days(S64 days, S64& year, U32& month, U32& day);

    // `yyyy-mm-dd`, or the stored value as an unsigned integer.
    Optional<S32> date_from_string(String8 s);
    // `hh:mm:ss[.fffffffff]`, or nanoseconds since midnight as an integer: nanoseconds since midnight.
    Optional<S64> time_from_string(String8 s);
    // ISO 8601 `yyyy-mm-dd[(T| )hh:mm[:ss[.fff]]][zone]`, UTC when no zone is given, or
    // milliseconds since the epoch as an integer: milliseconds since the epoch.
    Optional<S64> timestamp_from_string(String8 s);
}
