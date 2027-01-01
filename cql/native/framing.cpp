module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.native.framing;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.coroutine;
import plexdb.tcp;

import cql.column_types;
import cql.crc;
import cql.log;
import cql.lz4;
import cql.native.decode;
import cql.native.protocol;

namespace cql::native {
    coroutine::Task<bool> try_append_tcp_read(const tcp::Request& req, DynamicArray<U8>& buf) {
        ZoneScopedNC("conn::recv_wait", 0x808080);
        co_return co_await tcp::receive(req, buf) == tcp::Error::None;
    }

    // ========================================================================
    // output
    // ========================================================================
    static coroutine::Task<> send_bytes(Connection& c, const U8* data, U64 len) {
        if (!c.write_failed && co_await tcp::send(*c.req, data, len) != tcp::Error::None) {
            c.write_failed = true;
        }
    }

    static void append_raw(DynamicArray<U8>& out, const U8* data, U64 len) {
        U64 old = out.length;
        resize(out, old + len);
        os::memory_copy(out.ptr + old, data, len);
    }

    static void append_short(DynamicArray<U8>& out, U16 v) {
        U8 bytes[2] = {U8(v >> 8), U8(v)};
        append_raw(out, bytes, 2);
    }

    // [string list]: a [short] count, then each [string] as a [short] length and its bytes
    static void append_warnings(DynamicArray<U8>& out, const DynamicArray<AutoString8>& warnings) {
        append_short(out, U16(min(warnings.length, U64(MAX_U16))));
        for (U64 i = 0; i < min(warnings.length, U64(MAX_U16)); i++) {
            U16 length = U16(min(warnings[i].length, U64(MAX_U16)));
            append_short(out, length);
            append_raw(out, reinterpret_cast<const U8*>(warnings[i].c_str), length);
        }
    }

    // v5 outer framing. A payload that fits one frame is sent self-contained; a larger
    // envelope is split into frames that are all marked not self-contained, as the spec
    // requires, so the receiver reassembles by the envelope's own length.
    // @note an envelope's frames go out in one send: a header sent on its own makes a read
    // boundary inside it likely, and some clients (python-driver 3.30.1) drop a partially
    // received header.
    static void encode_v5_outer_frames(const Connection& c, const U8* data, U64 data_len, DynamicArray<U8>& out) {
        const bool self_contained = data_len <= V5_MAX_PAYLOAD_BYTE_COUNT;
        U64        offset         = 0;
        do {
            U64 chunk = min(data_len - offset, V5_MAX_PAYLOAD_BYTE_COUNT);

            if (c.compressed) {
                S32              bound = lz4::compress_bound(S32(chunk));
                DynamicArray<U8> cbuf{};
                resize(cbuf, U64(bound));
                S32 comp_len = lz4::compress(data + offset, cbuf.ptr, S32(chunk), bound);
                // @note an uncompressed length of 0 marks the payload as sent uncompressed
                bool      use_raw     = comp_len <= 0 || U64(comp_len) >= chunk;
                const U8* payload     = use_raw ? data + offset : cbuf.ptr;
                U32       payload_len = use_raw ? U32(chunk) : U32(comp_len);
                U32       u           = use_raw ? 0u : U32(chunk);
                U8        bits[5]     = {
                    U8(payload_len),
                    U8(payload_len >> 8),
                    U8(U8(payload_len >> 16 & 0x01u) | U8((u & 0x7Fu) << 1)),
                    U8(u >> 7),
                    U8(U8(u >> 15 & 0x03u) | U8(U8(self_contained) << 2))
                };
                U32 hcrc                                                  = crc::crc24(bits, 5);
                U8  hdr[V5_COMP_HDR_BYTE_COUNT + V5_HDR_CRC24_BYTE_COUNT] = {
                    bits[0], bits[1], bits[2], bits[3], bits[4],
                    U8(hcrc), U8(hcrc >> 8), U8(hcrc >> 16)
                };
                U32 pcrc       = crc::crc32(payload, payload_len, crc::CRC32_CQL_V5_INIT);
                U8  trailer[4] = {U8(pcrc), U8(pcrc >> 8), U8(pcrc >> 16), U8(pcrc >> 24)};
                append_raw(out, hdr, sizeof(hdr));
                append_raw(out, payload, payload_len);
                append_raw(out, trailer, 4);
            } else {
                U32 pl      = U32(chunk);
                U8  bits[3] = {
                    U8(pl), U8(pl >> 8),
                    U8(U8(pl >> 16 & 0x01u) | U8(U8(self_contained) << 1))
                };
                U32 hcrc                                                    = crc::crc24(bits, 3);
                U8  hdr[V5_UNCOMP_HDR_BYTE_COUNT + V5_HDR_CRC24_BYTE_COUNT] = {
                    bits[0], bits[1], bits[2],
                    U8(hcrc), U8(hcrc >> 8), U8(hcrc >> 16)
                };
                U32 pcrc       = crc::crc32(data + offset, chunk, crc::CRC32_CQL_V5_INIT);
                U8  trailer[4] = {U8(pcrc), U8(pcrc >> 8), U8(pcrc >> 16), U8(pcrc >> 24)};
                append_raw(out, hdr, sizeof(hdr));
                append_raw(out, data + offset, chunk);
                append_raw(out, trailer, 4);
            }

            offset += chunk;
        } while (offset < data_len);
    }

    coroutine::Task<> send_frame(Frame& f) {
        ZoneScopedN("send_frame");
        Connection& c = *f.conn;

        // <tracing id><[string list] warnings>
        DynamicArray<U8> prefix_bytes{};
        if (f.tracing_id != nullptr) {
            append_raw(prefix_bytes, &f.tracing_id->value[0], column_types::UUID::length);
        }
        bool warned = f.warnings != nullptr && f.warnings->length > 0 && c.version >= 4;
        if (warned) {
            append_warnings(prefix_bytes, *f.warnings);
        }
        const U64 prefix = prefix_bytes.length;
        assert_true(f.body.length + prefix <= MAX_U32, "body length too large");
        U32 body_len = U32(f.body.length + prefix);
        U8  flags    = 0;
        if (f.tracing_id != nullptr) {
            flags |= envelope_flags::TRACING;
        }
        if (warned) {
            flags |= envelope_flags::WARNING;
        }
        // @note responses are never envelope-compressed on v3/v4 (the flag is per envelope and
        // clients honour it); v5 compresses at the outer-frame level.
        U8 header[V4_FRAME_HEADER_BYTE_COUNT] = {
            U8(0x80u | c.version), flags,
            U8(U16(f.stream) >> 8), U8(f.stream),
            f.op,
            U8(body_len >> 24), U8(body_len >> 16), U8(body_len >> 8), U8(body_len)
        };

        if (log::listening()) {
            log::native_info(fmt("TX frame: op=%02x(%s) stream=%d body_len=%u", f.op, (const char*)op_codes_to_str(f.op), (int)f.stream, body_len));
        }

        DynamicArray<U8> env{};
        resize(env, V4_FRAME_HEADER_BYTE_COUNT + body_len);
        os::memory_copy(env.ptr, header, V4_FRAME_HEADER_BYTE_COUNT);
        if (prefix > 0) {
            os::memory_copy(env.ptr + V4_FRAME_HEADER_BYTE_COUNT, prefix_bytes.ptr, prefix);
        }
        if (f.body.length > 0) {
            os::memory_copy(env.ptr + V4_FRAME_HEADER_BYTE_COUNT + prefix, f.body.ptr, f.body.length);
        }

        DynamicArray<U8> framed{};
        if (c.framed) {
            encode_v5_outer_frames(c, env.ptr, env.length, framed);
        }
        const DynamicArray<U8>& out = c.framed ? framed : env;

        if (!coroutine::try_lock(c.write_lock)) {
            ZoneScopedNC("conn::write_lock_wait", 0xC04040);
            coroutine::leave_locked(co_await coroutine::lock(c.write_lock));
        }
        coroutine::LockGuard guard{&c.write_lock};
        co_await send_bytes(c, out.ptr, out.length);

        f.body.length = 0;
    }

    // ========================================================================
    // connection loop
    // ========================================================================
    void consume_front(DynamicArray<U8>& buf, U64 n) {
        U64 rem = buf.length - n;
        if (rem > 0) {
            os::memory_move(buf.ptr, buf.ptr + n, rem);
        }
        resize(buf, rem);
    }

    coroutine::Task<bool> fill_to(Connection& c, DynamicArray<U8>& buf, U64 n) {
        while (buf.length < n) {
            if (!co_await try_append_tcp_read(*c.req, buf)) {
                co_return false;
            }
        }
        co_return true;
    }

    // Validates an envelope header's body length and returns the total envelope size, or 0.
    U64 envelope_size(const U8* header) {
        S32 body_len = read_be_s32(header + 5);
        if (body_len < 0 || U64(body_len) > MAX_ENVELOPE_BODY_BYTE_COUNT) {
            return 0;
        }
        return V4_FRAME_HEADER_BYTE_COUNT + U64(body_len);
    }

    // Reads one v5 outer frame and appends its (decompressed) payload to `payload`.
    coroutine::Task<bool> read_v5_frame(Connection& c, DynamicArray<U8>& buf, DynamicArray<U8>& payload, bool& self_contained) {
        const U64 hdr_len = c.compressed ? V5_COMP_HDR_BYTE_COUNT : V5_UNCOMP_HDR_BYTE_COUNT;
        if (!co_await fill_to(c, buf, hdr_len + V5_HDR_CRC24_BYTE_COUNT)) {
            co_return false;
        }
        U32 hdr_crc_computed = crc::crc24(buf.ptr, hdr_len);
        U32 hdr_crc_stored   = U32(buf[hdr_len]) | (U32(buf[hdr_len + 1]) << 8) | (U32(buf[hdr_len + 2]) << 16);
        if (hdr_crc_computed != hdr_crc_stored) {
            log::native_error("v5 frame header CRC24 mismatch, dropping connection");
            co_return false;
        }

        U32 payload_len = U32(buf[0]) | (U32(buf[1]) << 8) | ((U32(buf[2]) & 0x01u) << 16);
        U32 uncomp_len  = 0;
        if (c.compressed) {
            uncomp_len     = ((U32(buf[2]) >> 1) & 0x7Fu) | (U32(buf[3]) << 7) | ((U32(buf[4]) & 0x03u) << 15);
            self_contained = ((buf[4] >> 2) & 1u) != 0;
        } else {
            self_contained = ((buf[2] >> 1) & 1u) != 0;
        }
        consume_front(buf, hdr_len + V5_HDR_CRC24_BYTE_COUNT);

        if (!co_await fill_to(c, buf, payload_len + V5_PAYLOAD_CRC32_BYTE_COUNT)) {
            co_return false;
        }
        U32 payload_crc_computed = crc::crc32(buf.ptr, payload_len, crc::CRC32_CQL_V5_INIT);
        U32 payload_crc_stored   = U32(buf[payload_len]) | (U32(buf[payload_len + 1]) << 8) | (U32(buf[payload_len + 2]) << 16) | (U32(buf[payload_len + 3]) << 24);
        if (payload_crc_computed != payload_crc_stored) {
            log::native_error("v5 frame payload CRC32 mismatch, dropping connection");
            co_return false;
        }

        U64 old_len = payload.length;
        if (c.compressed && uncomp_len > 0) {
            if (payload.length + uncomp_len > MAX_ENVELOPE_BODY_BYTE_COUNT + V4_FRAME_HEADER_BYTE_COUNT) {
                co_return false;
            }
            resize(payload, old_len + uncomp_len);
            S32 got = lz4::decompress(buf.ptr, payload.ptr + old_len, S32(payload_len), S32(uncomp_len));
            if (got != S32(uncomp_len)) {
                log::native_error("v5 frame LZ4 decompression failed, dropping connection");
                co_return false;
            }
        } else {
            if (payload.length + payload_len > MAX_ENVELOPE_BODY_BYTE_COUNT + V4_FRAME_HEADER_BYTE_COUNT) {
                co_return false;
            }
            resize(payload, old_len + payload_len);
            os::memory_copy(payload.ptr + old_len, buf.ptr, payload_len);
        }
        consume_front(buf, payload_len + V5_PAYLOAD_CRC32_BYTE_COUNT);
        co_return true;
    }
}
