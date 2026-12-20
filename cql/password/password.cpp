module cql.password;

import plexdb.base;
import plexdb.os;

namespace cql::password {
    constexpr U64  BLOCK_BYTE_COUNT = 64;
    constexpr U64  SALT_BYTE_COUNT  = 16;
    constexpr U32  ITERATIONS       = 4096;
    constexpr char PREFIX[]         = "pbkdf2_sha256$";

    static constexpr U32 ROUND_CONSTANTS[64] = {
        0x428a2f98,
        0x71374491,
        0xb5c0fbcf,
        0xe9b5dba5,
        0x3956c25b,
        0x59f111f1,
        0x923f82a4,
        0xab1c5ed5,
        0xd807aa98,
        0x12835b01,
        0x243185be,
        0x550c7dc3,
        0x72be5d74,
        0x80deb1fe,
        0x9bdc06a7,
        0xc19bf174,
        0xe49b69c1,
        0xefbe4786,
        0x0fc19dc6,
        0x240ca1cc,
        0x2de92c6f,
        0x4a7484aa,
        0x5cb0a9dc,
        0x76f988da,
        0x983e5152,
        0xa831c66d,
        0xb00327c8,
        0xbf597fc7,
        0xc6e00bf3,
        0xd5a79147,
        0x06ca6351,
        0x14292967,
        0x27b70a85,
        0x2e1b2138,
        0x4d2c6dfc,
        0x53380d13,
        0x650a7354,
        0x766a0abb,
        0x81c2c92e,
        0x92722c85,
        0xa2bfe8a1,
        0xa81a664b,
        0xc24b8b70,
        0xc76c51a3,
        0xd192e819,
        0xd6990624,
        0xf40e3585,
        0x106aa070,
        0x19a4c116,
        0x1e376c08,
        0x2748774c,
        0x34b0bcb5,
        0x391c0cb3,
        0x4ed8aa4a,
        0x5b9cca4f,
        0x682e6ff3,
        0x748f82ee,
        0x78a5636f,
        0x84c87814,
        0x8cc70208,
        0x90befffa,
        0xa4506ceb,
        0xbef9a3f7,
        0xc67178f2,
    };

    static U32 rotate_right(U32 x, U32 n) {
        return (x >> n) | (x << (32 - n));
    }

    struct Sha256 {
        U32 state[8]                = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        U8  block[BLOCK_BYTE_COUNT] = {};
        U64 buffered                = 0;
        U64 total                   = 0;
    };

    static void compress(Sha256& h, const U8* block) {
        U32 w[64];
        for (U32 i = 0; i < 16; i++) {
            w[i] = U32(block[4 * i]) << 24 | U32(block[4 * i + 1]) << 16 | U32(block[4 * i + 2]) << 8 | U32(block[4 * i + 3]);
        }
        for (U32 i = 16; i < 64; i++) {
            U32 s0 = rotate_right(w[i - 15], 7) ^ rotate_right(w[i - 15], 18) ^ (w[i - 15] >> 3);
            U32 s1 = rotate_right(w[i - 2], 17) ^ rotate_right(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i]   = w[i - 16] + s0 + w[i - 7] + s1;
        }
        U32 v[8];
        for (U32 i = 0; i < 8; i++) {
            v[i] = h.state[i];
        }
        for (U32 i = 0; i < 64; i++) {
            U32 s1    = rotate_right(v[4], 6) ^ rotate_right(v[4], 11) ^ rotate_right(v[4], 25);
            U32 ch    = (v[4] & v[5]) ^ (~v[4] & v[6]);
            U32 t1    = v[7] + s1 + ch + ROUND_CONSTANTS[i] + w[i];
            U32 s0    = rotate_right(v[0], 2) ^ rotate_right(v[0], 13) ^ rotate_right(v[0], 22);
            U32 major = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
            U32 t2    = s0 + major;
            v[7]      = v[6];
            v[6]      = v[5];
            v[5]      = v[4];
            v[4]      = v[3] + t1;
            v[3]      = v[2];
            v[2]      = v[1];
            v[1]      = v[0];
            v[0]      = t1 + t2;
        }
        for (U32 i = 0; i < 8; i++) {
            h.state[i] += v[i];
        }
    }

    static void update(Sha256& h, const U8* data, U64 length) {
        h.total += length;
        while (length > 0) {
            U64 take = min(length, BLOCK_BYTE_COUNT - h.buffered);
            os::memory_copy(h.block + h.buffered, data, take);
            h.buffered += take;
            data += take;
            length -= take;
            if (h.buffered == BLOCK_BYTE_COUNT) {
                compress(h, h.block);
                h.buffered = 0;
            }
        }
    }

    static void finish(Sha256& h, U8 (&out)[SHA256_BYTE_COUNT]) {
        U64 bits      = h.total * 8;
        U8  pad[72]   = {0x80};
        U64 pad_count = (h.buffered < 56 ? 56 : 120) - h.buffered;
        for (U32 i = 0; i < 8; i++) {
            pad[pad_count + i] = U8(bits >> (56 - 8 * i));
        }
        update(h, pad, pad_count + 8);
        for (U32 i = 0; i < 8; i++) {
            out[4 * i]     = U8(h.state[i] >> 24);
            out[4 * i + 1] = U8(h.state[i] >> 16);
            out[4 * i + 2] = U8(h.state[i] >> 8);
            out[4 * i + 3] = U8(h.state[i]);
        }
    }

    void sha256(const U8* data, U64 length, U8 (&out)[SHA256_BYTE_COUNT]) {
        Sha256 h;
        update(h, data, length);
        finish(h, out);
    }

    // The inner and outer states of HMAC-SHA256 (RFC 2104) under `key`, each having absorbed its
    // padded key.
    struct Hmac {
        Sha256 inner;
        Sha256 outer;
    };

    static Hmac hmac_keyed(String8 key) {
        U8 block[BLOCK_BYTE_COUNT] = {};
        if (key.length > BLOCK_BYTE_COUNT) {
            U8 digest[SHA256_BYTE_COUNT];
            sha256(reinterpret_cast<const U8*>(key.data), key.length, digest);
            os::memory_copy(block, digest, SHA256_BYTE_COUNT);
        } else if (key.length > 0) {
            os::memory_copy(block, key.data, key.length);
        }
        U8 inner_pad[BLOCK_BYTE_COUNT];
        U8 outer_pad[BLOCK_BYTE_COUNT];
        for (U64 i = 0; i < BLOCK_BYTE_COUNT; i++) {
            inner_pad[i] = U8(block[i] ^ 0x36);
            outer_pad[i] = U8(block[i] ^ 0x5c);
        }
        Hmac hmac;
        update(hmac.inner, inner_pad, BLOCK_BYTE_COUNT);
        update(hmac.outer, outer_pad, BLOCK_BYTE_COUNT);
        return hmac;
    }

    static void hmac(const Hmac& keyed, const U8* data, U64 length, U8 (&out)[SHA256_BYTE_COUNT]) {
        Sha256 inner = keyed.inner;
        update(inner, data, length);
        U8 inner_digest[SHA256_BYTE_COUNT];
        finish(inner, inner_digest);
        Sha256 outer = keyed.outer;
        update(outer, inner_digest, SHA256_BYTE_COUNT);
        finish(outer, out);
    }

    // One block of PBKDF2 output, which is the whole of a key as long as the digest.
    static void pbkdf2(String8 password, const U8* salt, U64 salt_length, U32 iterations, U8 (&out)[SHA256_BYTE_COUNT]) {
        Hmac keyed = hmac_keyed(password);
        U8   first[SALT_BYTE_COUNT + 4];
        U64  first_length = min(salt_length, SALT_BYTE_COUNT);
        os::memory_copy(first, salt, first_length);
        const U8 block_index[4] = {0, 0, 0, 1};
        os::memory_copy(first + first_length, block_index, 4);
        U8 u[SHA256_BYTE_COUNT];
        hmac(keyed, first, first_length + 4, u);
        os::memory_copy(out, u, SHA256_BYTE_COUNT);
        for (U32 i = 1; i < iterations; i++) {
            hmac(keyed, u, SHA256_BYTE_COUNT, u);
            for (U64 j = 0; j < SHA256_BYTE_COUNT; j++) {
                out[j] ^= u[j];
            }
        }
    }

    static void append_hex(AutoString8& out, const U8* bytes, U64 length) {
        for (U64 i = 0; i < length; i++) {
            out += String8(fmt("%02x", bytes[i]));
        }
    }

    static bool read_hex(String8 text, U8* out, U64 length) {
        if (text.length != length * 2) {
            return false;
        }
        auto nibble = [](char c) -> S32 {
            return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                                                         : -1;
        };
        for (U64 i = 0; i < length; i++) {
            S32 hi = nibble(text.data[2 * i]);
            S32 lo = nibble(text.data[2 * i + 1]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            out[i] = U8(hi << 4 | lo);
        }
        return true;
    }

    struct Parsed {
        U32 iterations = 0;
        U8  salt[SALT_BYTE_COUNT];
        U8  digest[SHA256_BYTE_COUNT];
    };

    static Optional<Parsed> parse(String8 stored) {
        String8 prefix(PREFIX, sizeof(PREFIX) - 1);
        if (stored.length < prefix.length || String8(stored.data, prefix.length) != prefix) {
            return {};
        }
        String8 rest(stored.data + prefix.length, stored.length - prefix.length);
        Parsed  parsed;
        U64     i = 0;
        for (; i < rest.length && rest.data[i] >= '0' && rest.data[i] <= '9' && i < 9; i++) {
            parsed.iterations = parsed.iterations * 10 + U32(rest.data[i] - '0');
        }
        if (i == 0 || parsed.iterations == 0 || i + 1 + SALT_BYTE_COUNT * 2 + 1 + SHA256_BYTE_COUNT * 2 != rest.length) {
            return {};
        }
        U64 salt_at   = i + 1;
        U64 digest_at = salt_at + SALT_BYTE_COUNT * 2 + 1;
        if (rest.data[i] != '$' || rest.data[digest_at - 1] != '$') {
            return {};
        }
        if (!read_hex(String8(rest.data + salt_at, SALT_BYTE_COUNT * 2), parsed.salt, SALT_BYTE_COUNT) || !read_hex(String8(rest.data + digest_at, SHA256_BYTE_COUNT * 2), parsed.digest, SHA256_BYTE_COUNT)) {
            return {};
        }
        return parsed;
    }

    AutoString8 hash(String8 password) {
        U8 salt[SALT_BYTE_COUNT];
        os::random_bytes(salt, SALT_BYTE_COUNT);
        U8 digest[SHA256_BYTE_COUNT];
        pbkdf2(password, salt, SALT_BYTE_COUNT, ITERATIONS, digest);
        AutoString8 out = AutoString8(PREFIX) + String8(fmt("%u$", ITERATIONS));
        append_hex(out, salt, SALT_BYTE_COUNT);
        out += String8("$");
        append_hex(out, digest, SHA256_BYTE_COUNT);
        return out;
    }

    bool verify(String8 password, String8 stored) {
        Optional<Parsed> parsed = parse(stored);
        if (!parsed) {
            return false;
        }
        U8 digest[SHA256_BYTE_COUNT];
        pbkdf2(password, parsed->salt, SALT_BYTE_COUNT, parsed->iterations, digest);
        U8 diff = 0;
        for (U64 i = 0; i < SHA256_BYTE_COUNT; i++) {
            diff |= U8(digest[i] ^ parsed->digest[i]);
        }
        return diff == 0;
    }

    bool is_hash(String8 stored) {
        return parse(stored).has_value();
    }
}
