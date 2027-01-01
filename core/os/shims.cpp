module plexdb.os.shims;

import plexdb.base;

namespace plexdb::os {
    static thread_local Shims* t_shims = nullptr;

    Shims::Shims(AutoFunctor<S64()> monotonic_us, AutoFunctor<S64(Handle, U64)> file_resize, AutoFunctor<U64(Handle)> file_size)
        : monotonic_us(move(monotonic_us))
        , file_resize(move(file_resize))
        , file_size(move(file_size))
        , previous(exchange(t_shims, this)) {
    }

    Shims::~Shims() {
        assert_true_always(t_shims == this, "shims are removed in the reverse order of their creation");
        t_shims = previous;
    }

    Shims* current_shims() {
        return t_shims;
    }
}
