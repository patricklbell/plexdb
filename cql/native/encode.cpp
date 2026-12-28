module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.native.encode;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.coroutine;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.language;
import cql.column_types.io;
import cql.engine;
import cql.prepared;
import cql.log;
import cql.native.protocol;
import cql.language.codec;

import cql.engine.execute.select;

using namespace cql::column_types;

namespace cql::native {
    void append_byte(Frame& f, U8 v) {
        push_back(f.body, v);
    }

    void append_bytes(Frame& f, const U8* data, U64 n) {
        U64 pos = f.body.length;
        resize(f.body, pos + n);
        if (n > 0) {
            os::memory_copy(f.body.ptr + pos, data, n);
        }
    }

    void append_be_u16(Frame& f, U16 v) {
        append_byte(f, U8(v >> 8));
        append_byte(f, U8(v));
    }

    void append_be_s32(Frame& f, S32 v) {
        append_byte(f, U8(U32(v) >> 24));
        append_byte(f, U8(U32(v) >> 16));
        append_byte(f, U8(U32(v) >> 8));
        append_byte(f, U8(U32(v)));
    }

    void append_cql_string(Frame& f, String8 s) {
        assert_true(s.length <= MAX_U16, "[string] longer than 65535 bytes");
        append_be_u16(f, U16(s.length));
        append_bytes(f, reinterpret_cast<const U8*>(s.data), s.length);
    }

    void append_cql_short_bytes(Frame& f, const U8* data, U16 n) {
        append_be_u16(f, n);
        append_bytes(f, data, n);
    }

    void append_string_list(Frame& f, const String8* items, U16 n) {
        append_be_u16(f, n);
        for (U16 i = 0; i < n; i++) {
            append_cql_string(f, items[i]);
        }
    }

    // Cassandra marshal class name, used for custom type options (v3 scalar types and vectors).
    static void append_marshal_class(AutoString8& out, const type::Type& t) {
        const String8 prefix = "org.apache.cassandra.db.marshal.";
        auto          hex    = [&out](String8 s) {
            constexpr char digits[] = "0123456789abcdef";
            for (U64 i = 0; i < s.length; i++) {
                push_back(out, digits[U8(s.data[i]) >> 4]);
                push_back(out, digits[U8(s.data[i]) & 0xF]);
            }
        };
        visit(t.value, [&](const auto& v) {
            using T = RemoveCVRef<decltype(v)>;
            append(out, prefix);
            if constexpr (SameAs<T, type::Basic>) {
                String8 name = "BytesType";
                switch (v) {
                    case type::Basic::ascii:
                        name = "AsciiType";
                        break;
                    case type::Basic::bigint:
                        name = "LongType";
                        break;
                    case type::Basic::blob:
                        name = "BytesType";
                        break;
                    case type::Basic::boolean:
                        name = "BooleanType";
                        break;
                    case type::Basic::counter:
                        name = "CounterColumnType";
                        break;
                    case type::Basic::date:
                        name = "SimpleDateType";
                        break;
                    case type::Basic::decimal:
                        name = "DecimalType";
                        break;
                    case type::Basic::double_:
                        name = "DoubleType";
                        break;
                    case type::Basic::duration:
                        name = "DurationType";
                        break;
                    case type::Basic::float_:
                        name = "FloatType";
                        break;
                    case type::Basic::inet:
                        name = "InetAddressType";
                        break;
                    case type::Basic::int_:
                        name = "Int32Type";
                        break;
                    case type::Basic::smallint:
                        name = "ShortType";
                        break;
                    case type::Basic::text:
                    case type::Basic::varchar:
                        name = "UTF8Type";
                        break;
                    case type::Basic::time:
                        name = "TimeType";
                        break;
                    case type::Basic::timestamp:
                        name = "TimestampType";
                        break;
                    case type::Basic::tinyint:
                        name = "ByteType";
                        break;
                    case type::Basic::uuid:
                        name = "UUIDType";
                        break;
                    case type::Basic::timeuuid:
                        name = "TimeUUIDType";
                        break;
                    case type::Basic::varint:
                        name = "IntegerType";
                        break;
                    case type::Basic::hex:
                    case type::Basic::COUNT:
                        assert_true(false, "invalid basic type for marshal class");
                        break;
                }
                append(out, name);
            } else if constexpr (SameAs<T, type::List>) {
                append(out, "ListType(");
                append_marshal_class(out, v.element);
                push_back(out, ')');
            } else if constexpr (SameAs<T, type::Set>) {
                append(out, "SetType(");
                append_marshal_class(out, v.key);
                push_back(out, ')');
            } else if constexpr (SameAs<T, type::Map>) {
                append(out, "MapType(");
                append_marshal_class(out, v.key);
                push_back(out, ',');
                append_marshal_class(out, v.value);
                push_back(out, ')');
            } else if constexpr (SameAs<T, type::Tuple>) {
                append(out, "TupleType(");
                for (U64 i = 0; i < v.elements.length; i++) {
                    if (i > 0) {
                        push_back(out, ',');
                    }
                    append_marshal_class(out, v.elements[i]);
                }
                push_back(out, ')');
            } else if constexpr (SameAs<T, type::UdtRef>) {
                append(out, "UserType(");
                append(out, v.udt->keyspace);
                push_back(out, ',');
                hex(v.udt->name);
                for (U64 i = 0; i < v.udt->field_names.length; i++) {
                    push_back(out, ',');
                    hex(v.udt->field_names[i]);
                    push_back(out, ':');
                    append_marshal_class(out, v.udt->field_types[i]);
                }
                push_back(out, ')');
            } else if constexpr (SameAs<T, type::Vector>) {
                append(out, "VectorType(");
                append_marshal_class(out, v.element);
                append(out, String8(fmt(",%llu)", (unsigned long long)v.count)));
            } else {
                static_assert(!SameAs<T, T>, "missing marshal class case");
            }
        });
    }

    static void append_custom_type(Frame& f, const type::Type& t) {
        AutoString8 cls{""};
        append_marshal_class(cls, t);
        append_be_u16(f, type_codes::Custom);
        append_cql_string(f, String8(cls));
    }

    void append_type_codes_option(Frame& f, const type::Type& cdtype) {
        const U8 version = f.conn->version;
        visit(cdtype.value, [&](const auto& v) {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, type::Basic>) {
                // @note date, time, smallint, tinyint and duration have native codes from v4
                const bool v4_only = v == type::Basic::date || v == type::Basic::time || v == type::Basic::smallint || v == type::Basic::tinyint || v == type::Basic::duration;
                if (version < 4 && v4_only) {
                    append_custom_type(f, cdtype);
                } else {
                    append_be_u16(f, basic_type_to_type_code(v));
                }
            } else if constexpr (SameAs<T, type::List>) {
                append_be_u16(f, type_codes::List);
                append_type_codes_option(f, v.element);
            } else if constexpr (SameAs<T, type::Set>) {
                append_be_u16(f, type_codes::Set);
                append_type_codes_option(f, v.key);
            } else if constexpr (SameAs<T, type::Map>) {
                append_be_u16(f, type_codes::Map);
                append_type_codes_option(f, v.key);
                append_type_codes_option(f, v.value);
            } else if constexpr (SameAs<T, type::Tuple>) {
                append_be_u16(f, type_codes::Tuple);
                append_be_u16(f, U16(v.elements.length));
                for (U64 i = 0; i < v.elements.length; i++) {
                    append_type_codes_option(f, v.elements[i]);
                }
            } else if constexpr (SameAs<T, type::UdtRef>) {
                append_be_u16(f, type_codes::Udt);
                append_cql_string(f, v.udt->keyspace);
                append_cql_string(f, v.udt->name);
                append_be_u16(f, U16(v.udt->field_names.length));
                for (U64 i = 0; i < v.udt->field_names.length; i++) {
                    append_cql_string(f, v.udt->field_names[i]);
                    append_type_codes_option(f, v.udt->field_types[i]);
                }
            } else if constexpr (SameAs<T, type::Vector>) {
                append_custom_type(f, cdtype);
            } else {
                static_assert(!SameAs<T, T>, "missing type option case");
            }
        });
    }

    static void patch_be_s32(Frame& f, U64 offset, S32 v) {
        f.body.ptr[offset + 0] = U8(U32(v) >> 24);
        f.body.ptr[offset + 1] = U8(U32(v) >> 16);
        f.body.ptr[offset + 2] = U8(U32(v) >> 8);
        f.body.ptr[offset + 3] = U8(U32(v));
    }

    // [bytes]: [int] n + n bytes, or [int] -1 for null
    void append_cql_value(Frame& f, const ColumnValue& value, const type::Type& cdtype) {
        codec::append_value(f.body, value, cdtype);
    }

    static S32 error_code(engine::FailureKind kind) {
        switch (kind) {
            case engine::FailureKind::ServerError:
                return error_codes::SERVER_ERROR;
            case engine::FailureKind::SyntaxError:
                return error_codes::SYNTAX_ERROR;
            case engine::FailureKind::Invalid:
                return error_codes::INVALID;
            case engine::FailureKind::ConfigError:
                return error_codes::CONFIG_ERROR;
            case engine::FailureKind::AlreadyExists:
                return error_codes::ALREADY_EXISTS;
            case engine::FailureKind::Unauthorized:
                return error_codes::UNAUTHORIZED;
            case engine::FailureKind::FunctionFailure:
                return error_codes::FUNCTION_FAILURE;
        }
        return error_codes::SERVER_ERROR;
    }

    void append_failure(Frame& f, const engine::Failure& failure) {
        append_be_s32(f, error_code(failure.kind));
        append_cql_string(f, failure.message.length > 0 ? String8(failure.message) : engine::to_str(failure.kind));
        // ALREADY_EXISTS carries the keyspace and the table, empty for a keyspace-level conflict.
        if (failure.kind == engine::FailureKind::AlreadyExists) {
            append_cql_string(f, String8(failure.keyspace));
            append_cql_string(f, String8(failure.table));
        }
        if (failure.kind == engine::FailureKind::FunctionFailure) {
            append_cql_string(f, String8(failure.keyspace));
            append_cql_string(f, String8(failure.function));
            append_be_u16(f, U16(failure.argument_types.length));
            for (const AutoString8& type : failure.argument_types) {
                append_cql_string(f, String8(type));
            }
        }
    }

    static void append_raw_error(Frame& f, S32 code, String8 message) {
        append_be_s32(f, code);
        append_cql_string(f, message);
    }

    // UNPREPARED (0x2500): [int code][string message][short bytes id]. Distinct from a generic
    // Invalid so the driver re-prepares the statement (keyed on the returned id) and retries.
    void append_unprepared_error(Frame& f, const U8* id, U16 id_len) {
        append_be_s32(f, error_codes::UNPREPARED);
        append_cql_string(f, "Prepared statement not found");
        append_cql_short_bytes(f, id, id_len);
    }

    void append_result_void(Frame& f) {
        append_be_s32(f, result_codes::VOID);
    }

    void append_result_set_keyspace(Frame& f, String8 keyspace) {
        append_be_s32(f, result_codes::SET_KEYSPACE);
        append_cql_string(f, keyspace);
    }

    void append_schema_change_body(Frame& f, const engine::SchemaChanged& change) {
        append_cql_string(f, engine::to_str(change.change));
        append_cql_string(f, engine::to_str(change.target));
        append_cql_string(f, String8(change.keyspace));
        if (change.target != engine::SchemaChangeTarget::Keyspace) {
            append_cql_string(f, String8(change.name));
        }
    }

    // ========================================================================
    // rows
    // ========================================================================
    static void append_id_bytes(Frame& f, U64 id) {
        U8 id_bytes[8];
        for (int i = 7; i >= 0; i--) {
            id_bytes[i] = U8(id);
            id >>= 8;
        }
        append_cql_short_bytes(f, id_bytes, 8);
    }

    // <global_table_spec><col_spec_i>...
    static void append_column_specs(Frame& f, String8 keyspace, String8 table, TArrayView<const engine::ResultColumn> columns) {
        append_cql_string(f, keyspace);
        append_cql_string(f, table);
        for (const auto& column : columns) {
            append_cql_string(f, String8(column.name));
            append_type_codes_option(f, column.type);
        }
    }

    static void begin_rows(void* context, const engine::ResultSpec& spec) {
        RowsFrame& rows = *static_cast<RowsFrame*>(context);
        Frame&     f    = *rows.frame;
        rows.columns    = spec.columns;

        U64  id      = engine::result_metadata_id(spec);
        bool changed = rows.client_metadata_id && *rows.client_metadata_id != id;
        bool omitted = rows.client_metadata_id && !changed && rows.skip_metadata;
        rows.flags   = omitted ? rows_flags::NO_METADATA : rows_flags::GLOBAL_TABLES_SPEC;
        if (changed) {
            rows.flags |= rows_flags::METADATA_CHANGED;
        }

        append_be_s32(f, result_codes::ROWS);
        rows.flags_pos = f.body.length;
        append_be_s32(f, rows.flags);
        append_be_s32(f, S32(spec.columns.length));
        if (changed) {
            append_id_bytes(f, id);
        }
        if (!omitted) {
            append_column_specs(f, spec.keyspace, spec.table, spec.columns);
        }
        rows.count_pos = f.body.length;
        append_be_s32(f, 0);
    }

    static void append_row(void* context, TArrayView<const ColumnValue> values) {
        RowsFrame& rows = *static_cast<RowsFrame*>(context);
        for (U64 i = 0; i < values.length; i++) {
            append_cql_value(*rows.frame, values[i], rows.columns[i].type);
        }
        rows.count++;
    }

    static void collect_warning(void* context, String8 message) {
        RowsFrame& rows = *static_cast<RowsFrame*>(context);
        push_back(rows.warnings, AutoString8(message));
        rows.frame->warnings = &rows.warnings;
    }

    engine::RowSink rows_sink(RowsFrame& rows) {
        return {.context = &rows, .begin = begin_rows, .row = append_row, .warn = collect_warning};
    }

    // inserts `bytes` into the body at `at`, moving what follows
    static void insert_body_bytes(Frame& f, U64 at, TArrayView<const U8> bytes) {
        U64 tail = f.body.length - at;
        resize(f.body, f.body.length + bytes.length);
        os::memory_move(f.body.ptr + at + bytes.length, f.body.ptr + at, tail);
        os::memory_copy(f.body.ptr + at, bytes.ptr, bytes.length);
    }

    void finish_rows(RowsFrame& rows, TArrayView<const U8> paging_state) {
        Frame& f = *rows.frame;
        patch_be_s32(f, rows.count_pos, rows.count);
        if (paging_state.length == 0) {
            return;
        }
        // <metadata> is <flags><columns_count>[<paging_state>]...; the count is already written
        rows.flags |= rows_flags::HAS_MORE_PAGES;
        patch_be_s32(f, rows.flags_pos, rows.flags);
        DynamicArray<U8> encoded;
        U32              n = U32(paging_state.length);
        push_back(encoded, U8(n >> 24));
        push_back(encoded, U8(n >> 16));
        push_back(encoded, U8(n >> 8));
        push_back(encoded, U8(n));
        for (U8 b : paging_state) {
            push_back(encoded, b);
        }
        U64 at = rows.flags_pos + 8;
        insert_body_bytes(f, at, {encoded.ptr, encoded.length});
        rows.count_pos += encoded.length;
    }

    void append_result_prepared(Frame& f, const prepared::PreparedStatement& statement) {
        const U8 version = f.conn->version;
        append_be_s32(f, result_codes::PREPARED);
        append_id_bytes(f, statement.id);

        if (version >= 5) {
            append_id_bytes(f, statement.result_metadata_id);
        }

        append_be_s32(f, rows_flags::GLOBAL_TABLES_SPEC);
        append_be_s32(f, S32(statement.bind_variables.length));
        if (version >= 4) {
            append_be_s32(f, S32(statement.pk_indices.length));
            for (U16 idx : statement.pk_indices) {
                append_be_u16(f, idx);
            }
        }

        append_cql_string(f, String8(statement.table_keyspace));
        append_cql_string(f, String8(statement.table));

        for (U64 i = 0; i < statement.bind_variables.length; i++) {
            append_cql_string(f, String8(statement.bind_variables[i].name));
            append_type_codes_option(f, statement.bind_variables[i].type);
        }

        if (statement.result) {
            const engine::ResultMetadata& result = *statement.result;
            append_be_s32(f, rows_flags::GLOBAL_TABLES_SPEC);
            append_be_s32(f, S32(result.columns.length));
            append_column_specs(f, String8(result.keyspace), String8(result.table), {result.columns.ptr, result.columns.length});
        } else {
            append_be_s32(f, rows_flags::NO_METADATA);
            append_be_s32(f, 0);
        }
    }

    coroutine::Task<> send_error(Connection& c, S16 stream, S32 code, String8 message) {
        Frame frame{.body = {}, .conn = &c, .op = op_codes::ERROR, .stream = stream};
        append_raw_error(frame, code, message);
        co_await send_frame(frame);
    }

    coroutine::Task<> send_failure(Connection& c, S16 stream, const engine::Failure& failure) {
        Frame frame{.body = {}, .conn = &c, .op = op_codes::ERROR, .stream = stream};
        append_failure(frame, failure);
        co_await send_frame(frame);
    }

    // Reports a Reader failure: framing problems as PROTOCOL_ERROR, bad values as INVALID.
    coroutine::Task<> send_reader_error(Connection& c, S16 stream, const Reader& r) {
        if (r.protocol_error.length) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, r.protocol_error);
        } else {
            co_await send_error(c, stream, error_codes::INVALID, r.invalid_error);
        }
    }
}
