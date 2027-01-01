module;
#include <coroutine>

module plexdb.blob;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.pager;
import plexdb.blob.paged.detail;

namespace plexdb::blob {
    // @note the first page holds the blob's size, then its bytes, and ends with the first header page
    static Head head_of(const U8* page, U64 page_size) {
        U64 size = os::memory_cast<U64>(page);
        return Head{
            .size_bytes = size, .bytes = {page + sizeof(U64), min(size, page_size - 2 * sizeof(U64))}
        };
    }

    static bool is_whole(const Head& head) {
        return head.bytes.length == head.size_bytes;
    }

    coroutine::Task<Head> head(pager::ReadHandle tx, U64 page_idx) {
        co_return head_of(co_await pager::rpage(tx, page_idx), pager::page_size(*tx.pager));
    }

    static coroutine::Task<TArrayView<const U8>> read_pages(coroutine::Task<const U8*> first, pager::ReadHandle tx, U64 page_idx, DynamicArray<U8>& buffer) {
        Head head = head_of(co_await first, pager::page_size(*tx.pager));
        if (is_whole(head)) {
            co_return head.bytes;
        }
        BlobDynamicPaged<pager::ReadHandle> blob;
        co_await load(blob, tx, page_idx);
        resize(buffer, blob.size_bytes);
        co_await get(blob, buffer.ptr, buffer.length);
        co_return TArrayView<const U8>(buffer.ptr, buffer.length);
    }

    coroutine::Task<TArrayView<const U8>> read_all(pager::ReadHandle tx, U64 page_idx, DynamicArray<U8>& buffer) {
        coroutine::Task<const U8*> first = pager::rpage(tx, page_idx);
        if (Optional<const U8*> page = coroutine::finished_result(first)) {
            Head head = head_of(*page, pager::page_size(*tx.pager));
            if (is_whole(head)) {
                return coroutine::finished_task(head.bytes);
            }
        }
        return read_pages(move(first), tx, page_idx, buffer);
    }

    coroutine::Task<void> open(ForwardReader& reader, pager::ReadHandle tx, U64 page_idx, DynamicArray<U8>& bytes) {
        co_await load(reader.blob, tx, page_idx);
        reader.bytes  = &bytes;
        reader.end_at = 0;
        // @profile resize would clear the bytes
        clear(bytes);
        reserve(bytes, reader.blob.size_bytes);
        bytes.length = reader.blob.size_bytes;
    }

    coroutine::Task<void> read(ForwardReader& reader, U64 from, U64 to) {
        assert_true_always(from <= to && to <= reader.blob.size_bytes, "read past the end of a blob");
        for (U64 at = max(from, reader.end_at); at < to; at = reader.end_at) {
            TArrayView<const U8> block  = co_await rblock(reader.blob, at);
            U64                  length = min(block.length, reader.blob.size_bytes - at);
            os::memory_copy(reader.bytes->ptr + at, block.ptr, length);
            reader.end_at = at + length;
        }
    }
}
