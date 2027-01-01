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
import plexdb.dynamic.containers;
import plexdb.coroutine;
import plexdb.pager;

namespace plexdb::blob {
    // `first` is the block at `offset`
    coroutine::Task<void> update_blocks(Blob auto& blob, coroutine::Task<TArrayView<U8>> first, const U8* in_value, U64 size, U64 offset) {
        TArrayView<U8> block = co_await first;
        os::memory_copy(block.ptr, in_value, min(block.length, size));
        U64 value_offset = block.length;
        while (value_offset < size) {
            block = co_await rwblock(blob, offset + value_offset);
            os::memory_copy(block.ptr, in_value + value_offset, min(block.length, size - value_offset));
            value_offset += block.length;
        }
    }

    coroutine::Task<void> get_blocks(ReadableBlob auto& blob, coroutine::Task<TArrayView<const U8>> first, U8* out_value, U64 size, U64 offset) {
        TArrayView<const U8> block = co_await first;
        os::memory_copy(out_value, block.ptr, min(block.length, size));
        U64 value_offset = block.length;
        while (value_offset < size) {
            block = co_await rblock(blob, offset + value_offset);
            os::memory_copy(out_value + value_offset, block.ptr, min(block.length, size - value_offset));
            value_offset += block.length;
        }
    }
}

export namespace plexdb::blob {
    // ========================================================================
    // reading a dynamic blob's bytes, valid until the transaction ends
    // ========================================================================
    struct Head {
        U64                  size_bytes; // of the whole blob
        TArrayView<const U8> bytes;      // those its first page holds
    };
    coroutine::Task<Head> head(pager::ReadHandle tx, U64 page_idx);

    // every byte of the blob: in its page when one holds them all, otherwise copied to `buffer`
    coroutine::Task<TArrayView<const U8>> read_all(pager::ReadHandle tx, U64 page_idx, DynamicArray<U8>& buffer);

    // Reads only the parts of a blob that are asked for, front to back. Each byte of the blob has its
    // place in `bytes`, which is unspecified until it is read.
    struct ForwardReader {
        BlobDynamicPaged<pager::ReadHandle> blob;
        DynamicArray<U8>*                   bytes  = nullptr;
        U64                                 end_at = 0; // of the last page read
    };
    coroutine::Task<void> open(ForwardReader& reader, pager::ReadHandle tx, U64 page_idx, DynamicArray<U8>& bytes);
    // @precondition `from` is not before that of an earlier read
    coroutine::Task<void> read(ForwardReader& reader, U64 from, U64 to);

    // ========================================================================
    // untyped interface
    // ========================================================================
    coroutine::Task<void> update(Blob auto& blob, const U8* in_value, U64 size, U64 offset = 0) {
        assert_true(offset + size <= blob.size_bytes, "update fits in blob");
        if (size == 0) {
            return coroutine::finished_task();
        }
        coroutine::Task<TArrayView<U8>> first = rwblock(blob, offset);
        Optional<TArrayView<U8>>        block = coroutine::finished_result(first);
        if (block && block->length >= size) {
            os::memory_copy(block->ptr, in_value, size);
            return coroutine::finished_task();
        }
        return update_blocks(blob, move(first), in_value, size, offset);
    }

    coroutine::Task<void> get(ReadableBlob auto& blob, U8* out_value, U64 size, U64 offset = 0) {
        assert_true(offset + size <= blob.size_bytes, "gets fits in blob");
        if (size == 0) {
            return coroutine::finished_task();
        }
        coroutine::Task<TArrayView<const U8>> first = rblock(blob, offset);
        Optional<TArrayView<const U8>>        block = coroutine::finished_result(first);
        if (block && block->length >= size) {
            os::memory_copy(out_value, block->ptr, size);
            return coroutine::finished_task();
        }
        return get_blocks(blob, move(first), out_value, size, offset);
    }

    coroutine::Task<void> remove(Blob auto& blob) {
        return remove_impl(blob);
    }

    coroutine::Task<void> resize(Blob auto& blob, U64 new_size) {
        static_assert(!SameAs<Decay<decltype(blob)>, BlobStaticPaged<pager::WriteHandle>>, "cannot resize static blob");
        return resize_impl(blob, new_size);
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
        return update(blob, reinterpret_cast<const U8*>(in_value), sizeof(T), 0);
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
        return get(blob, reinterpret_cast<U8*>(out_value), sizeof(T), 0);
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
        return insert(blob, reinterpret_cast<const U8*>(in_value), sizeof(T));
    }
}
