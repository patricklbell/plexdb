#include <catch2/catch_test_macros.hpp>

import plexdb.base.types;
import cql.crc;

using namespace plexdb;

TEST_CASE("crc32 matches known test vectors", "[cql.crc]") {
    using namespace cql::crc;

    U8 test[] = "123456789";
    CHECK(crc32(test, 9) == 0xCBF43926);

    U8 empty[] = "";
    CHECK(crc32(empty, 0) == 0x00000000);
}

TEST_CASE("crc32 CQL v5 initial value matches seed bytes", "[cql.crc]") {
    using namespace cql::crc;

    U8  seed[]   = {0xfa, 0x2d, 0x55, 0xca};
    U32 seed_crc = crc32(seed, 4);
    CHECK(seed_crc == 0x44777ED3u);
    CHECK(CRC32_CQL_V5_INIT == (seed_crc ^ 0xFFFFFFFFu));

    // crc32(seed + data) == crc32(data, CQL_V5_INIT): chaining property
    U8 data[]          = "123456789";
    U8 seed_and_data[] = {0xfa, 0x2d, 0x55, 0xca, '1', '2', '3', '4', '5', '6', '7', '8', '9'};
    CHECK(crc32(data, 9, CRC32_CQL_V5_INIT) == crc32(seed_and_data, 13));

    // Wire regression: confirmed payload from cql_py_example => stored CRC 0x1F5FF572
    U8 wire_payload[] = {
        0x05, 0x00, 0x00, 0x02, 0x0b, 0x00, 0x00, 0x00,
        0x31, 0x00, 0x03, 0x00, 0x0f, 0x54, 0x4f, 0x50,
        0x4f, 0x4c, 0x4f, 0x47, 0x59, 0x5f, 0x43, 0x48,
        0x41, 0x4e, 0x47, 0x45, 0x00, 0x0d, 0x53, 0x54,
        0x41, 0x54, 0x55, 0x53, 0x5f, 0x43, 0x48, 0x41,
        0x4e, 0x47, 0x45, 0x00, 0x0d, 0x53, 0x43, 0x48,
        0x45, 0x4d, 0x41, 0x5f, 0x43, 0x48, 0x41, 0x4e,
        0x47, 0x45
    };
    CHECK(crc32(wire_payload, 58, CRC32_CQL_V5_INIT) == 0x1F5FF572u);
}

// the definition, one bit at a time
static U32 crc32_by_bits(const U8* data, U64 len, U32 init) {
    U32 c = init;
    for (U64 i = 0; i < len; i++) {
        c ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            c = (c >> 1) ^ ((c & 1u) * 0xEDB88320u);
        }
    }
    return c ^ 0xFFFFFFFFu;
}

TEST_CASE("crc32 matches its definition at every length and alignment", "[cql.crc]") {
    using namespace cql::crc;

    U8 data[96];
    for (U64 i = 0; i < sizeof(data); i++) {
        data[i] = U8(i * 151 + 7);
    }
    for (U64 from = 0; from < 16; from++) {
        for (U64 len = 0; from + len <= sizeof(data); len++) {
            CAPTURE(from, len);
            REQUIRE(crc32(data + from, len, CRC32_CQL_V5_INIT) == crc32_by_bits(data + from, len, CRC32_CQL_V5_INIT));
        }
    }
}
