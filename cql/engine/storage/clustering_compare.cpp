module cql.engine.storage.clustering_compare;

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.language.types;
import cql.language.column_value;
import cql.language.statements;
import cql.language.codec;

using namespace plexdb;
using namespace cql::column_types;

namespace cql::clustering_compare {
    Ordering ClusteringKeyComparator::operator()(TArrayView<const U8, U16> a, TArrayView<const U8, U16> b) const noexcept {
        U16 pos_a = 0, pos_b = 0;
        for (U64 i = 0; i < this->columns.length; i++) {
            if (pos_a >= a.length || pos_b >= b.length) {
                break;
            }
            const type::Type& type   = this->columns[i].type;
            U64               size_a = codec::stored_size(a.ptr + pos_a, type);
            U64               size_b = codec::stored_size(b.ptr + pos_b, type);
            assert_true(pos_a + size_a <= a.length && pos_b + size_b <= b.length, "key component exceeds the key");
            // @profile a frozen collection, tuple or UDT component is decoded to compare it
            S32 cmp = type_matches_tag<type::Basic>(type.value)
                        ? codec::compare_stored(a.ptr + pos_a, size_a, b.ptr + pos_b, size_b, get<type::Basic>(type.value))
                        : compare_typed_values(
                              codec::decode_stored(a.ptr + pos_a, size_a, type),
                              codec::decode_stored(b.ptr + pos_b, size_b, type), type
                          );
            pos_a   = U16(pos_a + size_a);
            pos_b   = U16(pos_b + size_b);
            if (this->columns[i].direction == Sort::DESC) {
                cmp = -cmp;
            }
            if (cmp < 0) {
                return Ordering::Less;
            }
            if (cmp > 0) {
                return Ordering::Greater;
            }
        }
        return Ordering::Equal;
    }
}
