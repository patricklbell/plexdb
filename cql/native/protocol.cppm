module;
#include <coroutine>

export module cql.native.protocol;

import plexdb.base;
import plexdb.os;
import plexdb.os.uring;
import plexdb.aio;
import plexdb.dynamic.containers;
import plexdb.btree;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.coroutine;
import plexdb.tcp;
import plexdb.pager;

import cql.crc;
import cql.parsers;
import cql.column_types;
import cql.engine;
import cql.engine.language.types;
import cql.engine.language.column_value;
import cql.engine.language.statements;
import cql.engine.language.evaluator;
import cql.engine.storage.io;
import cql.native.wire;
import cql.log;
import cql.lz4;

import xxhash;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

export namespace cql::native {
    // ========================================================================
    // protocol
    // ========================================================================
    constexpr U8  MIN_PROTOCOL_VERSION         = 3;
    constexpr U8  MAX_PROTOCOL_VERSION         = 5;
    constexpr U64 MAX_ENVELOPE_BODY_BYTE_COUNT = 256_u64 * 1024 * 1024;

    constexpr U64 V4_FRAME_HEADER_BYTE_COUNT = 9;

    constexpr U64 V5_MAX_PAYLOAD_BYTE_COUNT   = 131071u; // 17-bit max outer frame payload
    constexpr U64 V5_UNCOMP_HDR_BYTE_COUNT    = 3;
    constexpr U64 V5_COMP_HDR_BYTE_COUNT      = 5;
    constexpr U64 V5_HDR_CRC24_BYTE_COUNT     = 3;
    constexpr U64 V5_PAYLOAD_CRC32_BYTE_COUNT = 4;

    namespace op_codes {
        constexpr U8 ERROR          = 0x00;
        constexpr U8 STARTUP        = 0x01;
        constexpr U8 READY          = 0x02;
        constexpr U8 AUTHENTICATE   = 0x03;
        constexpr U8 OPTIONS        = 0x05;
        constexpr U8 SUPPORTED      = 0x06;
        constexpr U8 QUERY          = 0x07;
        constexpr U8 RESULT         = 0x08;
        constexpr U8 PREPARE        = 0x09;
        constexpr U8 EXECUTE        = 0x0A;
        constexpr U8 REGISTER       = 0x0B;
        constexpr U8 EVENT          = 0x0C;
        constexpr U8 BATCH          = 0x0D;
        constexpr U8 AUTH_CHALLENGE = 0x0E;
        constexpr U8 AUTH_RESPONSE  = 0x0F;
        constexpr U8 AUTH_SUCCESS   = 0x10;
    }

    namespace envelope_flags {
        constexpr U8 COMPRESSION    = 0x01;
        constexpr U8 TRACING        = 0x02;
        constexpr U8 CUSTOM_PAYLOAD = 0x04;
        constexpr U8 WARNING        = 0x08;
        constexpr U8 USE_BETA       = 0x10;
    }

    namespace error_codes {
        constexpr S32 SERVER_ERROR    = 0x0000;
        constexpr S32 PROTOCOL_ERROR  = 0x000A;
        constexpr S32 BAD_CREDENTIALS = 0x0100;
        constexpr S32 SYNTAX_ERROR    = 0x2000;
        constexpr S32 INVALID         = 0x2200;
        constexpr S32 CONFIG_ERROR    = 0x2300;
        constexpr S32 ALREADY_EXISTS  = 0x2400;
        constexpr S32 UNPREPARED      = 0x2500;
    }

    namespace event_types {
        constexpr U8 TOPOLOGY_CHANGE = 0x01;
        constexpr U8 STATUS_CHANGE   = 0x02;
        constexpr U8 SCHEMA_CHANGE   = 0x04;
    }

    constexpr String8 op_codes_to_str(const U8& op) {
        switch (op) {
            case op_codes::ERROR:
                return "ERROR";
            case op_codes::STARTUP:
                return "STARTUP";
            case op_codes::READY:
                return "READY";
            case op_codes::AUTHENTICATE:
                return "AUTHENTICATE";
            case op_codes::OPTIONS:
                return "OPTIONS";
            case op_codes::SUPPORTED:
                return "SUPPORTED";
            case op_codes::QUERY:
                return "QUERY";
            case op_codes::RESULT:
                return "RESULT";
            case op_codes::PREPARE:
                return "PREPARE";
            case op_codes::EXECUTE:
                return "EXECUTE";
            case op_codes::REGISTER:
                return "REGISTER";
            case op_codes::EVENT:
                return "EVENT";
            case op_codes::BATCH:
                return "BATCH";
            case op_codes::AUTH_CHALLENGE:
                return "AUTH_CHALLENGE";
            case op_codes::AUTH_RESPONSE:
                return "AUTH_RESPONSE";
            case op_codes::AUTH_SUCCESS:
                return "AUTH_SUCCESS";
        };
        return "UNKNOWN";
    }

    namespace result_codes {
        constexpr S32 VOID          = 0x0001;
        constexpr S32 ROWS          = 0x0002;
        constexpr S32 SET_KEYSPACE  = 0x0003;
        constexpr S32 PREPARED      = 0x0004;
        constexpr S32 SCHEMA_CHANGE = 0x0005;
    }

    namespace type_codes {
        constexpr U16 Custom    = 0x0000;
        constexpr U16 Ascii     = 0x0001;
        constexpr U16 Bigint    = 0x0002;
        constexpr U16 Blob      = 0x0003;
        constexpr U16 Boolean   = 0x0004;
        constexpr U16 Counter   = 0x0005;
        constexpr U16 Decimal   = 0x0006;
        constexpr U16 Double    = 0x0007;
        constexpr U16 Float     = 0x0008;
        constexpr U16 Int       = 0x0009;
        constexpr U16 Timestamp = 0x000B;
        constexpr U16 Uuid      = 0x000C;
        constexpr U16 Varchar   = 0x000D;
        constexpr U16 Varint    = 0x000E;
        constexpr U16 Timeuuid  = 0x000F;
        constexpr U16 Inet      = 0x0010;
        constexpr U16 Date      = 0x0011;
        constexpr U16 Time      = 0x0012;
        constexpr U16 Smallint  = 0x0013;
        constexpr U16 Tinyint   = 0x0014;
        constexpr U16 Duration  = 0x0015;
        constexpr U16 List      = 0x0020;
        constexpr U16 Map       = 0x0021;
        constexpr U16 Set       = 0x0022;
        constexpr U16 Udt       = 0x0030;
        constexpr U16 Tuple     = 0x0031;
    }

    constexpr U16 basic_type_to_type_code(type::Basic dtype) {
        switch (dtype) {
            case type::Basic::ascii:
                return type_codes::Ascii;
            case type::Basic::bigint:
                return type_codes::Bigint;
            case type::Basic::blob:
                return type_codes::Blob;
            case type::Basic::boolean:
                return type_codes::Boolean;
            case type::Basic::counter:
                return type_codes::Counter;
            case type::Basic::date:
                return type_codes::Date;
            case type::Basic::decimal:
                return type_codes::Decimal;
            case type::Basic::double_:
                return type_codes::Double;
            case type::Basic::duration:
                return type_codes::Duration;
            case type::Basic::float_:
                return type_codes::Float;
            case type::Basic::inet:
                return type_codes::Inet;
            case type::Basic::int_:
                return type_codes::Int;
            case type::Basic::smallint:
                return type_codes::Smallint;
            case type::Basic::text:
                return type_codes::Varchar;
            case type::Basic::time:
                return type_codes::Time;
            case type::Basic::timestamp:
                return type_codes::Timestamp;
            case type::Basic::tinyint:
                return type_codes::Tinyint;
            case type::Basic::uuid:
                return type_codes::Uuid;
            case type::Basic::varchar:
                return type_codes::Varchar;
            case type::Basic::varint:
                return type_codes::Varint;
            case type::Basic::timeuuid:
                return type_codes::Timeuuid;
            case type::Basic::hex:
                // @note hex is a literal kind only, never a column or bind type
                break;
            case type::Basic::COUNT:
                break;
        }

        assert_true(false, "invalid basic type for native protocol type code");
        return 0x0000;
    }

    namespace query_flags {
        constexpr U32 VALUES             = 0x0001;
        constexpr U32 SKIP_METADATA      = 0x0002;
        constexpr U32 PAGE_SIZE          = 0x0004;
        constexpr U32 PAGING_STATE       = 0x0008;
        constexpr U32 SERIAL_CONSISTENCY = 0x0010;
        constexpr U32 DEFAULT_TIMESTAMP  = 0x0020;
        constexpr U32 NAMES_FOR_VALUES   = 0x0040;
        constexpr U32 KEYSPACE           = 0x0080;
        constexpr U32 NOW_IN_SECONDS     = 0x0100;
    }
}
