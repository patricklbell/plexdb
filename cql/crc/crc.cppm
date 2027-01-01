export module cql.crc;

import plexdb.base;
import plexdb.os;

using namespace plexdb;

namespace cql::crc {
    // Non-reflected MSB-first CRC-24 lookup table
    consteval auto make_crc24_table() {
        struct Table {
            U32 data[256]{};
        };
        Table t;
        for (int i = 0; i < 256; i++) {
            U32 c = U32(i) << 16;
            for (int j = 0; j < 8; j++) {
                c <<= 1;
                if (c & 0x1000000u) {
                    c ^= 0x1974F0Bu;
                }
            }
            t.data[i] = c & 0xFFFFFFu;
        }
        return t;
    }

    constexpr U64 CRC32_SLICES = 8;

    // Reflected LSB-first CRC-32/ISO-HDLC lookup tables: data[n][b] is the CRC of the byte b followed
    // by n zero bytes
    consteval auto make_crc32_tables() {
        struct Tables {
            U32 data[CRC32_SLICES][256]{};
        };
        Tables t;
        for (int i = 0; i < 256; i++) {
            U32 c = U32(i);
            for (int j = 0; j < 8; j++) {
                if (c & 1u) {
                    c = (c >> 1) ^ 0xEDB88320u;
                } else {
                    c >>= 1;
                }
            }
            t.data[0][i] = c;
        }
        for (U64 n = 1; n < CRC32_SLICES; n++) {
            for (int i = 0; i < 256; i++) {
                U32 c        = t.data[n - 1][i];
                t.data[n][i] = (c >> 8) ^ t.data[0][c & 0xFFu];
            }
        }
        return t;
    }

    inline constexpr auto CRC24_TABLE  = make_crc24_table();
    inline constexpr auto CRC32_TABLES = make_crc32_tables();

    // CRC-24/LTE (poly 0x1974F0B, init 0x875060)
    export inline U32 crc24(const U8* data, U64 len, U32 init = 0x875060u) {
        U32 c = init;
        for (U64 i = 0; i < len; i++) {
            c = CRC24_TABLE.data[((c >> 16) ^ U32(data[i])) & 0xFFu] ^ ((c << 8) & 0xFFFFFFu);
        }
        return c;
    }

    // CRC-32/ISO-HDLC (reflected poly 0xEDB88320)
    // init is the internal running state (not the final result); default is standard CRC-32/ISO-HDLC.
    export inline U32 crc32(const U8* data, U64 len, U32 init = 0xFFFFFFFFu) {
        static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "the slices are loaded as little-endian words");
        const auto& t = CRC32_TABLES.data;
        U32         c = init;
        // @profile slicing-by-8: a lookup per byte, as byte by byte, but none waits for another
        for (; len >= CRC32_SLICES; data += CRC32_SLICES, len -= CRC32_SLICES) {
            U32 a = os::memory_cast<U32>(data) ^ c;
            U32 b = os::memory_cast<U32>(data + sizeof(U32));
            c     = t[7][a & 0xFFu] ^ t[6][(a >> 8) & 0xFFu] ^ t[5][(a >> 16) & 0xFFu] ^ t[4][a >> 24]
              ^ t[3][b & 0xFFu] ^ t[2][(b >> 8) & 0xFFu] ^ t[1][(b >> 16) & 0xFFu] ^ t[0][b >> 24];
        }
        for (; len > 0; data++, len--) {
            c = t[0][(c ^ U32(*data)) & 0xFFu] ^ (c >> 8);
        }
        return c ^ 0xFFFFFFFFu;
    }

    // CQL v5 payload CRC32 seed
    export inline constexpr U32 CRC32_CQL_V5_INIT = 0xBB88812Cu;
}
