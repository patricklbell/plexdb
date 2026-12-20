#include <catch2/catch_test_macros.hpp>

import plexdb.base;

import cql.password;

using namespace plexdb;

namespace {
    AutoString8 sha256_hex(String8 text) {
        U8 digest[cql::password::SHA256_BYTE_COUNT];
        cql::password::sha256(reinterpret_cast<const U8*>(text.data), text.length, digest);
        AutoString8 out{""};
        for (U8 b : digest) {
            out += String8(fmt("%02x", b));
        }
        return out;
    }
}

TEST_CASE("SHA-256 matches the FIPS 180-4 examples", "[cql][password]") {
    CHECK(sha256_hex("") == String8("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK(sha256_hex("abc") == String8("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == String8("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
}

TEST_CASE("A password verifies only against its own hash", "[cql][password]") {
    AutoString8 stored = cql::password::hash("secret");
    CHECK(cql::password::is_hash(stored));
    CHECK(cql::password::verify("secret", stored));
    CHECK_FALSE(cql::password::verify("Secret", stored));
    CHECK_FALSE(cql::password::verify("", stored));
    CHECK(cql::password::hash("secret") != stored);
    CHECK_FALSE(cql::password::is_hash("$2a$04$PoiUnv/9OZ5nYjlN087uIe5KLMV6yJfDkgKAAHO0pRVTEvB3UQU/i"));
    CHECK_FALSE(cql::password::verify("secret", "secret"));
}
