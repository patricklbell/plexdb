#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.bytes;
import plexdb.dynamic.containers;
import plexdb.test.throwing_asserts;

using namespace plexdb;

TEST_CASE("a byte reader takes back what was put", "[bytes]") {
    DynamicArray<U8> out;
    put(out, U8(7));
    put(out, S64(-5));
    put_bytes(out, "abc", 3);
    put_bytes(out, nullptr, 0);

    ByteReader r = reader_of({out.ptr, out.length});
    CHECK(remaining(r) == 12);
    CHECK(take<U8>(r) == 7);
    CHECK(take<S64>(r) == -5);
    TArrayView<const U8> bytes = take_bytes(r, 3);
    CHECK(bytes.length == 3);
    CHECK(bytes.ptr[2] == 'c');
    CHECK(remaining(r) == 0);
}

TEST_CASE("a byte reader refuses to read past its end", "[bytes]") {
    U8              stored[6] = {};
    ThrowingAsserts throwing;
    ByteReader      r = reader_of({stored, 6});
    SECTION("a value") {
        CHECK_THROWS_AS(take<U64>(r), AssertFailed);
    }
    SECTION("bytes") {
        CHECK_THROWS_AS(take_bytes(r, 7), AssertFailed);
    }
    SECTION("a length that would wrap the pointer") {
        CHECK_THROWS_AS(take_bytes(r, MAX_U64), AssertFailed);
    }
}
