#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <plexdb/test_macros/test_macros.h>

import plexdb.base;
import plexdb.os;
import plexdb.pager;
import plexdb.blob;
import plexdb.dynamic.containers;
import plexdb.threads;
import plexdb.arena;
import plexdb.test.pager_helpers;
import plexdb.test.sim_io;

using namespace plexdb;
using namespace plexdb::blob;

// a blob read through a read handle cannot be written
template<typename B>
concept Writable = requires(B& b, const U8* data) { blob::update(b, data, 1); };
template<typename B>
concept Readable = requires(B& b, U8* out) { blob::get(b, out, 1); };
static_assert(!Writable<BlobDynamicPaged<pager::ReadHandle>> && Readable<BlobDynamicPaged<pager::ReadHandle>>);
static_assert(Writable<BlobDynamicPaged<pager::WriteHandle>> && Readable<BlobDynamicPaged<pager::WriteHandle>>);

// @todo decouple from implementation
// @todo test refreshing blob from database between each operation

PAGER_TEST_CASE("static blob - update", "[plexdb.blob.paged]") {
    os::File pfile(os::file_tmp());
    os::File pfile_wal{os::file_tmp()};
    U64      page_size = 128_u64;
    U64      blob_size = 256_u64;

    threads::Scope scratch = threads::scratch();
    U8*            data    = arena::push_array<U8>(*scratch.arena, blob_size);

    for (U64 i = 0; i < blob_size; i++) {
        data[i] = 0;
    }

    Pager pager;

    co_await create_test_pager(pager, pfile, pfile_wal, page_size);
    pager::WriteTx                      tx        = co_await pager::begin_write(pager);
    U64                                 root_page = co_await create_paged_static(tx.handle, blob_size);
    BlobStaticPaged<pager::WriteHandle> b;
    co_await blob::load(b, tx.handle, root_page, blob_size);

    SECTION("full update") {
        for (U64 i = 0; i < blob_size; i++) {
            data[i] = i + 1;
        }

        co_await update(b, data, blob_size);

        U8* read_back = arena::push_array<U8>(*scratch.arena, blob_size);
        co_await get(b, read_back, blob_size);

        REQUIRE(TArrayView(read_back, blob_size) == TArrayView(data, blob_size));
    }

    SECTION("partial update with offset") {
        U64 offset = 100;
        U64 length = 50;

        for (U64 i = 0; i < length; i++) {
            data[offset + i] = i + 1;
        }

        co_await update(b, data + offset, length, offset);

        U8* read_back = arena::push_array<U8>(*scratch.arena, blob_size);
        co_await get(b, read_back, blob_size);

        for (U64 i = 0; i < blob_size; i++) {
            CAPTURE(i);
            if (i >= offset && i < offset + length) {
                REQUIRE(read_back[i] == data[i]);
            } else {
                REQUIRE(read_back[i] == 0);
            }
        }
    }
    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("static blob - get", "[plexdb.blob.paged]") {
    os::File pfile(os::file_tmp());
    os::File pfile_wal{os::file_tmp()};
    U64      page_size = 128_u64;
    U64      blob_size = 256_u64;

    threads::Scope scratch   = threads::scratch();
    U8*            data      = arena::push_array<U8>(*scratch.arena, blob_size);
    U8*            read_back = arena::push_array<U8>(*scratch.arena, blob_size);

    for (U64 i = 0; i < blob_size; i++) {
        data[i] = i + 1;
    }

    Pager pager;

    co_await create_test_pager(pager, pfile, pfile_wal, page_size);
    pager::WriteTx                      tx        = co_await pager::begin_write(pager);
    U64                                 root_page = co_await create_paged_static(tx.handle, blob_size);
    BlobStaticPaged<pager::WriteHandle> b;
    co_await blob::load(b, tx.handle, root_page, blob_size);

    co_await update(b, data, blob_size);

    SECTION("full get") {
        co_await get(b, read_back, blob_size);
        REQUIRE(TArrayView(read_back, blob_size) == TArrayView(data, blob_size));
    }

    SECTION("partial get with offset") {
        U64 offset = 50;
        U64 length = 100;

        co_await get(b, read_back, length, offset);

        for (U64 i = 0; i < length; i++) {
            CAPTURE(i);
            REQUIRE(read_back[i] == data[offset + i]);
        }
    }
    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("static blob - remove", "[plexdb.blob.paged]") {
    os::File pfile(os::file_tmp());
    os::File pfile_wal{os::file_tmp()};
    U64      page_size = 128_u64;
    U64      blob_size = 128_u64;

    threads::Scope scratch = threads::scratch();
    Pager          pager;
    co_await create_test_pager(pager, pfile, pfile_wal, page_size);
    U64 initial_page_count = pager.writer.extent;

    pager::WriteTx                      tx        = co_await pager::begin_write(pager);
    U64                                 root_page = co_await create_paged_static(tx.handle, blob_size);
    BlobStaticPaged<pager::WriteHandle> b;
    co_await blob::load(b, tx.handle, root_page, blob_size);

    U8 dummy_data[128] = {};
    co_await update(b, dummy_data, blob_size);

    SECTION("deletes pages from pager") {
        co_await remove(b);

        REQUIRE(pager.writer.extent == initial_page_count);
    }
    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("dynamic blob - basic operations", "[plexdb.blob.paged]") {
    os::File pfile(os::file_tmp());
    os::File pfile_wal{os::file_tmp()};
    U64      page_size    = 128_u64;
    U64      initial_size = 256_u64;

    threads::Scope scratch = threads::scratch();
    U8*            data    = arena::push_array<U8>(*scratch.arena, 1024);

    Pager pager;

    co_await create_test_pager(pager, pfile, pfile_wal, page_size);
    pager::WriteTx                       tx        = co_await pager::begin_write(pager);
    U64                                  root_page = co_await create_paged_dynamic(tx.handle, initial_size);
    BlobDynamicPaged<pager::WriteHandle> b;
    co_await blob::load(b, tx.handle, root_page);

    SECTION("update and get") {
        for (U64 i = 0; i < initial_size; i++) {
            data[i] = i + 1;
        }

        co_await update(b, data, initial_size);

        U8* read_back = arena::push_array<U8>(*scratch.arena, initial_size);
        co_await get(b, read_back, initial_size);

        for (U64 i = 0; i < initial_size; i++) {
            CAPTURE(i);
            REQUIRE(read_back[i] == data[i]);
        }
    }

    SECTION("partial update with offset") {
        U64 offset = 100;
        U64 length = 50;

        for (U64 i = 0; i < initial_size; i++) {
            data[i] = 0;
        }
        for (U64 i = 0; i < length; i++) {
            data[offset + i] = i + 1;
        }

        co_await update(b, data, initial_size);

        U8* read_back = arena::push_array<U8>(*scratch.arena, initial_size);
        co_await get(b, read_back, initial_size);

        for (U64 i = 0; i < initial_size; i++) {
            CAPTURE(i);
            if (i >= offset && i < offset + length) {
                REQUIRE(read_back[i] == data[i]);
            } else {
                REQUIRE(read_back[i] == 0);
            }
        }
    }
    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("dynamic blob - resize up", "[plexdb.blob.paged]") {
    os::File pfile(os::file_tmp());
    os::File pfile_wal{os::file_tmp()};
    U64      page_size    = 128_u64;
    U64      initial_size = 100_u64;

    threads::Scope scratch = threads::scratch();
    U8*            data    = arena::push_array<U8>(*scratch.arena, 1024);

    Pager pager;

    co_await create_test_pager(pager, pfile, pfile_wal, page_size);
    pager::WriteTx                       tx        = co_await pager::begin_write(pager);
    U64                                  root_page = co_await create_paged_dynamic(tx.handle, initial_size);
    BlobDynamicPaged<pager::WriteHandle> b;
    co_await blob::load(b, tx.handle, root_page);

    for (U64 i = 0; i < initial_size; i++) {
        data[i] = i + 1;
    }
    co_await update(b, data, initial_size);

    SECTION("resize to fit in same pages") {
        U64 new_size = 110_u64;
        co_await resize(b, new_size);

        REQUIRE(b.size_bytes == new_size);

        U8* read_back = arena::push_array<U8>(*scratch.arena, new_size);
        co_await get(b, read_back, initial_size);
        REQUIRE(TArrayView(read_back, initial_size) == TArrayView(data, initial_size));
    }

    SECTION("resize requiring new data pages") {
        U64 new_size       = 300_u64;
        U64 old_page_count = pager.writer.extent;

        co_await resize(b, new_size);

        REQUIRE(b.size_bytes == new_size);
        REQUIRE(pager.writer.extent > old_page_count);

        U8* read_back = arena::push_array<U8>(*scratch.arena, new_size);
        co_await get(b, read_back, initial_size);
        REQUIRE(TArrayView(read_back, initial_size) == TArrayView(data, initial_size));

        for (U64 i = initial_size; i < new_size; i++) {
            data[i] = i + 1;
        }
        co_await update(b, data + initial_size, new_size - initial_size, initial_size);

        co_await get(b, read_back, new_size);
        REQUIRE(TArrayView(read_back, new_size) == TArrayView(data, new_size));
    }

    SECTION("resize from single data page to multiple") {
        U64 single_page_size = 50_u64;
        co_await resize(b, single_page_size);

        for (U64 i = 0; i < single_page_size; i++) {
            data[i] = i + 1;
        }
        co_await update(b, data, single_page_size);

        U64 multi_page_size = 500_u64;
        co_await resize(b, multi_page_size);

        REQUIRE(b.size_bytes == multi_page_size);
        REQUIRE(b.header_pages.length > 0);

        U8* read_back = arena::push_array<U8>(*scratch.arena, multi_page_size);
        co_await get(b, read_back, single_page_size);
        REQUIRE(TArrayView(read_back, single_page_size) == TArrayView(data, single_page_size));
    }

    SECTION("resize requiring new header pages") {
        U64 entry_count_per_page = (page_size - sizeof(U64)) / sizeof(U64);
        U64 size_for_full_header = (1 + entry_count_per_page) * page_size;
        U64 size_fo_one_header   = size_for_full_header - 2 * sizeof(U64);

        co_await resize(b, size_fo_one_header);
        REQUIRE(b.header_pages.length == 1);

        U64 size_for_two_headers = size_for_full_header + page_size;
        co_await resize(b, size_for_two_headers);

        REQUIRE(b.size_bytes == size_for_two_headers);
        REQUIRE(b.header_pages.length == 2);
    }

    SECTION("resize directly to require multiple header pages") {
        U64 entry_count_per_page  = (page_size - sizeof(U64)) / sizeof(U64);
        U64 size_for_full_header  = (1 + entry_count_per_page) * page_size;
        U64 size_for_four_headers = 3 * size_for_full_header + page_size - 2 * sizeof(U64);

        co_await resize(b, size_for_four_headers);

        REQUIRE(b.size_bytes == size_for_four_headers);
        REQUIRE(b.header_pages.length == 4);
    }
    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("dynamic blob - resize down", "[plexdb.blob.paged]") {
    os::File pfile(os::file_tmp());
    os::File pfile_wal{os::file_tmp()};
    U64      page_size    = 128_u64;
    U64      initial_size = 500_u64;

    threads::Scope scratch = threads::scratch();
    U8*            data    = arena::push_array<U8>(*scratch.arena, 1024);

    Pager pager;

    co_await create_test_pager(pager, pfile, pfile_wal, page_size);
    pager::WriteTx                       tx        = co_await pager::begin_write(pager);
    U64                                  root_page = co_await create_paged_dynamic(tx.handle, initial_size);
    BlobDynamicPaged<pager::WriteHandle> b;
    co_await blob::load(b, tx.handle, root_page);

    for (U64 i = 0; i < initial_size; i++) {
        data[i] = i + 1;
    }
    co_await update(b, data, initial_size);

    SECTION("resize down within same pages") {
        U64 new_size = 450_u64;
        co_await resize(b, new_size);

        REQUIRE(b.size_bytes == new_size);

        U8* read_back = arena::push_array<U8>(*scratch.arena, new_size);
        co_await get(b, read_back, new_size);
        REQUIRE(TArrayView(read_back, new_size) == TArrayView(data, new_size));
    }

    SECTION("resize down freeing data pages") {
        U64 new_size       = 200_u64;
        U64 old_page_count = pager.writer.extent;

        co_await resize(b, new_size);

        REQUIRE(b.size_bytes == new_size);
        REQUIRE(pager.writer.extent < old_page_count);

        U8* read_back = arena::push_array<U8>(*scratch.arena, new_size);
        co_await get(b, read_back, new_size);
        REQUIRE(TArrayView(read_back, new_size) == TArrayView(data, new_size));
    }

    SECTION("resize down frees header pages") {
        U64 entry_count_per_page = (page_size - sizeof(U64)) / sizeof(U64);
        U64 size_for_two_headers = (1 + 2 * entry_count_per_page) * page_size - 2 * sizeof(U64);

        co_await resize(b, size_for_two_headers);
        REQUIRE(b.header_pages.length == 2);

        U64 size_for_one_header = (1 + entry_count_per_page) * page_size - 2 * sizeof(U64);
        co_await resize(b, size_for_one_header);

        REQUIRE(b.size_bytes == size_for_one_header);
        REQUIRE(b.header_pages.length == 1);
    }

    SECTION("resize down to single data page") {
        U64 new_size = 50_u64;
        co_await resize(b, new_size);

        REQUIRE(b.size_bytes == new_size);
        REQUIRE(b.data_pages.length == 1);
        REQUIRE(b.header_pages.length == 0);

        U8* read_back = arena::push_array<U8>(*scratch.arena, new_size);
        co_await get(b, read_back, new_size);
        REQUIRE(TArrayView(read_back, new_size) == TArrayView(data, new_size));
    }
    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("dynamic blob - resize edge cases", "[plexdb.blob.paged]") {
    os::File pfile(os::file_tmp());
    os::File pfile_wal{os::file_tmp()};
    U64      page_size    = 128_u64;
    U64      initial_size = 100_u64;

    threads::Scope scratch = threads::scratch();
    Pager          pager;
    co_await create_test_pager(pager, pfile, pfile_wal, page_size);
    pager::WriteTx                       tx        = co_await pager::begin_write(pager);
    U64                                  root_page = co_await create_paged_dynamic(tx.handle, initial_size);
    BlobDynamicPaged<pager::WriteHandle> b;
    co_await blob::load(b, tx.handle, root_page);

    SECTION("resize to same size is no-op") {
        U64 old_page_count = pager.writer.extent;
        co_await resize(b, initial_size);

        REQUIRE(b.size_bytes == initial_size);
        REQUIRE(pager.writer.extent == old_page_count);
    }

    SECTION("resize to zero") {
        co_await resize(b, 0);

        REQUIRE(b.size_bytes == 0);
        REQUIRE(b.data_pages.length == 1); // Always at least one data page
        REQUIRE(b.header_pages.length == 0);
    }

    SECTION("multiple resizes") {
        co_await resize(b, 200);
        co_await resize(b, 400);
        co_await resize(b, 300);
        co_await resize(b, 100);

        REQUIRE(b.size_bytes == 100);
    }

    SECTION("resize up and down preserves data") {
        U8* data = arena::push_array<U8>(*scratch.arena, 1024);
        for (U64 i = 0; i < initial_size; i++) {
            data[i] = i + 1;
        }
        co_await update(b, data, initial_size);

        co_await resize(b, 500);
        co_await resize(b, initial_size);

        U8* read_back = arena::push_array<U8>(*scratch.arena, initial_size);
        co_await get(b, read_back, initial_size);
        REQUIRE(TArrayView(read_back, initial_size) == TArrayView(data, initial_size));
    }
    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("a forward reader fills in the ranges it is asked for", "[plexdb.blob.paged]") {
    constexpr U64 PAGE_SIZE = 256;

    os::File pfile(os::file_tmp());
    os::File pfile_wal{os::file_tmp()};
    Pager    pager;
    co_await create_test_pager(pager, pfile, pfile_wal, PAGE_SIZE);

    U64 seed = GENERATE(1_u64, 2_u64, 3_u64, 4_u64);
    CAPTURE(seed);
    SimRng           rng{.state = seed * 0x9E3779B97F4A7C15_u64};
    DynamicArray<U8> buffer;
    for (U64 round = 0; round < 50; round++) {
        DynamicArray<U8> model(1 + below(rng, 10 * PAGE_SIZE));
        for (U8& byte : model) {
            byte = U8(below(rng, 256));
        }
        pager::WriteTx                       tx   = co_await pager::begin_write(pager);
        U64                                  root = co_await create_paged_dynamic(tx.handle);
        BlobDynamicPaged<pager::WriteHandle> b;
        co_await blob::load(b, tx.handle, root);
        co_await insert(b, model.ptr, model.length);

        ForwardReader reader;
        co_await open(reader, tx.handle, root, buffer);
        REQUIRE(buffer.length == model.length);
        for (U64 from = below(rng, model.length); from < model.length; from += below(rng, 2 * PAGE_SIZE)) {
            U64 to = from + below(rng, model.length - from + 1);
            co_await read(reader, from, to);
            CAPTURE(round, model.length, from, to);
            REQUIRE(os::memory_compare(buffer.ptr + from, model.ptr + from, to - from) == 0);
        }
        co_await pager::commit(move(tx));
    }
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("dynamic blob - remove", "[plexdb.blob.paged]") {
    os::File pfile(os::file_tmp());
    os::File pfile_wal{os::file_tmp()};
    U64      page_size = 128_u64;
    U64      blob_size = 500_u64;

    threads::Scope scratch = threads::scratch();
    Pager          pager;
    co_await create_test_pager(pager, pfile, pfile_wal, page_size);
    U64 initial_page_count = pager.writer.extent;

    pager::WriteTx                       tx        = co_await pager::begin_write(pager);
    U64                                  root_page = co_await create_paged_dynamic(tx.handle, blob_size);
    BlobDynamicPaged<pager::WriteHandle> b;
    co_await blob::load(b, tx.handle, root_page);

    U8 dummy_data[500] = {};
    co_await update(b, dummy_data, blob_size);

    SECTION("deletes all pages from pager") {
        co_await remove(b);

        REQUIRE(pager.writer.extent == initial_page_count);
    }
    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

static constexpr U64 HEAD_PAGE_BYTES     = 128;
static constexpr U64 HEAD_CAPACITY_BYTES = HEAD_PAGE_BYTES - 2 * sizeof(U64);

PAGER_TEST_CASE("head and read_all return a blob's bytes, whether or not they fit its first page", "[plexdb.blob.paged]") {
    U64 size = GENERATE(U64(0), U64(1), HEAD_CAPACITY_BYTES - 1, HEAD_CAPACITY_BYTES, HEAD_CAPACITY_BYTES + 1, 5 * HEAD_PAGE_BYTES);
    CAPTURE(size);
    os::File pfile(os::file_tmp());
    os::File pfile_wal{os::file_tmp()};
    Pager    pager;
    co_await create_test_pager(pager, pfile, pfile_wal, HEAD_PAGE_BYTES);

    DynamicArray<U8> data;
    for (U64 i = 0; i < size; i++) {
        push_back(data, U8(i * 7 + 1));
    }
    pager::WriteTx                       tx   = co_await pager::begin_write(pager);
    U64                                  page = co_await create_paged_dynamic(tx.handle);
    BlobDynamicPaged<pager::WriteHandle> b;
    co_await blob::load(b, tx.handle, page);
    co_await blob::insert(b, data.ptr, data.length);

    Head first = co_await blob::head(tx.handle, page);
    CHECK(first.size_bytes == size);
    REQUIRE(first.bytes.length == min(size, HEAD_CAPACITY_BYTES));
    CHECK(os::memory_compare(first.bytes.ptr, data.ptr, first.bytes.length) == 0);

    DynamicArray<U8>     buffer;
    TArrayView<const U8> bytes = co_await blob::read_all(tx.handle, page, buffer);
    REQUIRE(bytes.length == size);
    CHECK(os::memory_compare(bytes.ptr, data.ptr, size) == 0);
    CHECK((buffer.length > 0) == (size > HEAD_CAPACITY_BYTES));

    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}
