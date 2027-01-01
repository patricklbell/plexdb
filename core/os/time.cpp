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
    // @note every clock in this file goes through here
    static S64 clock_ns(clockid_t id) {
#if CORE_ENABLE_SHIMS
        if (Shims* shims = current_shims()) {
            return shims->clock_ns(id);
        }
#endif
        struct timespec ts;
        clock_gettime(id, &ts);
        return S64(ts.tv_sec) * 1'000'000'000 + S64(ts.tv_nsec);
    }

    S64 monotonic_us() {
        return clock_ns(CLOCK_MONOTONIC) / 1000;
    }

    U64 unix_ms_now() {
        return U64(clock_ns(CLOCK_REALTIME)) / 1'000'000;
    }

    S64 unix_us_now() {
        return clock_ns(CLOCK_REALTIME) / 1000;
    }

    S64 unix_days_now() {
        return static_cast<S64>(unix_ms_now() / 86400000_u64);
    }

    S64 unix_ns_since_midnight_now() {
        return clock_ns(CLOCK_REALTIME) % 86'400'000'000'000;
    }
#endif
}
