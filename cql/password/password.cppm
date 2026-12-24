export module cql.password;

import plexdb.base;

using namespace plexdb;

// salted password hashes for stored roles: PBKDF2-HMAC-SHA256 (RFC 8018), kept as
// `pbkdf2_sha256$<iterations>$<salt hex>$<hash hex>`
export namespace cql::password {
    constexpr U64 SHA256_BYTE_COUNT = 32;

    void sha256(const U8* data, U64 length, U8 (&out)[SHA256_BYTE_COUNT]);

    // a hash of `password` under a fresh random salt
    AutoString8 hash(String8 password);

    // whether `password` hashes to `stored`; false for a value that is not such a hash
    bool verify(String8 password, String8 stored);

    // whether `stored` has the form `hash` produces
    bool is_hash(String8 stored);
}
