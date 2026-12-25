module;
#include <atomic>
#include <plexdb/macros/macros.h>
#include <plexb/plugin_abi/plugin_abi.h>

module plexdb.plugin;

import plexdb.base;
import plexdb.os.core;
import plexdb.os.thread;

namespace plexdb::plugin {
    // constinit: a preloaded plugin registers before this binary's static initialisers run
    constinit std::atomic<bool> has_consumers = false;

#ifdef PLEXDB_ENABLE_PLUGINS
    constexpr unsigned MAX_CONSUMERS = 16;
    constexpr unsigned MAX_PRODUCERS = 32;
    constexpr unsigned MAX_STATS     = 64;

    struct ConsumerEntry {
        PlexdbLogConsumerFn fn;
        void*               ctx;
    };

    struct ProducerInfo {
        uint32_t    id;
        const char* name;
    };

    struct StatInfo {
        uint32_t    producer_id;
        uint32_t    stat_id;
        uint32_t    stat_type;
        const char* name;
    };

    // @note everything below is guarded by registry_mutex(). Consumers are called with it held,
    // so they never run concurrently and need not be thread-safe, but must not call back into
    // registration.
    // @profile one uncontended lock per event
    static ConsumerEntry consumers[MAX_CONSUMERS];
    static unsigned      consumer_count = 0;

    static ProducerInfo known_producers[MAX_PRODUCERS];
    static unsigned     producer_count   = 0;
    static uint32_t     next_producer_id = 1;

    static StatInfo known_stats[MAX_STATS];
    static unsigned stat_count   = 0;
    static uint32_t next_stat_id = 1;

    static os::Handle registry_mutex() {
        static const os::Handle mutex = os::mutex_open();
        return mutex;
    }

    struct RegistryLock {
        RegistryLock() {
            os::mutex_lock(registry_mutex());
        }
        ~RegistryLock() {
            os::mutex_unlock(registry_mutex());
        }
        RegistryLock(const RegistryLock&)            = delete;
        RegistryLock& operator=(const RegistryLock&) = delete;
    };

    // ========================================================================

    static void dispatch_locked(const PlexdbLogEvent& event) {
        for (unsigned i = 0; i < consumer_count; ++i) {
            consumers[i].fn(&event, consumers[i].ctx);
        }
    }

    void dispatch(const PlexdbLogEvent& event) {
        RegistryLock lock;
        dispatch_locked(event);
    }

    void internal_register_producer(std::atomic<uint32_t>& id_slot, const char* name) {
        RegistryLock lock;
        if (id_slot.load(std::memory_order_relaxed) != 0) {
            return;
        }
        uint32_t id = next_producer_id++;
        if (producer_count < MAX_PRODUCERS) {
            known_producers[producer_count++] = {id, name};
        }

        PlexdbLogEvent e{};
        e.type                = PLEXDB_LOG_PRODUCER_REGISTERED;
        e.producer_registered = {id, name};
        dispatch_locked(e);
        id_slot.store(id, std::memory_order_release);
    }

    void internal_unregister_producer(uint32_t id) {
        RegistryLock lock;
        for (unsigned i = 0; i < producer_count; ++i) {
            if (known_producers[i].id == id) {
                known_producers[i] = known_producers[--producer_count];
                return;
            }
        }
    }

    void internal_register_stat(std::atomic<uint32_t>& id_slot, uint32_t producer_id, uint32_t stat_type, const char* name) {
        RegistryLock lock;
        if (id_slot.load(std::memory_order_relaxed) != 0) {
            return;
        }
        uint32_t sid = next_stat_id++;
        if (stat_count < MAX_STATS) {
            known_stats[stat_count++] = {producer_id, sid, stat_type, name};
        }

        PlexdbLogEvent e{};
        e.type      = PLEXDB_LOG_STAT_META;
        e.stat_meta = {producer_id, sid, stat_type, name};
        dispatch_locked(e);
        id_slot.store(sid, std::memory_order_release);
    }

    void internal_unregister_stat(uint32_t producer_id, uint32_t stat_id) {
        RegistryLock lock;
        for (unsigned i = 0; i < stat_count; ++i) {
            if (known_stats[i].producer_id == producer_id && known_stats[i].stat_id == stat_id) {
                known_stats[i] = known_stats[--stat_count];
                return;
            }
        }
    }

    // Adds the consumer and replays PLEXDB_LOG_PRODUCER_REGISTERED for every
    // producer and PLEXDB_LOG_STAT_META for every stat registered so far
    // (catch-up).
    static void register_consumer(PlexdbLogConsumerFn fn, void* ctx) {
        RegistryLock lock;
        if (consumer_count >= MAX_CONSUMERS) {
            return;
        }
        consumers[consumer_count++] = {fn, ctx};
        has_consumers.store(true, std::memory_order_release);

        for (unsigned i = 0; i < producer_count; ++i) {
            PlexdbLogEvent e{};
            e.type                = PLEXDB_LOG_PRODUCER_REGISTERED;
            e.producer_registered = {known_producers[i].id, known_producers[i].name};
            fn(&e, ctx);
        }

        for (unsigned i = 0; i < stat_count; ++i) {
            PlexdbLogEvent e{};
            e.type      = PLEXDB_LOG_STAT_META;
            e.stat_meta = {known_stats[i].producer_id, known_stats[i].stat_id, known_stats[i].stat_type, known_stats[i].name};
            fn(&e, ctx);
        }
    }

    static void unregister_consumer(PlexdbLogConsumerFn fn, void* ctx) {
        RegistryLock lock;
        for (unsigned i = 0; i < consumer_count; ++i) {
            if (consumers[i].fn == fn && consumers[i].ctx == ctx) {
                consumers[i] = consumers[--consumer_count];
                has_consumers.store(consumer_count != 0, std::memory_order_release);
                return;
            }
        }
    }
#else // !PLEXDB_ENABLE_PLUGINS
    void dispatch(const PlexdbLogEvent&) {
    }
    void internal_register_producer(std::atomic<uint32_t>&, const char*) {
    }
    void internal_unregister_producer(uint32_t) {
    }
    void internal_register_stat(std::atomic<uint32_t>&, uint32_t, uint32_t, const char*) {
    }
    void internal_unregister_stat(uint32_t, uint32_t) {
    }
#endif
}

extern "C" {
#ifdef PLEXDB_ENABLE_PLUGINS
void plexdb_plugin_register_consumer(PlexdbLogConsumerFn fn, void* ctx) {
    plexdb::plugin::register_consumer(fn, ctx);
}
void plexdb_plugin_unregister_consumer(PlexdbLogConsumerFn fn, void* ctx) {
    plexdb::plugin::unregister_consumer(fn, ctx);
}
#else
void plexdb_plugin_register_consumer(PlexdbLogConsumerFn, void*) {
}
void plexdb_plugin_unregister_consumer(PlexdbLogConsumerFn, void*) {
}
#endif
}
