export module cql.engine.storage.io.codec;

export import cql.column_types.io;

import plexdb.base;
import plexdb.tagged_union;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.language.column_value;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::io {
    bool can_write_column_value(const ColumnValue& value, const type::Type& cdtype);
    // appends `value` in its stored form (see cql.language.codec)
    void write_column_value(DynamicArray<U8>& out, const ColumnValue& value, const type::Type& cdtype);
}
