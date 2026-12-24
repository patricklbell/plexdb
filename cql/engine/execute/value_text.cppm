export module cql.engine.execute.value_text;

import plexdb.base;

import cql.language.column_value;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

// Values as Cassandra prints them, which is as Java does.
export namespace cql {
    // The text CAST(v AS text) gives.
    AutoString8 value_text(const ColumnValue& v, type::Basic t);

    // Float.toString of `v` when `single`, else Double.toString.
    AutoString8 java_float_text(F64 v, bool single);

    // `yyyy-mm-dd<separator>hh:mm:ss.fffZ`
    AutoString8 timestamp_text(S64 unix_ms, String8 separator);
}
