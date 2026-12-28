module;
#include <coroutine>

module plexdb.blob;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;
import plexdb.blob.paged.detail;

namespace plexdb::blob {
    // @note the first page holds the blob's size, then its bytes, and ends with the first header page
    coroutine::Task<Head> head(pager::ReadHandle tx, U64 page_idx) {
        const U8* page     = co_await pager::rpage(tx, page_idx);
        U64       size     = os::memory_cast<U64>(page);
        U64       capacity = pager::page_size(*tx.pager) - 2 * sizeof(U64);
        co_return Head{
            .size_bytes = size, .bytes = {page + sizeof(U64), min(size, capacity)}
        };
    }

    coroutine::Task<TArrayView<const U8>> read_all(pager::ReadHandle tx, U64 page_idx, DynamicArray<U8>& buffer) {
        Head first = co_await head(tx, page_idx);
        if (first.bytes.length == first.size_bytes) {
            co_return first.bytes;
        }
        BlobDynamicPaged<pager::ReadHandle> blob;
        co_await load(blob, tx, page_idx);
        resize(buffer, blob.size_bytes);
        co_await get(blob, buffer.ptr, buffer.length);
        co_return TArrayView<const U8>(buffer.ptr, buffer.length);
    }
}
