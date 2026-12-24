export module cql.native.auth;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

export namespace cql::native {
    using namespace plexdb;

    struct AuthCredential {
        AutoString8 username;
        AutoString8 password;
    };

    // The `username:password` lines of the file at `path`, at least one; blank lines and lines
    // starting with '#' are skipped.
    Expected<DynamicArray<AuthCredential>, String8> load_credentials(String8 path);

    struct SaslPlain {
        String8 username;
        String8 password;
    };

    // `[authzid] NUL authcid NUL passwd`; views into `token`
    Optional<SaslPlain> parse_sasl_plain(TArrayView<const U8> token);
}
