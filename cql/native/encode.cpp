module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.native.encode;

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
import cql.native.protocol;
import cql.native.connection;
import cql.native.decode;
import cql.native.framing;

using namespace cql::column_types;

namespace cql::native {
    static void append_unsigned_vint(DynamicArray<U8>& out, U64 value) {
        U32 extra = 0;
        while (extra < 8 && value >= (U64(1) << (7 * (extra + 1)))) {
            extra++;
        }
        if (extra == 8) {
            push_back(out, U8(0xFF));
            for (int i = 7; i >= 0; i--) {
                push_back(out, U8(value >> (8 * i)));
            }
            return;
        }
        U8 prefix = U8(~(0xFFu >> extra));
        push_back(out, U8(prefix | U8(value >> (8 * extra))));
        for (int i = int(extra) - 1; i >= 0; i--) {
            push_back(out, U8(value >> (8 * i)));
        }
    }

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
            } else if constexpr (SameAs<T, type::UDT*>) {
                append(out, "UserType(");
                append(out, v->keyspace);
                push_back(out, ',');
                hex(v->name);
                for (U64 i = 0; i < v->field_names.length; i++) {
                    push_back(out, ',');
                    hex(v->field_names[i]);
                    push_back(out, ':');
                    append_marshal_class(out, v->field_types[i]);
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
            } else if constexpr (SameAs<T, type::UDT*>) {
                append_be_u16(f, type_codes::Udt);
                append_cql_string(f, v->keyspace);
                append_cql_string(f, v->name);
                append_be_u16(f, U16(v->field_names.length));
                for (U64 i = 0; i < v->field_names.length; i++) {
                    append_cql_string(f, v->field_names[i]);
                    append_type_codes_option(f, v->field_types[i]);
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

    static void append_cql_value_body(Frame& f, const ColumnValue& value, const type::Type& cdtype);

    // [bytes]: [int] n + n bytes, or [int] -1 for null. The length is back-patched once the
    // body is written so nested values need no separate sizing pass.
    void append_cql_value(Frame& f, const ColumnValue& value, const type::Type& cdtype) {
        if (type_matches_tag<Null>(value)) {
            append_be_s32(f, -1);
            return;
        }
        U64 length_offset = f.body.length;
        append_be_s32(f, 0);
        append_cql_value_body(f, value, cdtype);
        patch_be_s32(f, length_offset, S32(f.body.length - length_offset - 4));
    }

    static void append_cql_basic_body(Frame& f, const type::Basic& dtype, const auto& v) {
        auto sink = [&f](const U8* data, U64 n) {
            append_bytes(f, data, n);
        };
        native::wire::write_native_basic_body(io::to_writer(sink), dtype, v);
    }

    // Vector elements carry no [int] length: fixed-width bodies are concatenated and
    // variable-width bodies are prefixed with an unsigned vint length.
    static void append_cql_vector_element(Frame& f, const ColumnValue& value, const type::Type& element_type) {
        assert_true(!type_matches_tag<Null>(value), "vector elements cannot be null");
        const bool fixed = type_matches_tag<type::Basic>(element_type.value) && basic_fixed_width(get<type::Basic>(element_type.value)) > 0;
        if (fixed) {
            append_cql_value_body(f, value, element_type);
            return;
        }
        Frame tmp{.body = {}, .conn = f.conn, .op = f.op, .stream = f.stream};
        append_cql_value_body(tmp, value, element_type);
        DynamicArray<U8> len_prefix;
        append_unsigned_vint(len_prefix, tmp.body.length);
        append_bytes(f, len_prefix.ptr, len_prefix.length);
        append_bytes(f, tmp.body.ptr, tmp.body.length);
    }

    static void append_cql_value_body(Frame& f, const ColumnValue& value, const type::Type& cdtype) {
        visit(value, [&](const auto& v) {
            using T = Decay<decltype(v)>;

            if constexpr (SameAs<T, Null>) {
                assert_true(false, "null has no value body; append_cql_value writes it as a -1 length");
            } else if constexpr (IsInTypeList<T, ColumnValueBasicTypes>) {
                append_cql_basic_body(f, get<type::Basic>(cdtype.value), v);
            } else if constexpr (IsDynamicMap<T>) {
                // @note sets and maps are hash containers; Cassandra returns them in key order
                const auto& m = get<type::Map>(cdtype.value);
                append_be_s32(f, S32(length(v)));
                for (const auto* it : sorted_map_entries(v, m.key)) {
                    append_cql_value(f, it->first.value, m.key);
                    append_cql_value(f, it->second.value, m.value);
                }
            } else if constexpr (IsDynamicSet<T>) {
                const auto& key_type = get<type::Set>(cdtype.value).key;
                append_be_s32(f, S32(length(v)));
                for (const auto* e : sorted_set_elements(v, key_type)) {
                    append_cql_value(f, e->value, key_type);
                }
            } else if constexpr (IsDynamicArray<T>) {
                if (type_matches_tag<type::List>(cdtype.value)) {
                    const auto& element_type = get<type::List>(cdtype.value).element;
                    append_be_s32(f, S32(v.length));
                    for (const auto& e : v) {
                        append_cql_value(f, e.value, element_type);
                    }
                } else if (type_matches_tag<type::Vector>(cdtype.value)) {
                    const auto& element_type = get<type::Vector>(cdtype.value).element;
                    for (const auto& e : v) {
                        append_cql_vector_element(f, e.value, element_type);
                    }
                } else {
                    // Tuple / UDT: one [bytes] per field, no count. A UDT value may carry fewer
                    // fields than its type after ALTER TYPE ADD; trailing fields are then omitted.
                    const bool        is_tuple    = type_matches_tag<type::Tuple>(cdtype.value);
                    const type::Type* field_types = is_tuple ? get<type::Tuple>(cdtype.value).elements.ptr : get<type::UDT*>(cdtype.value)->field_types.ptr;
                    for (U64 i = 0; i < v.length; i++) {
                        append_cql_value(f, v[i].value, field_types[i]);
                    }
                }
            } else {
                static_assert(!SameAs<T, T>, "missing implementation for column value type");
            }
        });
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
    static void begin_rows(void* context, const engine::ResultSpec& spec) {
        RowsFrame& rows = *static_cast<RowsFrame*>(context);
        Frame&     f    = *rows.frame;
        rows.columns    = spec.columns;

        append_be_s32(f, result_codes::ROWS);
        append_be_s32(f, 0x0001); // Global_tables_spec flag
        append_be_s32(f, S32(spec.columns.length));
        append_cql_string(f, spec.keyspace);
        append_cql_string(f, spec.table);
        for (const auto& column : spec.columns) {
            append_cql_string(f, String8(column.name));
            append_type_codes_option(f, column.type);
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

    engine::RowSink rows_sink(RowsFrame& rows) {
        return {.context = &rows, .begin = begin_rows, .row = append_row};
    }

    void finish_rows(RowsFrame& rows) {
        patch_be_s32(*rows.frame, rows.count_pos, rows.count);
    }

    static void append_id_bytes(Frame& f, U64 id) {
        U8 id_bytes[8];
        for (int i = 7; i >= 0; i--) {
            id_bytes[i] = U8(id);
            id >>= 8;
        }
        append_cql_short_bytes(f, id_bytes, 8);
    }

    void append_result_prepared(Frame& f, U64 id, const prepared::PreparedStatement& statement) {
        const U8 version = f.conn->version;
        append_be_s32(f, result_codes::PREPARED);
        append_id_bytes(f, id);

        if (version >= 5) {
            // result_metadata_id: only the table identity, since result metadata is never
            // sent with the PREPARED response (No_metadata below).
            XXHash64 h(0xCA550DA7_u64);
            h.add(statement.table_keyspace.c_str, statement.table_keyspace.length);
            h.add(statement.table.c_str, statement.table.length);
            append_id_bytes(f, h.hash());
        }

        append_be_s32(f, 0x0001); // Global_tables_spec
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

        append_be_s32(f, 0x0004); // result metadata: No_metadata
        append_be_s32(f, 0);
    }

    coroutine::Task<> send_error(ConnectionState& c, S16 stream, S32 code, String8 message) {
        Frame frame{.body = {}, .conn = &c, .op = op_codes::ERROR, .stream = stream};
        append_raw_error(frame, code, message);
        co_await send_frame(frame);
    }

    coroutine::Task<> send_failure(ConnectionState& c, S16 stream, const engine::Failure& failure) {
        Frame frame{.body = {}, .conn = &c, .op = op_codes::ERROR, .stream = stream};
        append_failure(frame, failure);
        co_await send_frame(frame);
    }

    // Reports a Reader failure: framing problems as PROTOCOL_ERROR, bad values as INVALID.
    coroutine::Task<> send_reader_error(ConnectionState& c, S16 stream, const Reader& r) {
        if (r.protocol_error.length) {
            co_await send_error(c, stream, error_codes::PROTOCOL_ERROR, r.protocol_error);
        } else {
            co_await send_error(c, stream, error_codes::INVALID, r.invalid_error);
        }
    }
}
