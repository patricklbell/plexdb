export module plexdb.os.aio;

import plexdb.base;
import plexdb.os.core;

export namespace plexdb::os {
    inline constexpr S64 AIO_SLOTS_BUSY = MIN_S64;

    struct AIOCompletion {
        U64 slot;
        S64 result; // bytes, or a negated errno
    };

    // @todo hide implementation
    struct AIOContext {
        void*  ctx_ptr    = nullptr; // aio_context_t
        void*  slots_ptr  = nullptr; // pool of iocb structs
        bool*  in_use_ptr = nullptr;
        U32    max_ops    = 0;
        U32    next_free  = 0;
        Handle notifier   = zero_handle(); // eventfd for epoll notification

        AIOContext() = default;
        AIOContext(U32 max_ops, Handle notifier);
        ~AIOContext();

        AIOContext(const AIOContext&)            = delete;
        AIOContext& operator=(const AIOContext&) = delete;

        AIOContext(AIOContext&& o) noexcept;
        AIOContext& operator=(AIOContext&& o) noexcept;

        explicit operator bool() const;
    };

    Handle aio_notifier_create();
    void   aio_notifier_drain(Handle notifier);

    // the operation's slot, a negated errno, or AIO_SLOTS_BUSY until one in flight completes
    S64 aio_submit_read(AIOContext& ctx, Handle file, Rng1U64 rng, void* out);
    S64 aio_submit_write(AIOContext& ctx, Handle file, Rng1U64 rng, const void* in);
    S64 aio_submit_sync(AIOContext& ctx, Handle file);

    // non-blocking, returns the count written to `out`
    U32 aio_collect_completions(AIOContext& ctx, AIOCompletion* out, U32 max_count);
}
