module cql.engine.storage.clustering_compare;

import plexdb.base;
import plexdb.os;
import plexdb.btree.policy;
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

    // the order of one column as the highest `width` bits of a number, width 0 when it has none
    struct ColumnHead {
        U64  bits     = 0;
        U32  width    = 0;
        bool is_whole = false; // equal bits mean equal columns
    };

    template<typename T>
    static ColumnHead integer_head(const U8* stored, U64 sign) {
        constexpr U32 WIDTH = sizeof(T) * 8;
        return {.bits = (U64(codec::load_be<T>(stored)) ^ (sign << (WIDTH - 1))) << (64 - WIDTH), .width = WIDTH, .is_whole = true};
    }

    static ColumnHead column_head(const U8* stored, U64 size, const type::Type& type) {
        switch (get<type::Basic>(type.value)) {
            case type::Basic::bigint:
            case type::Basic::timestamp:
            case type::Basic::counter:
            case type::Basic::time:
                return integer_head<U64>(stored, 1);
            case type::Basic::int_:
                return integer_head<U32>(stored, 1);
            case type::Basic::date:
                return integer_head<U32>(stored, 0);
            case type::Basic::smallint:
                return integer_head<U16>(stored, 1);
            case type::Basic::tinyint:
                return integer_head<U8>(stored, 1);
            case type::Basic::timeuuid: {
                // the timestamp: time_low, time_mid, and time_hi without the version above it
                U64 time = U64(codec::load_be<U16>(stored + 6) & 0x0FFF) << 48 | U64(codec::load_be<U16>(stored + 4)) << 32 | codec::load_be<U32>(stored);
                return {.bits = time << 4, .width = 60};
            }
            case type::Basic::ascii:
            case type::Basic::text:
            case type::Basic::varchar:
            case type::Basic::blob:
            case type::Basic::hex:
            case type::Basic::inet: {
                TArrayView<const U8> body = codec::stored_body({stored, size}, type);
                return {.bits = btree::leading_bits(body.ptr, body.length), .width = 64};
            }
            default:
                return {};
        }
    }

    btree::KeyHead ClusteringKeyComparator::head(TArrayView<const U8, U16> key) const noexcept {
        btree::KeyHead head{.bits = 0, .mask = MAX_U64};
        U32            used = 0;
        U64            pos  = 0;
        for (U64 i = 0; i < this->columns.length && used < 64; i++) {
            if (pos >= key.length) {
                head.mask = ~(MAX_U64 >> used);
                break;
            }
            const type::Type& type = this->columns[i].type;
            if (!type_matches_tag<type::Basic>(type.value)) {
                break;
            }
            U64        size   = codec::stored_size(key.ptr + pos, type);
            ColumnHead column = column_head(key.ptr + pos, size, type);
            if (column.width == 0) {
                break;
            }
            U64 flip = this->columns[i].direction == Sort::DESC ? ~(column.width == 64 ? 0 : MAX_U64 >> column.width) : 0;
            head.bits |= (column.bits ^ flip) >> used;
            if (!column.is_whole) {
                break;
            }
            used += column.width;
            pos += size;
        }
        return head;
    }
}
