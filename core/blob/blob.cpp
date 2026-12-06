module;
#include <coroutine>

module plexdb.blob;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager;
import plexdb.blob.paged.detail;

namespace plexdb::blob {
    bool valid(const BlobCursor& cursor) {
        return cursor.blob.tx.pager != nullptr;
    }

    void skip(BlobCursor& cursor, U64 size) {
        cursor.offset += size;
    }

    coroutine::Task<BlobCursor> create_cursor(pager::ReadHandle tx, U64 page_idx) {
        BlobCursor cursor;
        co_await load(cursor.blob, tx, page_idx);
        co_return cursor;
    }

    coroutine::Task<void> read(BlobCursor& cursor, U8* dst, U64 size) {
        co_await get(cursor.blob, dst, size, cursor.offset);
        cursor.offset += size;
    }

    coroutine::Task<TArrayView<const U8>> peek(BlobCursor& cursor) {
        TArrayView<const U8> block = co_await rblock(cursor.blob, cursor.offset);
        co_return TArrayView<const U8>(block.ptr, min(block.length, cursor.blob.size_bytes - cursor.offset));
    }
}
