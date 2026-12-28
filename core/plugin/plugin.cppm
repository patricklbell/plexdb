module;
#include <atomic>
#include <plexb/plugin_abi/plugin_abi.h>

export module plexdb.plugin;

import plexdb.base.string;

namespace plexdb::plugin {
    // Assign `id_slot` unless another thread already did. Safe from any thread.
    void internal_register_producer(std::atomic<uint32_t>& id_slot, const char* name);
    void internal_unregister_producer(uint32_t id);
    void internal_register_stat(std::atomic<uint32_t>& id_slot, uint32_t producer_id, uint32_t stat_type, const char* name);
    void internal_unregister_stat(uint32_t producer_id, uint32_t stat_id);
    // Safe from any thread: consumers are called one event at a time.
    void dispatch(const PlexdbLogEvent& event);
    // False until a consumer registers, so that events take no lock when nothing listens.
    extern std::atomic<bool> has_consumers;
}

export namespace plexdb::plugin {
    inline constexpr bool enabled =
#ifdef PLEXDB_ENABLE_PLUGINS
        true;
#else
        false;
#endif

    // ========================================================================
    // log levels
    // ========================================================================
    enum class Level : uint32_t {
        Trace = PLEXDB_LOG_TRACE,
        Debug = PLEXDB_LOG_DEBUG,
        Info  = PLEXDB_LOG_INFO,
        Warn  = PLEXDB_LOG_WARN,
        Error = PLEXDB_LOG_ERROR,
    };

    inline constexpr const char* to_str(Level lvl) {
        switch (lvl) {
            case Level::Trace:
                return "TRACE";
            case Level::Debug:
                return "DEBUG";
            case Level::Info:
                return "INFO";
            case Level::Warn:
                return "WARN";
            case Level::Error:
                return "ERROR";
            default:
                return "???";
        }
    }

    // ========================================================================
    // producer
    //   @note lazy registration: ID is assigned on first use, not at construction.
    //   Construction order between producers and stats does not matter.
    //   When a consumer registers, all known producers are replayed (catch-up).
    // ========================================================================
    class Producer {
    public:
        mutable std::atomic<uint32_t> id;
        const char*                   name;

        Producer(const char* name)
            : id(0)
            , name(name) {
        }
        ~Producer() {
            if constexpr (enabled) {
                if (uint32_t v = id.load(std::memory_order_acquire)) {
                    internal_unregister_producer(v);
                }
            }
        }

        Producer(const Producer&)            = delete;
        Producer& operator=(const Producer&) = delete;
    };

    inline void ensure_registered(const Producer& p) {
        if constexpr (enabled) {
            if (p.id.load(std::memory_order_acquire) == 0) {
                internal_register_producer(p.id, p.name);
            }
        }
    }

    // ========================================================================
    // stat types
    // ========================================================================
    enum class StatType : uint32_t {
        Counter = PLEXDB_STAT_COUNTER, // monotonically increasing cumulative value
        Gauge   = PLEXDB_STAT_GAUGE,   // point-in-time measurement
    };

    // ========================================================================
    // stat
    //   @note lazy registration: producer and stat are both registered on first fire.
    //   Construction order does not matter.
    //   When a consumer registers, all known stats are replayed (catch-up).
    // ========================================================================
    class Stat {
    public:
        const Producer*               producer;
        mutable std::atomic<uint32_t> id;
        const char*                   name;
        StatType                      type;

        Stat(const Producer* producer, const char* name, StatType type = StatType::Gauge)
            : producer(producer)
            , id(0)
            , name(name)
            , type(type) {
        }
        ~Stat() {
            if constexpr (enabled) {
                if (uint32_t v = id.load(std::memory_order_acquire)) {
                    internal_unregister_stat(producer->id.load(std::memory_order_acquire), v);
                }
            }
        }

        Stat(const Stat&)            = delete;
        Stat& operator=(const Stat&) = delete;
    };

    inline void ensure_registered(const Stat& s) {
        if constexpr (enabled) {
            ensure_registered(*s.producer);
            if (s.id.load(std::memory_order_acquire) == 0) {
                internal_register_stat(s.id, s.producer->id.load(std::memory_order_acquire), static_cast<uint32_t>(s.type), s.name);
            }
        }
    }

    // False while nothing listens: check it before building a message that is costly to format.
    inline bool listening() {
        if constexpr (enabled) {
            return has_consumers.load(std::memory_order_acquire);
        } else {
            return false;
        }
    }

    // ========================================================================
    // messaging
    //   zero-overhead when disabled via if constexpr.
    // ========================================================================
    inline void message(const Producer& producer, Level level, const String8& text) {
        if constexpr (enabled) {
            ensure_registered(producer);
            if (!has_consumers.load(std::memory_order_acquire)) {
                return;
            }
            PlexdbLogEvent e{};
            e.type    = PLEXDB_LOG_MESSAGE;
            e.message = {producer.id.load(std::memory_order_acquire), static_cast<uint32_t>(level), text.data, text.length, nullptr, 0};
            dispatch(e);
        }
    }

    inline void message(const Producer& producer, Level level, const String8& text, const String8& message_id) {
        if constexpr (enabled) {
            ensure_registered(producer);
            if (!has_consumers.load(std::memory_order_acquire)) {
                return;
            }
            PlexdbLogEvent e{};
            e.type    = PLEXDB_LOG_MESSAGE;
            e.message = {producer.id.load(std::memory_order_acquire), static_cast<uint32_t>(level), text.data, text.length, message_id.data, message_id.length};
            dispatch(e);
        }
    }

    inline void message(const Producer& producer, const String8& text) {
        message(producer, Level::Info, text);
    }

    // ========================================================================
    // stats
    //   structured numeric events for realtime metrics.
    // ========================================================================
    inline void stat(const Stat& s, int64_t value) {
        if constexpr (enabled) {
            ensure_registered(s);
            if (!has_consumers.load(std::memory_order_acquire)) {
                return;
            }
            PlexdbLogEvent e{};
            e.type = PLEXDB_LOG_STAT;
            e.stat = {s.producer->id.load(std::memory_order_acquire), s.id.load(std::memory_order_acquire), value};
            dispatch(e);
        }
    }

}
