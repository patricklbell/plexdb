export module cql.native.auth;

import plexdb.base;
import plexdb.dynamic.containers;

// PasswordAuthenticator: credentials and SASL PLAIN.
export namespace cql::native {
    using namespace plexdb;

    struct AuthCredential {
        AutoString8 username;
        AutoString8 password;
    };

    // Appends the `username:password` lines of the file at `path`; blank lines and lines
    // starting with '#' are skipped. Returns an error message on failure.
    Optional<String8> load_credentials(String8 path, DynamicArray<AuthCredential>& out);

    struct SaslPlain {
        String8 username;
        String8 password;
    };

    // `[authzid] NUL authcid NUL passwd`; views into `token`
    Optional<SaslPlain> parse_sasl_plain(TArrayView<const U8> token);

    bool authenticate(TArrayView<const AuthCredential> credentials, String8 username, String8 password);
}
