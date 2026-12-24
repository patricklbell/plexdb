export module plexdb.expected;

import plexdb.base;
import plexdb.tagged_union;

export namespace plexdb {
    template<typename E>
    struct Unexpected {
        E error;
    };

    // A value, or why there is none.
    template<typename T, typename E>
    struct Expected {
        TaggedUnion<T, Unexpected<E>> value_or_error;

        Expected(T value)
            : value_or_error(move(value)) {
        }
        Expected(Unexpected<E> error)
            : value_or_error(move(error)) {
        }

        explicit operator bool() const {
            return type_matches_tag<T>(value_or_error);
        }

        T& operator*() {
            return get<T>(value_or_error);
        }
        const T& operator*() const {
            return get<T>(value_or_error);
        }
        T* operator->() {
            return &get<T>(value_or_error);
        }
        const T* operator->() const {
            return &get<T>(value_or_error);
        }

        E& error() {
            return get<Unexpected<E>>(value_or_error).error;
        }
        const E& error() const {
            return get<Unexpected<E>>(value_or_error).error;
        }
    };
}
