module;
#include <plexdb/macros/macros.h>
#if PLEXDB_OS_LINUX
#include <time.h>
#endif

module plexdb.os.time;

#if CORE_ENABLE_SHIMS
import plexdb.os.shims;
#endif

namespace plexdb::os {
#if PLEXDB_OS_LINUX
    static S64 read_clock(clockid_t id) {
        struct timespec ts;
        clock_gettime(id, &ts);
        return S64(ts.tv_sec) * 1'000'000'000 + S64(ts.tv_nsec);
    }

    // @note everything below reads time through these two
    static S64 monotonic_ns() {
#if CORE_ENABLE_SHIMS
        if (Shims* shims = current_shims()) {
            return shims->monotonic_ns();
        }
#endif
        return read_clock(CLOCK_MONOTONIC);
    }

    static S64 unix_ns() {
#if CORE_ENABLE_SHIMS
        if (Shims* shims = current_shims()) {
            return shims->unix_ns();
        }
#endif
        return read_clock(CLOCK_REALTIME);
    }

    S64 monotonic_us() {
        return monotonic_ns() / 1000;
    }

    U64 unix_ms_now() {
        return U64(unix_ns()) / 1'000'000;
    }

    S64 unix_us_now() {
        return unix_ns() / 1000;
    }

    S64 unix_days_now() {
        return static_cast<S64>(unix_ms_now() / 86400000_u64);
    }

    S64 unix_ns_since_midnight_now() {
        return unix_ns() % 86'400'000'000'000;
    }
#endif
}
