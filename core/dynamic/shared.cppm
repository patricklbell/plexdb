module;
#include <new>

export module plexdb.dynamic.shared;

import plexdb.base;
import plexdb.os.core;

export namespace plexdb {
    // A reference-counted heap value. Copies share the value; the last one destroys it.
    // @note not thread-safe: every copy must live on one thread
    template<typename T>
    struct Shared {
        struct Box {
            U64 references = 1;
            T   value;
        };

        Box* box = nullptr;

        Shared() = default;

        Shared(const Shared& o)
            : box(o.box) {
            if (box != nullptr) {
                box->references++;
            }
        }

        Shared(Shared&& o) noexcept
            : box(o.box) {
            o.box = nullptr;
        }

        Shared& operator=(Shared o) noexcept {
            Box* previous = box;
            box           = o.box;
            o.box         = previous;
            return *this;
        }

        ~Shared() {
            if (box != nullptr && --box->references == 0) {
                box->~Box();
                os::deallocate(box, sizeof(Box));
            }
        }

        T* operator->() const {
            return &box->value;
        }
        T& operator*() const {
            return box->value;
        }
        explicit operator bool() const {
            return box != nullptr;
        }
    };

    template<typename T, typename... Args>
    Shared<T> make_shared(Args&&... args) {
        Shared<T> s;
        s.box = new (os::allocate(sizeof(typename Shared<T>::Box))) typename Shared<T>::Box{.references = 1, .value = T{static_cast<Args&&>(args)...}};
        return s;
    }
}
