module;
#include <atomic>

module cql.column_types.uuid;

import plexdb.base;
import plexdb.os;

import cql.column_types;

namespace cql::column_types {
    // a version-1 UUID counts 100ns ticks from 1582-10-15
    constexpr S64 UUID_EPOCH_OFFSET_TICKS = 122192928000000000LL;
    constexpr S64 TICKS_PER_MS            = 10000;

    static U64 ticks_from_unix_ms(S64 unix_ms) {
        return U64(unix_ms * TICKS_PER_MS + UUID_EPOCH_OFFSET_TICKS);
    }

    static UUID timeuuid_at(U64 ticks, const Array<U8, 8>& clock_and_node) {
        UUID uuid{};
        uuid.value[0] = U8(ticks >> 24);
        uuid.value[1] = U8(ticks >> 16);
        uuid.value[2] = U8(ticks >> 8);
        uuid.value[3] = U8(ticks);
        uuid.value[4] = U8(ticks >> 40);
        uuid.value[5] = U8(ticks >> 32);
        uuid.value[6] = U8(0x10 | ((ticks >> 56) & 0x0f));
        uuid.value[7] = U8(ticks >> 48);
        for (U64 i = 0; i < 8; i++) {
            uuid.value[8 + i] = clock_and_node.values[i];
        }
        return uuid;
    }

    UUID random_uuid() {
        UUID uuid{};
        os::random_bytes(&uuid.value[0], UUID::length);
        uuid.value[6] = U8((uuid.value[6] & 0x0f) | 0x40);
        uuid.value[8] = U8((uuid.value[8] & 0x3f) | 0x80);
        return uuid;
    }

    U64 unique_ticks() {
        // @note the clock has millisecond resolution, so ties take the tick after the last one used
        static std::atomic<U64> last{0};
        U64                     now      = ticks_from_unix_ms(S64(os::unix_ms_now()));
        U64                     previous = last.load(std::memory_order_relaxed);
        while (!last.compare_exchange_weak(previous, max(now, previous + 1), std::memory_order_relaxed)) {
        }
        return max(now, previous + 1);
    }

    UUID now_timeuuid() {
        Array<U8, 8> clock_and_node{};
        os::random_bytes(clock_and_node.values, 2);
        clock_and_node.values[0] = U8(0x80 | (clock_and_node.values[0] & 0x3f));
        Array<U8, 6> node        = os::get_node_id();
        os::memory_copy(clock_and_node.values + 2, node.values, 6);
        return timeuuid_at(unique_ticks(), clock_and_node);
    }

    // @note the least and greatest clock and node, as signed bytes
    UUID min_timeuuid(S64 unix_ms) {
        return timeuuid_at(ticks_from_unix_ms(unix_ms), Array<U8, 8>{0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80});
    }

    UUID max_timeuuid(S64 unix_ms) {
        return timeuuid_at(ticks_from_unix_ms(unix_ms) + TICKS_PER_MS - 1, Array<U8, 8>{0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f});
    }

    S64 timeuuid_unix_ms(const UUID& uuid) {
        U64 ts = 0;
        ts |= U64(uuid.value[0]) << 24;
        ts |= U64(uuid.value[1]) << 16;
        ts |= U64(uuid.value[2]) << 8;
        ts |= U64(uuid.value[3]);
        ts |= U64(uuid.value[4]) << 40;
        ts |= U64(uuid.value[5]) << 32;
        ts |= U64(uuid.value[6] & 0x0f) << 56;
        ts |= U64(uuid.value[7]) << 48;
        return floor_divide(S64(ts) - UUID_EPOCH_OFFSET_TICKS, TICKS_PER_MS);
    }
}
