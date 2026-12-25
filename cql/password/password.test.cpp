#include <catch2/catch_test_macros.hpp>

import plexdb.base;

import cql.password;

using namespace plexdb;

TEST_CASE("a password verifies only against its own hash", "[cql][password]") {
    AutoString8 stored = cql::password::hash("secret");
    CHECK(cql::password::is_hash(stored));
    CHECK(cql::password::verify("secret", stored));
    CHECK_FALSE(cql::password::verify("Secret", stored));
    CHECK_FALSE(cql::password::verify("", stored));
    CHECK(cql::password::hash("secret") != stored);
    CHECK_FALSE(cql::password::is_hash("$2a$04$PoiUnv/9OZ5nYjlN087uIe5KLMV6yJfDkgKAAHO0pRVTEvB3UQU/i"));
    CHECK_FALSE(cql::password::verify("secret", "secret"));
    CHECK_FALSE(cql::password::is_hash(""));
}

TEST_CASE("a hash of another cost is not accepted, it could exhaust memory", "[cql][password]") {
    CHECK_FALSE(cql::password::is_hash("$argon2id$v=19$m=4194304,t=2,p=1$c2FsdHNhbHRzYWx0c2FsdA$AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"));
}
