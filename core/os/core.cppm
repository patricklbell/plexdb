module;
#include <source_location>

export module plexdb.os.core;

import plexdb.base;

export namespace plexdb::os {
    // ========================================================================
    // handle
    // ========================================================================
    union Handle {
        U64 u64[1];
        U32 u32[2];
    };
    constexpr inline Handle zero_handle() {
        return {.u64 = {~0_u64}};
    }
    constexpr inline bool is_zero_handle(Handle h) {
        return h.u64[0] == ~0_u64;
    }
    constexpr inline bool operator==(Handle a, Handle b) {
        return a.u64[0] == b.u64[0];
    }
    constexpr inline U64 hash(Handle h) {
        return plexdb::hash(h.u64[0]);
    }

    // ========================================================================
    // memory
    // ========================================================================
    U8* allocate(U64 byte_count);
    U8* allocate_zero(U64 byte_count);
    // @precondition `byte_count` matches the allocation
    void deallocate(void* ptr, U64 byte_count);

    void* memory_copy(void* dst, const void* src, U64 byte_count) noexcept;
    void* memory_move(void* dst, const void* src, U64 byte_count) noexcept;
    void* memory_zero(void* dst, U64 byte_count) noexcept;
    void* memory_set(void* dst, U8 value, U64 byte_count) noexcept;
    S32   memory_compare(const void* a, const void* b, U64 byte_count) noexcept;
    // starts to load the cache line of `p`, which need not be valid
    inline void prefetch(const void* p) noexcept {
        __builtin_prefetch(p);
    }

    template<class To>
        requires(TriviallyCopyable<To> && TriviallyConstructible<To>)
    To memory_cast(const void* src) noexcept {
        To dst;
        memory_copy(&dst, src, sizeof(To));
        return dst;
    }

    template<typename T>
    void memory_copy(U8* dst, const T* src) {
        memory_copy(dst, src, sizeof(T));
    }
    template<bool check_length = true, typename Length, typename Size, typename Byte>
    void memory_copy(const ArrayView<Length, Size, Byte>& dst, const ArrayView<Length, Size, Byte>& src) {
        if constexpr (check_length) {
            assert_true(dst.length == src.length, "matching view lengths");
        }
        assert_true(dst.el_size == src.el_size, "matching element sizes");
        memory_copy(dst.ptr, src.ptr, src.el_size * src.length);
    }
    template<typename Length, typename Size, typename Byte>
    void memory_copy(U8* dst, const ArrayView<Length, Size, Byte>& src) {
        memory_copy(dst, src.ptr, src.el_size * src.length);
    }
    template<typename Length, typename Size, typename Byte>
    void memory_shift_up(const ArrayView<Length, Size, Byte>& src, Length offset = 1) {
        memory_move(src.ptr + src.el_size * offset, src.ptr, src.el_size * src.length);
    }
    template<typename Length, typename Size, typename Byte>
    void memory_shift_down(const ArrayView<Length, Size, Byte>& src, Length offset = 1) {
        memory_move(src.ptr - src.el_size * offset, src.ptr, src.el_size * src.length);
    }
    template<typename Length, typename Size, typename Byte>
    void memory_shift_up_and_expand_view(ArrayView<Length, Size, Byte>& src, Length offset = 1) {
        memory_shift_up(src, offset);
        src.length++;
    }
    template<typename Length, typename Size, typename Byte>
    void memory_shift_down_and_expand_view(ArrayView<Length, Size, Byte>& src, Length offset = 1) {
        memory_shift_down(src, offset);
        src.ptr -= src.el_size * offset;
        src.length++;
    }

    template<bool check_length = true, typename U, typename V, typename Length>
        requires TriviallyCopyable<V> && SameAs<RemoveCV<U>, RemoveCV<V>>
    void memory_copy(const TArrayView<U, Length>& dst, const TArrayView<V, Length>& src) {
        if constexpr (check_length) {
            assert_true(dst.length == src.length, "matching view lengths");
        }
        memory_copy(dst.ptr, src.ptr, sizeof(V) * src.length);
    }
    template<typename T, typename Length>
    void memory_shift_up(const TArrayView<T, Length>& src, Length offset = 1) {
        memory_move(src.ptr + offset, src.ptr, sizeof(T) * src.length);
    }
    template<typename T, typename Length>
    void memory_shift_down(const TArrayView<T, Length>& src, Length offset = 1) {
        memory_move(src.ptr - offset, src.ptr, sizeof(T) * src.length);
    }
    template<typename T, typename Length>
    void memory_shift_up_and_expand_view(TArrayView<T, Length>& src, Length offset = 1) {
        memory_shift_up(src, offset);
        src.length++;
    }
    template<typename T, typename Length>
    void memory_shift_down_and_expand_view(TArrayView<T, Length>& src, Length offset = 1) {
        memory_shift_down(src, offset);
        src.ptr -= offset;
        src.length++;
    }

    template<typename U, typename V, typename L1, typename L2>
        requires TriviallyCopyable<V> && SameAs<RemoveCV<U>, RemoveCV<V>>
    void memory_append_copy(TArrayView<U, L1>& dst, const TArrayView<V, L2>& src) {
        static_assert(sizeof(U) == sizeof(V));
        assert_true(dst.ptr != nullptr, "cannot append to empty view");
        assert_true(src.length > 0 && src.ptr != nullptr, "cannot append empty view");
        memory_copy(dst.ptr + dst.length, src.ptr, sizeof(U) * src.length);
        dst.length += src.length;
    }

    // ========================================================================
    // file
    // ========================================================================
    enum AccessFlags {
        READ     = (1 << 0),
        WRITE    = (1 << 1),
        EXECUTE  = (1 << 2),
        APPEND   = (1 << 3),
        TRUNCATE = (1 << 4),
        // @todo
        // SHAREREAD   = (1<<5),
        // SHAREWRITE  = (1<<6),
    };

    struct FileStats {
        U64 byte_count;
    };

    enum class FileError {
        None,
        InvalidHandle,
        InvalidArgument,
        Device, // the storage failed
        NoSpace,
        QuotaExceeded,
        TooLarge,
        ReadOnly,
        NotPermitted,
        NotFound,
        OutOfMemory,
        WouldBlock,
        Interrupted,
        Unsupported,
        Other,
    };

    struct FileResult {
        U64       byte_count = 0;
        FileError error      = FileError::None;

        bool operator==(const FileResult&) const = default;
    };

    // stops the process unless an operation did all it was asked
    // @note after a failed sync the kernel may have dropped the dirty pages, so neither trying again
    // nor reporting the data durable is safe
    void check_io(const char* operation, FileResult result, U64 expected_bytes, std::source_location loc = std::source_location::current());

    Handle file_open(String8 path, AccessFlags flags = AccessFlags(READ | WRITE));
    Handle file_tmp(bool delete_on_close = true);
    void   file_close(Handle file);
    void   file_delete(String8 path);
    void   file_read(Handle file, Rng1U64 rng, void* out);
    void   file_write(Handle file, Rng1U64 rng, const void* in);
    // the file's contents and size survive power loss once it returns
    // @note until then, any part of a write or resize may have been kept, in any order
    // @note contents and size, not timestamps
    void file_sync(Handle file);
    // exclusive advisory lock held until the file is closed; false if another open file holds it
    bool file_try_lock(Handle file);
    // makes the directory entries of files created next to `path` survive power loss
    void directory_sync_parent(String8 path);
    bool file_exists(String8 path);
    void file_seek(Handle file, U64 offset);
    void file_resize_zero(Handle file, U64 new_byte_count);
    // asks the filesystem not to copy-on-write the file's data (btrfs); only works on an empty file
    bool      file_try_disable_cow(Handle file);
    U64       file_get_offset(Handle file);
    FileStats file_get_stats(Handle file);

    struct File {
        Handle handle = zero_handle();

        File();
        explicit File(Handle h);

        ~File();

        File(const File& other)            = delete;
        File& operator=(const File& other) = delete;

        File(File&& other) noexcept;
        File& operator=(File&& other) noexcept;

        operator Handle() const;
        explicit operator bool() const {
            return !os::is_zero_handle(this->handle);
        }
    };

    // ========================================================================
    // entropy
    // ========================================================================
    void random_bytes(U8* buf, U64 count);

    // ========================================================================
    // process
    // ========================================================================
    // @note returns empty optional on failure, zero handle for child process
    // and the child process handle for parent.
    Optional<Handle> process_fork();
    bool             process_wait(Handle process_to_wait_on);
    Handle           process_get_handle();
    void             process_exit(int code);
    void             process_pause();
    void             process_exit_after(U32 seconds);

    // ========================================================================
    // streams
    // ========================================================================
    Handle stdin_stream();
    Handle stdout_stream();
    Handle stderr_stream();

    Pair<Handle, Handle> stream_pipe();
    void                 stream_write(Handle h, const void* data, U64 length);
    void                 stream_write(Handle h, String8 s);
    U64                  stream_read(Handle h, void* out, U64 max_length);
    void                 stream_close(Handle h);
}
