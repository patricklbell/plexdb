export module plexdb.os.signal;

import plexdb.base;
import plexdb.os.core;

export namespace plexdb::os {
    struct Notifier {
        Handle read  = zero_handle();
        Handle write = zero_handle();

        Notifier();
        ~Notifier();

        Notifier(const Notifier&)            = delete;
        Notifier& operator=(const Notifier&) = delete;

        Notifier(Notifier&& other) noexcept;
        Notifier& operator=(Notifier&& other) noexcept;

        explicit operator bool() const;
    };

    // @note safe if notifier is closed
    void signal_notify_safe(Notifier& notifier);

    enum class Signal : U8 {
        Kill, // a request to stop the process
        SegmentationFault,
        BusError,
        IllegalInstruction,
        ArithmeticError,
    };
    const char* signal_name(Signal signal);

    // @note runs in the middle of whatever the thread was doing
    using SignalHandler = void (*)(Signal);

    void signal_register_kill(SignalHandler handler);
    void signal_ignore_pipe();
    void signal_ignore_reload();
    void signal_send_kill(Handle process);
    void signal_send_to_thread(Handle thread, Signal signal);
    void signal_raise(Signal signal);

    // Invalid memory access, illegal instruction or arithmetic fault. The handler runs once, with
    // enough stack to report a stack overflow; when it returns the fault recurs with the default
    // action (debugger, core dump).
    void signal_register_crash(SignalHandler handler);
    void signal_reset_crash();

    struct Poll {
        Handle handle;

        Poll();
        ~Poll();

        Poll(const Poll&)            = delete;
        Poll& operator=(const Poll&) = delete;

        Poll(Poll&& other) noexcept;
        Poll& operator=(Poll&& other) noexcept;

        explicit operator bool() const;
    };

    enum class PollEventMask : U32 {
        None          = 0,
        Read          = 1 << 0,
        Write         = 1 << 1,
        Error         = 1 << 2,
        HangUp        = 1 << 3,
        EdgeTriggered = 1 << 4,
    };

    constexpr PollEventMask operator|(PollEventMask a, PollEventMask b) {
        return PollEventMask(static_cast<U32>(a) | static_cast<U32>(b));
    }
    constexpr PollEventMask operator&(PollEventMask a, PollEventMask b) {
        return PollEventMask(static_cast<U32>(a) & static_cast<U32>(b));
    }

    struct PollEvent {
        Handle        file_or_socket = zero_handle();
        PollEventMask events         = PollEventMask::None;
    };

    void poll_unblock_on(Poll& poll, const Notifier& notifier);
    void poll_unblock_on(Poll& poll, const Handle& file_or_socket);
    void poll_unblock_on(Poll& poll, const Handle& file_or_socket, PollEventMask events);
    void poll_update_mask(Poll& poll, const Handle& file_or_socket, PollEventMask events);

    void poll_dont_unblock_on(Poll& poll, const Notifier& notifier);
    void poll_dont_unblock_on(Poll& poll, const Handle& file_or_socket);

    // Drain all pending bytes from the notifier's read end (call after poll fires on it).
    void drain_notifier(const Notifier& notifier);

    // @note blocking call
    bool block_until_poll_unblocks(const Poll& poll);
    bool block_until_poll_unblocks_wth_events(const Poll& poll, CappedTArrayView<PollEvent>* out_events);
}
