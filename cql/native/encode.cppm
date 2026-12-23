module;
#include <coroutine>

export module cql.native.encode;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.coroutine;

import cql.column_types;
import cql.language;
import cql.engine;
import cql.prepared;
import cql.native.connection;
import cql.native.decode;
import cql.native.framing;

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
    void append_failure(Frame& f, const engine::Failure& failure);
    void append_unprepared_error(Frame& f, const U8* id, U16 id_len);
    void append_result_void(Frame& f);
    void append_result_set_keyspace(Frame& f, String8 keyspace);
    void append_schema_change_body(Frame& f, const engine::SchemaChanged& change);

    // A ROWS result written into `frame` as a SELECT delivers it; `finish_rows` fills in the row
    // count and the paging state.
    struct RowsFrame {
        Frame*                                 frame     = nullptr;
        TArrayView<const engine::ResultColumn> columns   = {nullptr, 0};
        U64                                    flags_pos = 0;
        U64                                    count_pos = 0;
        S32                                    count     = 0;
        S32                                    flags     = 0;
        // v5 EXECUTE: the result metadata id the client holds. The metadata is sent with
        // METADATA_CHANGED when it differs, and omitted on request when it does not.
        Optional<U64> client_metadata_id = {};
        bool          skip_metadata      = false;
        // what the request warned the client of; the response frame points at them
        DynamicArray<AutoString8> warnings = {};
    };

    engine::RowSink rows_sink(RowsFrame& rows);
    // `paging_state` is empty after the last page
    void finish_rows(RowsFrame& rows, TArrayView<const U8> paging_state);

    void append_string_list(Frame& f, const String8* items, U16 n);
    void append_result_prepared(Frame& f, U64 id, const prepared::PreparedStatement& statement);

    coroutine::Task<> send_error(Connection& c, S16 stream, S32 code, String8 message);
    coroutine::Task<> send_failure(Connection& c, S16 stream, const engine::Failure& failure);
    // a Reader failure: framing problems as PROTOCOL_ERROR, bad values as INVALID
    coroutine::Task<> send_reader_error(Connection& c, S16 stream, const Reader& r);
}
