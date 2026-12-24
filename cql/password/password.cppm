export module cql.password;

import plexdb.base;

using namespace plexdb;

// salted password hashes for stored roles: Argon2id (RFC 9106), in its standard string form
// @note a hash takes 64 MiB and tens of milliseconds by design, so keep it off the event loop
export namespace cql::password {
    // a hash of `password` under a fresh random salt
    AutoString8 hash(String8 password);

    // whether `password` hashes to `stored`; false for a value that is not such a hash
    bool verify(String8 password, String8 stored);

    // takes as long as `verify`, so that a missing role answers no sooner than a wrong password
    void verify_nothing(String8 password);

    // whether `stored` has the form and cost `hash` produces
    bool is_hash(String8 stored);
}
