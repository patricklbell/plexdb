module;
#include <coroutine>

export module cql.native.encode;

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
export import cql.native.connection;
export import cql.native.decode;
export import cql.native.framing;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

export namespace cql::native {

    void append_byte(Frame& f, U8 v);
    void append_bytes(Frame& f, const U8* data, U64 n);
    void append_be_u16(Frame& f, U16 v);
    void append_be_s32(Frame& f, S32 v);

    void append_cql_string(Frame& f, String8 s);
    void append_cql_short_bytes(Frame& f, const U8* data, U16 n);
    void append_cql_value(Frame& f, const ColumnValue& value, const type::Type& cdtype);

    void append_type_codes_option(Frame& f, const type::Type& cdtype);
    void append_error_body(Frame& f, engine::ExecutionStatus status, String8 message, String8 keyspace = "", String8 table = "");
    void append_unprepared_error(Frame& f, const U8* id, U16 id_len);
    void append_result_void(Frame& f);
    void append_result_set_keyspace(Frame& f, String8 keyspace);
    void append_schema_change_body(Frame& f, const engine::SchemaChanged& change);

    // A ROWS result written into `frame` as a SELECT delivers it; `finish_rows` fills in the row count.
    struct RowsFrame {
        Frame*                                 frame     = nullptr;
        TArrayView<const engine::ResultColumn> columns   = {nullptr, 0};
        U64                                    count_pos = 0;
        S32                                    count     = 0;
    };

    engine::RowSink rows_sink(RowsFrame& rows);
    void            finish_rows(RowsFrame& rows);

    void append_string_list(Frame& f, const String8* items, U16 n);
    void append_result_prepared(Frame& f, U64 id, const engine::PreparedEntry& entry);

    coroutine::Task<> send_error(ConnectionState& c, S16 stream, S32 code, String8 message);
    coroutine::Task<> send_status_error(ConnectionState& c, S16 stream, engine::ExecutionStatus status, String8 message);
    // a Reader failure: framing problems as PROTOCOL_ERROR, bad values as INVALID
    coroutine::Task<> send_reader_error(ConnectionState& c, S16 stream, const Reader& r);
}
