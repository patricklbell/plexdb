module plexdb.os.shims;

import plexdb.base;

namespace plexdb::os {
    static thread_local Shims* t_shims = nullptr;

    bool is_shimmed(Handle handle) {
        return !is_zero_handle(handle) && handle.u64[0] >= FIRST_SHIMMED_HANDLE;
    }

    Shims::Shims(ClockShim monotonic_ns, ClockShim unix_ns, SleepShim sleep_ms, RandomShim random_bytes, FileResizeShim file_resize, FileSizeShim file_size)
        : monotonic_ns(move(monotonic_ns))
        , unix_ns(move(unix_ns))
        , sleep_ms(move(sleep_ms))
        , random_bytes(move(random_bytes))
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

    Shims& shims_of(Handle handle) {
        assert_true_always(is_shimmed(handle), "not a shimmed handle");
        assert_true_always(t_shims != nullptr, "a shimmed handle is used without shims");
        return *t_shims;
    }
}
