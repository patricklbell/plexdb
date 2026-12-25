export module plexdb.pager.types;

import plexdb.base;

export namespace plexdb::pager {
    constexpr Array<U8, 6> HEADER_MAGIC{'p', 'X', 'D', 'b', 1, 12};
    constexpr Array<U8, 2> HEADER_CURRENT_VERSION{0, 3};

    // @padding
    // Page 0, written once, last, when open() formats a new database. Every other page is versioned and committed through the WAL.
    struct Header {
        Array<U8, sizeof(HEADER_MAGIC)>           magic;
        Array<U8, sizeof(HEADER_CURRENT_VERSION)> version;
        U64                                       page_size;
        U64                                       database_id; // random; the header of each of its WAL files holds it too
        U64                                       wal_count;
        U64                                       checksum; // xxh64 over the fields above
    };

    // the start of EXTENT_PAGE
    struct Extent {
        U64 page_count;
        U64 checksum; // xxh64 over page_count
    };

    constexpr U64 EXTENT_PAGE       = 1; // holds an Extent
    constexpr U64 ROOT_PAGE         = 2; // zeroed when formatted, then the database user's
    constexpr U64 FIRST_BITSET_PAGE = 3; // free-map pages follow, one per block of pages
}
