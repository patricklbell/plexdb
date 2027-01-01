module;
#include <atomic>
#include <new>

export module cql.engine.versions;

import plexdb.base;
import plexdb.os;

using namespace plexdb;

// In-memory state derived from stored rows, versioned by the commits that change those rows
export namespace cql::engine {
    template<typename T>
    struct Version;

    // keeps a version alive
    template<typename T>
    struct Pin {
        Version<T>* version = nullptr;

        Pin() = default;
        explicit Pin(Version<T>* v);
        ~Pin();

        Pin(const Pin&)            = delete;
        Pin& operator=(const Pin&) = delete;
        Pin(Pin&& o) noexcept;
        Pin& operator=(Pin&& o) noexcept;
    };

    template<typename T>
    struct Version {
        T                value;
        std::atomic<U64> pins{0};
        U64              commit_seq = 0; // the commit that wrote it
        Pin<T>           previous;       // kept while a read transaction may still see it
    };

    template<typename T>
    struct Versions {
        Pin<T> current; // the newest, possibly of a commit that is not yet durable
    };

    template<typename T>
    Pin<T> pin(const Versions<T>& versions) {
        return Pin<T>{versions.current.version};
    }

    // The version a read transaction with `snapshot` sees: the newest committed at or before it.
    template<typename T>
    Pin<T> pin_at(const Versions<T>& versions, U64 snapshot) {
        Version<T>* v = versions.current.version;
        while (v != nullptr && v->commit_seq > snapshot) {
            v = v->previous.version;
        }
        assert_true(v != nullptr, "no version at or before the snapshot");
        return Pin<T>{v};
    }

    // Drops versions no read transaction can see.
    template<typename T>
    void prune(Versions<T>& versions, U64 oldest_snapshot) {
        Version<T>* v = versions.current.version;
        while (v != nullptr && v->commit_seq > oldest_snapshot) {
            v = v->previous.version;
        }
        if (v != nullptr) {
            v->previous = {};
        }
    }

    // Makes `value` the version new requests pin.
    // @note call before the commit, with the seq the commit takes; a published version is immutable
    template<typename T>
    void publish(Versions<T>& versions, T value, U64 commit_seq) {
        Pin<T> next{new (os::allocate_zero(sizeof(Version<T>))) Version<T>{}};
        next.version->value      = move(value);
        next.version->commit_seq = commit_seq;
        next.version->previous   = move(versions.current);
        versions.current         = move(next);
    }

    // ========================================================================
    // pins
    // ========================================================================
    template<typename T>
    Pin<T>::Pin(Version<T>* v)
        : version(v) {
        if (version != nullptr) {
            version->pins.fetch_add(1, std::memory_order_relaxed);
        }
    }

    template<typename T>
    Pin<T>::~Pin() {
        if (version != nullptr && version->pins.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            version->~Version<T>();
            os::deallocate(version, sizeof(*version));
        }
    }

    template<typename T>
    Pin<T>::Pin(Pin&& o) noexcept
        : version(o.version) {
        o.version = nullptr;
    }

    template<typename T>
    Pin<T>& Pin<T>::operator=(Pin&& o) noexcept {
        if (this != &o) {
            Pin old{move(*this)};
            version   = o.version;
            o.version = nullptr;
        }
        return *this;
    }
}
