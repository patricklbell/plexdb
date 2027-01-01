module;
#include <coroutine>

module plexdb.blob.paged.detail;

import plexdb.pager;
import plexdb.os;
import plexdb.coroutine;

namespace plexdb::blob {
    // solve (note page alignment means it will always fit U64s):
    //  - x is the data byte count
    //  - h(x) is the header bytes for data bytes x
    //
    // h(x) := h'(x) + h'(h'(x)) + h'(h'(h'(x))) + ...
    //  - h'(x) is the header entries to store pages of x but not pages for the
    //    header itself.
    //
    // h'(x) = x*(8/p), note sizeof(U64) = 8
    // so h'(h'(...h'(x)...)) = x*(8/p)^n
    // this is a GP, s = g + g^2 + g^3 + .. = g + gs => s = g/(1 - g)
    // so h(x) = x*g/(1 - g) where g = 8/p
    U64 calculate_header_bytes(U64 x, U64 p) {
        F64 g = static_cast<F64>(sizeof(U64)) / p;
        return sizeof(U64) * static_cast<U64>(round_to_infinity(g / (1 - g) * x));
    }

    template<pager::Handle H>
    U64 size(const BlobStaticPaged<H>& blob) {
        return blob.size_bytes;
    }

    template<typename B, pager::Handle H>
        requires Either<B, const U8, U8>
    static coroutine::Task<TArrayView<B>> r_or_rw_block(BlobStaticPaged<H>& blob, U64 offset) {
        U64 page_size = pager::page_size(*blob.tx.pager);

        U64 address        = offset + blob.header_bytes;
        U64 page_idx       = address / page_size;
        U64 offset_in_page = address % page_size;

        auto block = [=](B* page) {
            return TArrayView<B>(page + offset_in_page, page_size - offset_in_page);
        };
        if constexpr (IsConst<B>) {
            return coroutine::map_result(pager::rpage(blob.tx, blob.pages[page_idx]), block);
        } else {
            return coroutine::map_result(pager::rwpage(blob.tx, blob.pages[page_idx]), block);
        }
    }
    template<pager::Handle H>
    coroutine::Task<TArrayView<const U8>> rblock(BlobStaticPaged<H>& blob, U64 offset) {
        return r_or_rw_block<const U8>(blob, offset);
    }
    coroutine::Task<TArrayView<U8>> rwblock(BlobStaticPaged<pager::WriteHandle>& blob, U64 offset) {
        return r_or_rw_block<U8>(blob, offset);
    }

    coroutine::Task<void> remove_impl(BlobStaticPaged<pager::WriteHandle>& blob) {
        for (U64 page : blob.pages) {
            co_await pager::delete_page(blob.tx, page);
        }
    }

    template<pager::Handle H>
    U64 size(const BlobDynamicPaged<H>& blob) {
        return blob.size_bytes;
    }

    template<typename B, pager::Handle H>
        requires Either<B, const U8, U8>
    static coroutine::Task<TArrayView<B>> r_or_rw_block(BlobDynamicPaged<H>& blob, U64 offset) {
        U64 page_size = pager::page_size(*blob.tx.pager);

        U64 address = offset + sizeof(U64);
        if (address + sizeof(U64) >= page_size) {
            address += sizeof(U64);
        }
        U64 page_idx       = address / page_size;
        U64 offset_in_page = address % page_size;

        assert_true(page_size > offset_in_page, "valid offset");
        U64 length = page_size - offset_in_page;
        // @note exclude trailing header page entry from first data page block
        if (page_idx == 0) {
            assert_true(length > sizeof(U64), "valid offset");
            length -= sizeof(U64);
        }

        auto block = [=](B* page) {
            return TArrayView<B>(page + offset_in_page, length);
        };
        if constexpr (IsConst<B>) {
            return coroutine::map_result(pager::rpage(blob.tx, blob.data_pages[page_idx]), block);
        } else {
            return coroutine::map_result(pager::rwpage(blob.tx, blob.data_pages[page_idx]), block);
        }
    }
    template<pager::Handle H>
    coroutine::Task<TArrayView<const U8>> rblock(BlobDynamicPaged<H>& blob, U64 offset) {
        return r_or_rw_block<const U8>(blob, offset);
    }
    coroutine::Task<TArrayView<U8>> rwblock(BlobDynamicPaged<pager::WriteHandle>& blob, U64 offset) {
        return r_or_rw_block<U8>(blob, offset);
    }

    coroutine::Task<void> remove_impl(BlobDynamicPaged<pager::WriteHandle>& blob) {
        for (U64 page : blob.data_pages) {
            co_await pager::delete_page(blob.tx, page);
        }
        for (U64 page : blob.header_pages) {
            co_await pager::delete_page(blob.tx, page);
        }
    }

    coroutine::Task<void> resize_impl(BlobDynamicPaged<pager::WriteHandle>& blob, U64 new_size) {
        U64 page_size = pager::page_size(*blob.tx.pager);

        assert_true(blob.data_pages.length > 0, "must be at least one data page");

        U64 old_size = blob.size_bytes;
        if (new_size == old_size) {
            co_return;
        }

        const U64 entry_count_per_page = page_size / sizeof(U64) - 1;
        const U64 next_page_entry_idx  = page_size / sizeof(U64) - 1;
        const U64 size_entry_idx       = 0;
        assert_true(next_page_entry_idx != size_entry_idx, "size and next page overlap");

        const U64 old_data_page_count   = blob.data_pages.length;
        const U64 old_header_page_count = blob.header_pages.length;
        const U64 old_total_page_count  = old_data_page_count + old_header_page_count;

        const U64 new_data_size_bytes   = new_size + 2 * sizeof(U64);
        const U64 new_data_page_count   = ceil_div(new_data_size_bytes, page_size);
        const U64 new_header_page_count = ceil_div(new_data_page_count - 1, entry_count_per_page);
        const U64 new_total_page_count  = new_data_page_count + new_header_page_count;

        const U64 first_data_page    = blob.data_pages[0];
        U64*      first_data_entries = reinterpret_cast<U64*>(co_await pager::rwpage(blob.tx, first_data_page));

        blob.size_bytes                    = new_size;
        first_data_entries[size_entry_idx] = new_size;
        if (new_total_page_count == old_total_page_count) {
            co_return;
        }

        assert_true(new_total_page_count > 0, "dynamic blob has at least one page");
        U64* new_pages_ptr    = reinterpret_cast<U64*>(os::allocate(sizeof(U64) * new_total_page_count));
        auto new_data_pages   = TArrayView(&new_pages_ptr[0], 0_u64);
        auto new_header_pages = (new_header_page_count > 0) ? TArrayView(&new_pages_ptr[new_data_page_count], 0_u64) : TArrayView<U64, U64>();

        if (new_total_page_count > old_total_page_count) {
            if (old_data_page_count == 1) {
                U64 first_header_page                   = co_await pager::new_page(blob.tx);
                first_data_entries[next_page_entry_idx] = first_header_page;

                append_in_place(new_header_pages, first_header_page);
                append_in_place(new_data_pages, first_data_page);
                // or copy existing header and data pages
            } else {
                os::memory_append_copy(new_data_pages, blob.data_pages);
                os::memory_append_copy(new_header_pages, blob.header_pages);
            }

            // fill in header entries with new data pages, appending header pages
            if (new_header_pages.length <= new_header_page_count) {
                for (;;) {
                    assert_true(new_header_pages.length > 0, "require root header page to build linked list");
                    U64 last_header_page = new_header_pages[new_header_pages.length - 1];

                    U64* entries = reinterpret_cast<U64*>(co_await pager::rwpage(blob.tx, last_header_page));

                    // account for old last header page being partially filled
                    U64 first_entry_idx = 0;
                    if (new_header_pages.length == old_header_page_count) {
                        first_entry_idx = old_data_page_count - (1 + (old_header_page_count - 1) * entry_count_per_page);
                        assert_true(first_entry_idx != 0, "zero sized header");
                    }

                    // account for new last header page being partially filled
                    U64 last_entry_count = entry_count_per_page;
                    if (new_header_pages.length == new_header_page_count) {
                        last_entry_count = new_data_page_count - (1 + (new_header_page_count - 1) * entry_count_per_page);
                        assert_true(last_entry_count != 0, "zero sized header");
                    }

                    assert_true(first_entry_idx <= last_entry_count, "entry bounds match resizing up");

                    // add new data pages
                    for (U64 entry_idx = first_entry_idx; entry_idx < last_entry_count; entry_idx++) {
                        U64 data_page      = co_await pager::new_page(blob.tx);
                        entries[entry_idx] = data_page;
                        append_in_place(new_data_pages, data_page);
                    }

                    // add next header page
                    if (new_header_pages.length < new_header_page_count) {
                        U64 header_page              = co_await pager::new_page(blob.tx);
                        entries[next_page_entry_idx] = header_page;
                        append_in_place(new_header_pages, header_page);
                    } else {
                        break;
                    }
                }
            }
        } else {
            os::memory_append_copy(new_data_pages, TArrayView(blob.data_pages.ptr, new_data_page_count));

            if (new_header_page_count > 0) {
                os::memory_append_copy(new_header_pages, TArrayView(blob.header_pages.ptr, new_header_page_count));
            }

            const U64 new_last_header_idx = max(new_header_page_count, 1_u64) - 1_u64;

            for (U64 header_idx = new_last_header_idx; header_idx < old_header_page_count; header_idx++) {
                U64  header_page = blob.header_pages[header_idx];
                U64* entries     = reinterpret_cast<U64*>(co_await pager::rwpage(blob.tx, header_page));

                // account for new last header page being partially filled
                U64 first_entry_idx = 0;
                if (header_idx + 1 == new_header_page_count) {
                    first_entry_idx = new_data_page_count - (1 + (new_header_page_count - 1) * entry_count_per_page);
                    assert_true(first_entry_idx != 0, "zero sized header");
                }

                // account for old last header page being partially filled
                U64 last_entry_count = entry_count_per_page;
                if (header_idx + 1 == old_header_page_count) {
                    last_entry_count = old_data_page_count - (1 + (old_header_page_count - 1) * entry_count_per_page);
                    assert_true(last_entry_count != 0, "zero sized header");
                }

                assert_true(first_entry_idx <= last_entry_count, "entry bounds match resizing down");

                for (U64 entry_idx = first_entry_idx; entry_idx < last_entry_count; entry_idx++) {
                    U64 data_page = entries[entry_idx];
                    co_await pager::delete_page(blob.tx, data_page);
                }

                if (header_idx + 1 > new_header_page_count) {
                    co_await pager::delete_page(blob.tx, header_page);
                }
            }
        }

        assert_true(new_data_pages.length == new_data_page_count, "data page view matches calculation");
        assert_true(new_header_pages.length == new_header_page_count, "header page view matches calculation");

        // @note data_pages and header_pages share a single allocation rooted at data_pages.ptr
        os::deallocate(blob.data_pages.ptr, sizeof(U64) * blob.page_capacity);

        blob.data_pages    = new_data_pages;
        blob.header_pages  = new_header_pages;
        blob.page_capacity = new_total_page_count;
    }

    template U64                                   size(const BlobStaticPaged<pager::ReadHandle>&);
    template U64                                   size(const BlobStaticPaged<pager::WriteHandle>&);
    template U64                                   size(const BlobDynamicPaged<pager::ReadHandle>&);
    template U64                                   size(const BlobDynamicPaged<pager::WriteHandle>&);
    template coroutine::Task<TArrayView<const U8>> rblock(BlobStaticPaged<pager::ReadHandle>&, U64);
    template coroutine::Task<TArrayView<const U8>> rblock(BlobStaticPaged<pager::WriteHandle>&, U64);
    template coroutine::Task<TArrayView<const U8>> rblock(BlobDynamicPaged<pager::ReadHandle>&, U64);
    template coroutine::Task<TArrayView<const U8>> rblock(BlobDynamicPaged<pager::WriteHandle>&, U64);
}
