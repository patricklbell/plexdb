module;
#include <coroutine>

module plexdb.blob.paged;

import plexdb.threads;
import plexdb.arena;
import plexdb.os;
import plexdb.coroutine;
import plexdb.blob.paged.detail;

namespace plexdb::blob {
    template<pager::Handle H>
    coroutine::Task<> load(BlobStaticPaged<H>& blob, H tx, U64 in_page, U64 in_size) {
        U64 page_size = pager::page_size(*tx.pager);

        blob.tx         = tx;
        blob.size_bytes = in_size;

        if (blob.size_bytes <= page_size) {
            blob.header_bytes = 0;

            U64* pages_ptr = reinterpret_cast<U64*>(os::allocate(sizeof(U64)));
            pages_ptr[0]   = in_page;
            blob.pages     = TArrayView<U64, U64>(pages_ptr, 1);
            co_return;
        }

        // @note first header page is implicit
        U64 x             = blob.size_bytes - page_size;
        U64 h             = calculate_header_bytes(x, page_size);
        blob.header_bytes = h;

        assert_true(h % sizeof(U64) == 0, "header bytes have correct alignment");

        {
            U64  pages_count = 1 + h / sizeof(U64);
            U64* pages_ptr   = reinterpret_cast<U64*>(os::allocate(sizeof(U64) * pages_count));
            pages_ptr[0]     = in_page;

            U64 h_page_idx = 1;
            U64 h_offset   = 0;
            U64 h_page     = pages_ptr[0];
            while (h_offset + page_size < h) {
                const U8* data = co_await pager::rpage(tx, h_page);
                os::memory_copy(&pages_ptr[1 + h_offset / sizeof(U64)], data, page_size); // @note skip root

                h_offset += page_size;
                h_page = pages_ptr[h_page_idx];
                h_page_idx++;
            }

            const U8* data = co_await pager::rpage(tx, h_page);
            os::memory_copy(&pages_ptr[1 + h_offset / sizeof(U64)], data, h - h_offset); // @note skip root

            blob.pages = TArrayView(pages_ptr, pages_count);
        }
    }

    template<pager::Handle H>
    BlobStaticPaged<H>::BlobStaticPaged(BlobStaticPaged&& other)
        : tx(other.tx)
        , size_bytes(other.size_bytes)
        , header_bytes(other.header_bytes)
        , pages(other.pages) {
        other.pages.ptr = nullptr;
    }

    template<pager::Handle H>
    BlobStaticPaged<H>& BlobStaticPaged<H>::operator=(BlobStaticPaged&& other) {
        if (this != &other) {
            os::deallocate(this->pages.ptr, sizeof(U64) * this->pages.length);

            this->header_bytes = other.header_bytes;
            this->size_bytes   = other.size_bytes;
            this->tx           = other.tx;
            this->pages        = other.pages;

            other.pages.ptr    = nullptr;
            other.header_bytes = 0;
            other.size_bytes   = 0;
        }

        return *this;
    }

    template<pager::Handle H>
    BlobStaticPaged<H>::~BlobStaticPaged() {
        os::deallocate(this->pages.ptr, sizeof(U64) * this->pages.length);
    }

    coroutine::Task<U64> create_paged_static(pager::WriteHandle tx, U64 size) {
        U64 page_size = pager::page_size(*tx.pager);
        assert_true(page_size >= 2 * sizeof(U64), "not enough space in page to fit blob header");

        if (size <= page_size) {
            co_return co_await pager::new_page(tx);
        }

        // @note first header page is implicit
        U64 x = size - page_size;
        U64 h = calculate_header_bytes(x, page_size);
        U64 t = size + h;

        U64 total_page_count = ceil_div(t, page_size);
        assert_true(total_page_count > 0, "expected at least one page");

        U64 root;

        {
            // @note heap, not scratch: others use the scratch arena while this suspends
            DynamicArray<U64> pages;
            resize(pages, max(total_page_count, 1 + h / sizeof(U64))); // the header may have unused entries

            for (U64 idx = 0; idx < total_page_count; idx++) {
                // @todo bulk?
                pages[idx] = co_await pager::new_page(tx);
            }
            root = pages[0];

            U64 h_offset   = 0;
            U64 h_page_idx = 0;
            while (h_offset + page_size < h) {
                U8* data = co_await pager::rwpage(tx, pages[h_page_idx]);
                os::memory_copy(data, &pages[1 + h_offset / sizeof(U64)], page_size); // @note remove root
                h_page_idx++;
                h_offset += page_size;
            }

            U8* data = co_await pager::rwpage(tx, pages[h_page_idx]);
            os::memory_copy(data, &pages[1 + h_offset / sizeof(U64)], h - h_offset); // @note remove root
        }

        co_return root;
    }

    template<pager::Handle H>
    coroutine::Task<> load(BlobDynamicPaged<H>& blob, H tx, U64 in_page) {
        U64 page_size = pager::page_size(*tx.pager);

        blob.tx = tx;

        const U64 entry_count_per_page = page_size / sizeof(U64) - 1;
        const U64 next_page_entry_idx  = page_size / sizeof(U64) - 1;
        const U64 size_entry_idx       = 0;
        assert_true(next_page_entry_idx != size_entry_idx, "size and next page overlap");

        const U64* first_data_entries = reinterpret_cast<const U64*>(co_await pager::rpage(tx, in_page));
        blob.size_bytes               = first_data_entries[size_entry_idx];
        const U64 data_size_bytes     = blob.size_bytes + 2 * sizeof(U64);

        const U64 data_page_count = ceil_div(data_size_bytes, page_size);
        // @note first data page entry is implicit
        const U64 header_page_count = ceil_div(data_page_count - 1, entry_count_per_page);
        const U64 total_page_count  = data_page_count + header_page_count;

        assert_true(total_page_count > 0, "dynamic blob has at least one page");
        U64* pages_ptr = reinterpret_cast<U64*>(os::allocate(sizeof(U64) * total_page_count));

        blob.data_pages    = TArrayView(pages_ptr, 0_u64);
        blob.page_capacity = total_page_count;
        append_in_place(blob.data_pages, in_page);

        // @note done if no headers to traverse
        if (header_page_count == 0) {
            blob.header_pages = TArrayView<U64, U64>();
            co_return;
        }

        blob.header_pages = TArrayView(&pages_ptr[data_page_count], 0_u64);

        // traverse header linked list
        append_in_place(blob.header_pages, first_data_entries[next_page_entry_idx]);
        for (;;) {
            U64        header_page = blob.header_pages[blob.header_pages.length - 1];
            const U64* entries     = reinterpret_cast<const U64*>(co_await pager::rpage(tx, header_page));

            bool last_header_page = blob.header_pages.length >= header_page_count;

            // @note handles partially filled last header page
            U64 entry_count = last_header_page ? (data_page_count - blob.data_pages.length) : entry_count_per_page;
            os::memory_append_copy(blob.data_pages, TArrayView(entries, entry_count));

            if (!last_header_page) {
                append_in_place(blob.header_pages, entries[next_page_entry_idx]);
            } else {
                break;
            }
        }

        assert_true(blob.header_pages.length == header_page_count, "header page view matches calculation");
        assert_true(blob.data_pages.length == data_page_count, "data page view matches calculation");
    }

    template<pager::Handle H>
    BlobDynamicPaged<H>::BlobDynamicPaged(BlobDynamicPaged&& other)
        : tx(other.tx)
        , size_bytes(other.size_bytes)
        , header_pages(other.header_pages)
        , data_pages(other.data_pages)
        , page_capacity(other.page_capacity) {
        other.data_pages.ptr = nullptr;
    }

    template<pager::Handle H>
    BlobDynamicPaged<H>& BlobDynamicPaged<H>::operator=(BlobDynamicPaged&& other) {
        if (this != &other) {
            os::deallocate(this->data_pages.ptr, sizeof(U64) * this->page_capacity);

            this->size_bytes    = other.size_bytes;
            this->tx            = other.tx;
            this->header_pages  = other.header_pages;
            this->data_pages    = other.data_pages;
            this->page_capacity = other.page_capacity;

            other.data_pages.ptr = nullptr;
        }

        return *this;
    }

    template<pager::Handle H>
    BlobDynamicPaged<H>::~BlobDynamicPaged() {
        os::deallocate(this->data_pages.ptr, sizeof(U64) * this->page_capacity);
    }

    coroutine::Task<U64> create_paged_dynamic(pager::WriteHandle tx, U64 initial_size) {
        U64 page_size = pager::page_size(*tx.pager);
        assert_true(page_size > 2 * sizeof(U64), "enough space in page");

        U64  page     = co_await pager::new_page(tx);
        U64* size_ptr = reinterpret_cast<U64*>(co_await pager::rwpage(tx, page));
        *size_ptr     = 0;

        // @todo @perf avoid allocations and unnecessary reads
        if (initial_size != 0) {
            BlobDynamicPaged<pager::WriteHandle> blob;
            co_await load(blob, tx, page);
            co_await resize_impl(blob, initial_size);
        }

        co_return page;
    }

    template struct BlobStaticPaged<pager::ReadHandle>;
    template struct BlobStaticPaged<pager::WriteHandle>;
    template struct BlobDynamicPaged<pager::ReadHandle>;
    template struct BlobDynamicPaged<pager::WriteHandle>;
    template coroutine::Task<> load(BlobStaticPaged<pager::ReadHandle>&, pager::ReadHandle, U64, U64);
    template coroutine::Task<> load(BlobStaticPaged<pager::WriteHandle>&, pager::WriteHandle, U64, U64);
    template coroutine::Task<> load(BlobDynamicPaged<pager::ReadHandle>&, pager::ReadHandle, U64);
    template coroutine::Task<> load(BlobDynamicPaged<pager::WriteHandle>&, pager::WriteHandle, U64);
}
