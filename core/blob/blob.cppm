module;
#include <coroutine>

export module plexdb.blob;

export import plexdb.blob.paged;
export import plexdb.blob.in_memory;

import plexdb.blob.constraint;
import plexdb.blob.paged.detail;
import plexdb.blob.in_memory.detail;
import plexdb.base;
import plexdb.os;
import plexdb.coroutine;
import plexdb.pager;

export namespace plexdb::blob {
    // ========================================================================
    // BlobCursor — streaming read cursor over a BlobDynamicPaged; reads go through
    // the transaction it was created with.
    // ========================================================================
    struct BlobCursor {
        BlobDynamicPaged<pager::ReadHandle> blob;
        U64                                 offset = 0;
    };

    // false until loaded by create_cursor
    bool valid(const BlobCursor& cursor);
    // advances the offset without any I/O
    void skip(BlobCursor& cursor, U64 size);
    // a cursor at the start of the blob at `page_idx`, reading through `tx`
    coroutine::Task<BlobCursor> create_cursor(pager::ReadHandle tx, U64 page_idx);
    // copies `size` bytes at the cursor's offset into `dst`, advancing the offset by `size`
    coroutine::Task<void> read(BlobCursor& cursor, U8* dst, U64 size);
    // the contiguous bytes from the cursor's offset to the end of their page block or of the
    // blob, whichever comes first, without advancing the offset; valid until the next suspension
    coroutine::Task<TArrayView<const U8>> peek(BlobCursor& cursor);

    // ========================================================================
    // untyped interface
    // ========================================================================
    coroutine::Task<void> update(Blob auto& blob, const U8* in_value, U64 size, U64 offset = 0) {
        assert_true(offset + size <= blob.size_bytes, "update fits in blob");

        // @profile a page is logged whole once written, so later blocks that would not change are left
        // alone. The first is not compared: a small value has no other, and is written to change it
        U64 value_offset = 0;
        while (value_offset < size) {
            const U8* bytes = in_value + value_offset;
            if (value_offset > 0) {
                TArrayView<const U8> stored = co_await rblock(blob, offset + value_offset);
                if (os::memory_compare(stored.ptr, bytes, min(stored.length, size - value_offset)) == 0) {
                    value_offset += stored.length;
                    continue;
                }
            }
            TArrayView<U8> block = co_await rwblock(blob, offset + value_offset);
            os::memory_copy(block.ptr, bytes, min(block.length, size - value_offset));
            value_offset += block.length;
        }
    }

    coroutine::Task<void> get(ReadableBlob auto& blob, U8* out_value, U64 size, U64 offset = 0) {
        assert_true(offset + size <= blob.size_bytes, "gets fits in blob");

        U64 value_offset = 0;
        while (value_offset < size) {
            TArrayView<const U8> block = co_await rblock(blob, offset + value_offset);
            os::memory_copy(out_value + value_offset, block.ptr, min(block.length, size - value_offset));
            value_offset += block.length;
        }
    }

    coroutine::Task<void> remove(Blob auto& blob) {
        co_await remove_impl(blob);
    }

    coroutine::Task<void> resize(Blob auto& blob, U64 new_size) {
        static_assert(!SameAs<Decay<decltype(blob)>, BlobStaticPaged<pager::WriteHandle>>, "cannot resize static blob");
        co_await resize_impl(blob, new_size);
    }

    coroutine::Task<void> append(Blob auto& blob, const U8* in_value, U64 size) {
        U64 offset = blob.size_bytes;
        co_await resize(blob, blob.size_bytes + size);
        co_await update(blob, in_value, size, offset);
    }

    coroutine::Task<void> insert(Blob auto& blob, const U8* in_value, U64 size, U64 offset = 0) {
        if (offset + size > blob.size_bytes) {
            co_await resize(blob, offset + size);
        }
        co_await update(blob, in_value, size, offset);
    }

    // ========================================================================
    // typed interface
    // ========================================================================
    template<typename T>
        requires TriviallyCopyable<T>
    coroutine::Task<void> tupdate(Blob auto& blob, const T* in_value) {
        co_await update(blob, reinterpret_cast<const U8*>(in_value), sizeof(T), 0);
    }

    template<typename T>
        requires TriviallyCopyable<T>
    coroutine::Task<void> tupdate(Blob auto& blob, const T* in_value, U64* inout_offset) {
        co_await update(blob, reinterpret_cast<const U8*>(in_value), sizeof(T), *inout_offset);
        *inout_offset += sizeof(T);
    }

    template<typename T>
        requires TriviallyCopyable<T>
    coroutine::Task<void> tget(ReadableBlob auto& blob, T* out_value) {
        co_await get(blob, reinterpret_cast<U8*>(out_value), sizeof(T), 0);
    }

    template<typename T>
        requires TriviallyCopyable<T>
    coroutine::Task<void> tget(ReadableBlob auto& blob, T* out_value, U64* inout_offset) {
        co_await get(blob, reinterpret_cast<U8*>(out_value), sizeof(T), *inout_offset);
        *inout_offset += sizeof(T);
    }

    template<typename T>
        requires TriviallyCopyable<T>
    coroutine::Task<void> tinsert(Blob auto& blob, const T* in_value) {
        co_await insert(blob, reinterpret_cast<const U8*>(in_value), sizeof(T));
    }
}
