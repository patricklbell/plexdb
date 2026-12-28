export module plexdb.os.uring;

import plexdb.os;
import plexdb.base;
import plexdb.tagged_union;

using namespace plexdb;

export namespace plexdb::uring {
    // ========================================================================
    // ring
    // ========================================================================
    struct RingSettings {
        bool available;
        U32  available_queue_depth;
        U64  available_buffer_bytes;
        U32  available_buffer_count;
        U32  available_ring_count;
    };

    // a snapshot of the ring budget
    RingSettings get_ring_settings();

    // @note Ring requires io_uring with the following features:
    // - IORING_FEAT_FAST_POLL: efficient polling for network operations
    // - IORING_OP_ACCEPT: accept operation support
    // - IORING_OP_RECV: receive operation support
    // - IORING_OP_SEND: send operation support
    // - IORING_OP_CLOSE: close operation support
    // - Multishot accept and provided buffer rings (kernel 5.19+)
    //
    // Registered: buffers are pinned and registered for *_fixed file I/O; the
    //   caller picks a buffer per request.
    // Provided: buffers form a provided buffer ring the kernel picks from only
    //   once data arrives (sqe_push_recv), so idle receives hold no buffer.
    //   Not pinned, so not charged against the mlock budget.
    enum class RingBuffers : U8 {
        Registered,
        Provided,
    };

    struct Ring {
        os::Handle  server        = os::zero_handle();
        os::Handle  event_fd      = os::zero_handle(); // readable when CQEs are available (for epoll integration)
        void*       ring_vptr     = nullptr;
        U8*         buffers       = nullptr;
        void*       iovecs_vptr   = nullptr;
        void*       buf_ring_vptr = nullptr;
        U64         buffer_size   = 0;
        U32         buffer_count  = 0;
        RingBuffers buffer_kind   = RingBuffers::Registered;

        Ring() = default;
        // @note Provided requires a power of two buffer_count
        Ring(os::Handle server, U32 queue_depth, U64 buffer_size, U32 buffer_count, RingBuffers kind = RingBuffers::Registered);
        ~Ring();

        Ring(const Ring&)            = delete;
        Ring& operator=(const Ring&) = delete;

        Ring(Ring&& other) noexcept;
        Ring& operator=(Ring&& other) noexcept;

        explicit operator bool() const;
    };

    // ========================================================================
    // completion queue entry
    // ========================================================================
    enum class Error {
        None = 0,  // success
        NotFound,  // resource not found
        Invalid,   // invalid argument
        IO,        // generic I/O error
        NoBuffers, // provided buffer ring was empty when data arrived
        Cancelled, // cancelled before completion
        Unknown    // unmapped or unknown error
    };

    // @note `data` points into the provided buffer ring and is only valid
    // until recv_buffer_recycle(buffer_id)
    struct RecvEvent {
        Error     error;
        U64       token;
        const U8* data;
        U32       byte_count;
        U32       buffer_id;
        bool      has_buffer;
    };
    struct SendEvent {
        Error error;
        U64   token;
        U32   byte_count;
    };
    struct AcceptEvent {
        Error      error;
        os::Handle client;
    };
    struct MultishotAcceptEvent {
        Error      error;
        os::Handle client;
        // false once the kernel has terminated the request; it must be re-armed
        bool more;
    };
    struct CloseEvent {
        Error      error;
        os::Handle client;
    };

    // @note `result` is the count of bytes transferred, or a negated errno
    struct FileReadEvent {
        S32 result;
        U32 buffer_idx;
        U64 token;
    };
    struct FileWriteEvent {
        S32 result;
        U32 buffer_idx;
        U64 token;
    };
    struct FileSyncEvent {
        S32 result;
        U64 token;
    };

    struct AcceptRetryEvent {};
    // completion of the cancellation issued by sqe_push_close
    struct CancelEvent {};

    struct DelayEvent {
        U64 token;
    };

    using CQE = TaggedUnion<RecvEvent, SendEvent, AcceptEvent, MultishotAcceptEvent, AcceptRetryEvent, CloseEvent, CancelEvent, FileReadEvent, FileWriteEvent, FileSyncEvent, DelayEvent>;

    U32  cqe_get_size(const Ring& ring);
    CQE  cqe_top(Ring& ring);
    bool cqe_pop(Ring& ring, U32 count = 0);

    // returns a provided buffer (RecvEvent::buffer_id) to the kernel
    void recv_buffer_recycle(Ring& ring, U32 buffer_id);

    // ========================================================================
    // submission queue entry
    // ========================================================================
    bool sqe_push_accept(Ring& ring);
    bool sqe_push_multishot_accept(Ring& ring);
    // completes as an AcceptRetryEvent after a short delay, for backing off
    // re-arming an accept the kernel terminated with an error
    bool sqe_push_accept_retry(Ring& ring);
    // @note cancels any request still in flight on `client` first: a pending
    // receive holds a reference to the socket, so it would otherwise never close
    bool sqe_push_close(Ring& ring, os::Handle client);

    // `token` is caller-defined (60 bits) and returned in the event
    bool sqe_push_recv(Ring& ring, os::Handle client, U64 token);
    // @note `data` must stay valid until the SendEvent; may complete partially
    bool sqe_push_send(Ring& ring, os::Handle client, const U8* data, U32 byte_count, U64 token);

    bool sqe_push_file_read(Ring& ring, os::Handle file, U32 buffer_idx, U64 file_offset, U32 count, U64 token);
    bool sqe_push_file_write(Ring& ring, os::Handle file, U32 buffer_idx, U64 file_offset, U32 count, U64 token);
    bool sqe_push_file_sync(Ring& ring, os::Handle file, U64 token);

    // completes as a DelayEvent once `duration` has passed
    // @note read by the kernel at submission, so `duration` must stay valid until then
    struct DelayDuration {
        alignas(8) U8 bytes[16];
    };
    DelayDuration delay_duration(U64 microseconds);
    bool          sqe_push_delay(Ring& ring, const DelayDuration* duration, U64 token);

    bool sqe_submit_non_blocking(Ring& ring);

    // ========================================================================
    // per-ring I/O budget
    // ========================================================================
    // Optional overrides for experimenting with ring sizing (e.g. via CLI flags,
    // see tools/bench/uring_sweep.py); unset fields fall back to the built-in
    // heuristic. Every field, overridden or not, is still clamped to the hard
    // MIN_RING_*/MAX_RING_* safety bounds in uring.cpp — that clamp is a safety
    // invariant, not just a default, so it cannot be bypassed via override.
    struct IOBudgetOverride {
        Optional<U64> buffer_size;
        Optional<U32> buffer_count;
        Optional<U32> queue_depth;
    };

    struct NetworkIOBudget {
        U32 queue_depth;
        U64 buffer_size;
        U32 buffer_count;
    };

    struct FileIOBudget {
        U32 queue_depth;
        U64 buffer_size;
        U32 buffer_count;
    };

    NetworkIOBudget compute_network_io_budget(IOBudgetOverride ring_override = {});
    FileIOBudget    compute_file_io_budget(U64 page_size, IOBudgetOverride ring_override = {});

    // ========================================================================
    // stats
    // ========================================================================
    struct Stats {
        U64 queue_depth;
        U64 entries;
    };

    Stats get_stats(const Ring& ring);

    // Reads from the ring's event_fd to clear its "readable" state.
    // Returns true if events were pending. Must be called after epoll fires on event_fd.
    bool ring_drain_event_fd(Ring& ring);
}