module cql.engine.storage.io.codec;
import cql.column_types.io;
import cql.language.codec;

import plexdb.base;
import plexdb.tagged_union;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.language.column_value;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

namespace cql::io {
    bool can_write_column_value(const ColumnValue& value, const type::Type& cdtype) {
        if (type_matches_tag<type::Basic>(cdtype.value)) {
            return type_matches_tag<Null>(value) || type_matches_tag<Empty>(value) || codec::holds(value, get<type::Basic>(cdtype.value));
        }
        return visit(value, [&cdtype](const auto& v) -> bool {
            using T = Decay<decltype(v)>;
            if constexpr (IsInTypeList<T, ColumnValueBasicTypes>) {
                return false;
            } else if constexpr (SameAs<T, DynamicArray<NestedColumnValue>>) {
                return type_matches_tag<type::List>(cdtype.value) || type_matches_tag<type::Vector>(cdtype.value) || type_matches_tag<type::Tuple>(cdtype.value) || type_matches_tag<type::UdtRef>(cdtype.value);
            } else if constexpr (SameAs<T, DynamicTaggedSet<NestedColumnValue>>) {
                return type_matches_tag<type::Set>(cdtype.value);
            } else if constexpr (SameAs<T, DynamicTaggedMap<NestedColumnValue, NestedColumnValue>>) {
                return type_matches_tag<type::Map>(cdtype.value);
            } else if constexpr (SameAs<T, Null>) {
                return true;
            } else if constexpr (SameAs<T, Empty>) {
                return false;
            } else {
                static_assert(!SameAs<T, T>, "missing type case");
            }
        });
    }

    void write_column_value(DynamicArray<U8>& out, const ColumnValue& value, const type::Type& cdtype) {
        assert_true(can_write_column_value(value, cdtype), "invalid type to write for cdtype " + to_str(cdtype));
        // @note a null is recorded in the column mask and has no stored bytes
        if (!type_matches_tag<Null>(value)) {
            codec::append_stored(out, value, cdtype);
        }
    }
}
