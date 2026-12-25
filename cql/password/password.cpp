module;
#include <sodium.h>

module cql.password;

namespace cql::password {
    constexpr U64 OPERATIONS   = crypto_pwhash_OPSLIMIT_INTERACTIVE;
    constexpr U64 MEMORY_BYTES = crypto_pwhash_MEMLIMIT_INTERACTIVE;

    static void initialize() {
        assert_true_always(sodium_init() >= 0, "libsodium could not be initialized");
    }

    AutoString8 hash(String8 password) {
        initialize();
        char out[crypto_pwhash_STRBYTES];
        assert_true_always(crypto_pwhash_str(out, password.data, password.length, OPERATIONS, MEMORY_BYTES) == 0, "no memory to hash a password");
        return AutoString8(static_cast<const char*>(out));
    }

    bool verify(String8 password, String8 stored) {
        initialize();
        return crypto_pwhash_str_verify(AutoString8(stored).c_str, password.data, password.length) == 0;
    }

    void verify_nothing(String8 password) {
        static const AutoString8 unmatched = hash("");
        verify(password, unmatched);
    }

    bool is_hash(String8 stored) {
        initialize();
        return crypto_pwhash_str_needs_rehash(AutoString8(stored).c_str, OPERATIONS, MEMORY_BYTES) == 0;
    }
}
