export module plexdb.blob.paged;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager;

export namespace plexdb::blob {
    // @todo partial blob header loading?

    // A static blob is divided into two parts, the header and body. The header
    // contains a list of all the pages the blob covers (including the header).
    // If there is only one page then there is no header.
    //
    // +------------+------------------------------+
    // |   header   |          ...body...          |
    // +------------+------------------------------+
    //
    // The header and body can cross page boudaries
    // +----+----+----+----+------------------+----+
    // | p1 | p2 | p3 | p4 |       ...        | pN |
    // +----+----+----+----+------------------+----+
    // *note pages do not have to be contiguous
    //
    // This allows offset reads without traversing any extra pages.
    // @note a blob read through a `pager::ReadHandle` cannot be written
    template<pager::Handle H>
    struct BlobStaticPaged {
        H                    tx = {};
        U64                  size_bytes;
        U64                  header_bytes;
        TArrayView<U64, U64> pages;

        BlobStaticPaged() = default;
        BlobStaticPaged(BlobStaticPaged&& other);

        BlobStaticPaged& operator=(BlobStaticPaged&& other);

        ~BlobStaticPaged();

        BlobStaticPaged(const BlobStaticPaged& other)            = delete;
        BlobStaticPaged& operator=(const BlobStaticPaged& other) = delete;
    };
    coroutine::Task<U64> create_paged_static(pager::WriteHandle tx, U64 size);
    template<pager::Handle H>
    coroutine::Task<> load(BlobStaticPaged<H>& blob, H tx, U64 in_page, U64 in_size);

    // A dynamic blob is divided into two parts, the header and body. The header
    // (if present) is a singly linked list, with header containing as entries
    // for the data pages, in order from 1 -> n. The first data page is special
    // and contains in the first U64 the size, and last U64 the page of the first
    // header.
    //
    // +----+----+-----+----+----+----+-----+----+----+
    // | d0 | h1 | ... | h3 | d1 | d2 | ... | d3 | d4 |
    // +----+----+-----+----+----+----+-----+----+----+
    // *note pages do not have to be contiguous, this ordering is conceptual
    //
    // This allows appending/truncating without copying or shifting, while
    // preserving offset reads. Disadvantage in that reading offset into large
    // blob requires reading first data page.
    template<pager::Handle H>
    struct BlobDynamicPaged {
        H                    tx         = {};
        U64                  size_bytes = 0;
        TArrayView<U64, U64> header_pages;
        TArrayView<U64, U64> data_pages;
        U64                  page_capacity = 0; // pages allocated at data_pages.ptr, for both views

        BlobDynamicPaged() = default;
        BlobDynamicPaged(BlobDynamicPaged&& other);

        BlobDynamicPaged& operator=(BlobDynamicPaged&& other);

        ~BlobDynamicPaged();

        // @todo
        BlobDynamicPaged(const BlobDynamicPaged& other)            = delete;
        BlobDynamicPaged& operator=(const BlobDynamicPaged& other) = delete;
    };
    coroutine::Task<U64> create_paged_dynamic(pager::WriteHandle tx, U64 initial_size = 0);
    template<pager::Handle H>
    coroutine::Task<> load(BlobDynamicPaged<H>& blob, H tx, U64 in_page);
}
