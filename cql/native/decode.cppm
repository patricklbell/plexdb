module;
#include <coroutine>

export module cql.native.decode;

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
import cql.engine.types;
import cql.engine.column_value;
import cql.engine.statements;
import cql.engine.evaluator;
import cql.engine.io;
import cql.native.wire;
import cql.log;
import cql.lz4;

import xxhash;
export import cql.native.protocol;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

export namespace cql::native {
    // ========================================================================
    // input
    //   @note every read is bounds checked. Malformed framing sets
    //   `protocol_error`, an ill-formed value sets `invalid_error`; after either,
    //   reads return zero values and never touch memory past `end`.
    // ========================================================================
    struct Reader {
        const U8*   p;
        const U8*   end;
        String8     protocol_error = "";
        String8     invalid_error  = "";
        AutoString8 error_storage  = {}; // @note backs a formatted invalid_error
    };

    bool reader_ok(const Reader& r);
    void reader_fail_protocol(Reader& r, String8 message);
    void reader_fail_invalid(Reader& r, String8 message);
    bool reader_need(Reader& r, U64 n);

    U8                   read_u8(Reader& r);
    U16                  read_u16(Reader& r);
    S32                  read_s32(Reader& r);
    S64                  read_s64(Reader& r);
    String8              read_string(Reader& r);
    String8              read_long_string(Reader& r);
    TArrayView<const U8> read_short_bytes(Reader& r);
    // [bytes]: returns the length (-1 null, -2 unset) and sets out_data when non-negative.
    S32 read_bytes(Reader& r, const U8*& out_data);

    void skip_bytes_map(Reader& r);

    // [value] decoded as a bind Term of the given type. v3 has no UNSET values.
    Term read_value_as_term(Reader& r, const type::Type& dtype, U8 version);

    // byte width of a fixed-width type's value, or -1 when its length varies
    S32 basic_fixed_width(type::Basic b);

    U16 read_be_u16(const U8* p);
    S16 read_be_s16(const U8* p);
    S32 read_be_s32(const U8* p);
    S64 read_be_s64(const U8* p);

    struct QueryParameters {
        U16                consistency   = 0;
        U32                flags         = 0;
        DynamicArray<Term> values        = {};
        bool               skip_metadata = false;
        S32                page_size     = -1;
        bool               has_paging    = false;
        Optional<S64>      timestamp     = {};
        Optional<String8>  keyspace      = {};
    };

    struct RawValue {
        String8   name; // empty for positional values
        const U8* at;   // start of the [value]'s [int] length prefix
    };

    struct RawQueryParameters {
        QueryParameters        params;
        DynamicArray<RawValue> raw_values;
        bool                   has_values = false;
        bool                   named      = false;
    };

    // advances past one [value]
    void               skip_value(Reader& r);
    // <query_parameters> with the bound values left undecoded
    RawQueryParameters read_raw_query_parameters(Reader& r, U8 version);
    // decodes raw bound values against `specs`, failing `err` on a mismatch
    DynamicArray<Term> decode_bound_values(Reader& err, const RawQueryParameters& raw, const DynamicArray<engine::BindVariableSpec>& specs, U8 version);

    // Reads <query_parameters> and checks the bound values against `bind_specs`.
    QueryParameters read_query_parameters(Reader& r, const DynamicArray<engine::BindVariableSpec>& bind_specs, U8 version);
}
