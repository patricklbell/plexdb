export module plexdb.blob.paged.detail;

import plexdb.base;
import plexdb.coroutine;
import plexdb.blob.paged;
import plexdb.pager;

export namespace plexdb::blob {
    U64 calculate_header_bytes(U64 x, U64 p);

    // reads take either handle; writes only a write handle
    template<pager::Handle H>
    U64 size(const BlobStaticPaged<H>& blob);
    template<pager::Handle H>
    coroutine::ValueTask<TArrayView<const U8>> rblock(BlobStaticPaged<H>& blob, U64 offset);
    coroutine::ValueTask<TArrayView<U8>>       rwblock(BlobStaticPaged<pager::WriteHandle>& blob, U64 offset);
    coroutine::Task<void>                      remove_impl(BlobStaticPaged<pager::WriteHandle>& blob);

    template<pager::Handle H>
    U64 size(const BlobDynamicPaged<H>& blob);
    template<pager::Handle H>
    coroutine::ValueTask<TArrayView<const U8>> rblock(BlobDynamicPaged<H>& blob, U64 offset);
    coroutine::ValueTask<TArrayView<U8>>       rwblock(BlobDynamicPaged<pager::WriteHandle>& blob, U64 offset);
    coroutine::Task<void>                      remove_impl(BlobDynamicPaged<pager::WriteHandle>& blob);
    coroutine::Task<void>                      resize_impl(BlobDynamicPaged<pager::WriteHandle>& blob, U64 new_size);
}
