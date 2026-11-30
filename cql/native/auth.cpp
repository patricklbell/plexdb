module cql.native.auth;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.os;

namespace cql::native {
    Optional<String8> load_credentials(String8 path, DynamicArray<AuthCredential>& out) {
        if (!os::file_exists(path)) {
            return {"auth file does not exist"};
        }
        os::File         file{os::file_open(path, os::AccessFlags(os::READ))};
        U64              size = os::file_get_stats(file).byte_count;
        DynamicArray<U8> bytes{};
        resize(bytes, size);
        if (size > 0) {
            os::file_read(file, {.start = 0, .end = size}, bytes.ptr);
        }

        U64 found      = 0;
        U64 line_start = 0;
        for (U64 i = 0; i <= size; i++) {
            if (i < size && bytes[i] != '\n') {
                continue;
            }
            U64 line_end = i;
            if (line_end > line_start && bytes[line_end - 1] == '\r') {
                line_end--;
            }
            String8 line(reinterpret_cast<const char*>(bytes.ptr + line_start), line_end - line_start);
            line_start = i + 1;
            if (line.length == 0 || line.data[0] == '#') {
                continue;
            }
            Optional<U64> colon = find(line, ':');
            if (!colon || *colon == 0) {
                return {"auth file lines must be 'username:password'"};
            }
            push_back(out, AuthCredential{
                               .username = AutoString8(String8(line.data, *colon)),
                               .password = AutoString8(String8(line.data + *colon + 1, line.length - *colon - 1)),
                           });
            found++;
        }
        if (found == 0) {
            return {"auth file contains no credentials"};
        }
        return {};
    }

    Optional<SaslPlain> parse_sasl_plain(TArrayView<const U8> token) {
        String8 parts[3] = {};
        U64     part     = 0;
        U64     start    = 0;
        for (U64 i = 0; i <= token.length; i++) {
            if (i < token.length && token[i] != 0) {
                continue;
            }
            if (part >= 3) {
                return {};
            }
            parts[part++] = String8(reinterpret_cast<const char*>(token.ptr) + start, i - start);
            start         = i + 1;
        }
        if (part != 3) {
            return {};
        }
        return SaslPlain{.username = parts[1], .password = parts[2]};
    }

    static bool constant_time_equals(String8 a, String8 b) {
        U8  diff = U8(a.length != b.length);
        U64 n    = max(a.length, b.length);
        for (U64 i = 0; i < n; i++) {
            U8 x = i < a.length ? U8(a.data[i]) : 0;
            U8 y = i < b.length ? U8(b.data[i]) : 0;
            diff |= U8(x ^ y);
        }
        return diff == 0;
    }

    bool authenticate(TArrayView<const AuthCredential> credentials, String8 username, String8 password) {
        for (U64 i = 0; i < credentials.length; i++) {
            if (String8(credentials[i].username) == username) {
                return constant_time_equals(String8(credentials[i].password), password);
            }
        }
        return false;
    }
}
