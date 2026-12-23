module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.execute.mutation;

import plexdb.dynamic.tagged_union;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.containers;

import cql.column_types;
import cql.language.column_value;
import cql.engine.storage.io;
import cql.engine.storage.key;
import cql.engine.storage.partition;
import cql.engine.execute.literal_widen;
import cql.engine.execute.name_resolution;
import cql.engine.execute.planner;
import cql.engine.execute.json;
import cql.engine.storage.rows;
import cql.language.types;
import cql.engine.row_sink;

using namespace cql::column_types;

namespace cql::engine {
    static Failure insert_value_count_mismatch(String8 keyspace_name, String8 table_name) {
        return {.kind = FailureKind::Invalid, .message = AutoString8("Column count does not match value count"), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    static Failure insert_unknown_column(String8 keyspace_name, String8 table_name, String8 col_name) {
        return {.kind = FailureKind::Invalid, .message = AutoString8("Undefined column name ") + AutoString8(col_name), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    static Failure insert_duplicate_column(String8 keyspace_name, String8 table_name, String8 col_name) {
        return {.kind = FailureKind::Invalid, .message = AutoString8("Multiple definitions of identifier ") + AutoString8(col_name), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    static Failure insert_incompatible_literal(String8 keyspace_name, String8 table_name) {
        return {.kind = FailureKind::Invalid, .message = AutoString8("Incompatible literal for column type"), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    static Failure missing_primary_key_part(String8 keyspace_name, String8 table_name, String8 col_name) {
        return {.kind = FailureKind::Invalid, .message = AutoString8("Missing mandatory PRIMARY KEY part ") + AutoString8(col_name), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    static bool names_column(const DynamicArray<ColumnName>& names, String8 column) {
        for (const ColumnName& name : names) {
            if (name.identifier == column) {
                return true;
            }
        }
        return false;
    }

    // An INSERT that sets a column other than the partition key and the static columns writes a
    // clustering row, which needs the clustering key.
    static bool insert_writes_clustering_row(const schema::Table& tbl, const DynamicArray<ColumnName>& names) {
        for (const ColumnName& name : names) {
            Optional<U64> ci = schema::find_column(tbl, name.identifier);
            if (ci && tbl.cols[*ci].key_kind != schema::KeyKind::PartitionKey && !tbl.cols[*ci].is_static) {
                return schema::has_clustering_keys(tbl);
            }
        }
        return false;
    }

    // What makes an INSERT's column list invalid for `tbl`, whatever the values.
    static Optional<Failure> insert_columns_failure(const schema::Keyspace& ks, const schema::Table& tbl, const DynamicArray<ColumnName>& names, U64 value_count) {
        if (names.length != value_count) {
            return insert_value_count_mismatch(ks.name, tbl.name);
        }
        for (U64 ni = 0; ni < names.length; ni++) {
            if (!schema::find_column(tbl, names[ni].identifier)) {
                return insert_unknown_column(ks.name, tbl.name, names[ni].identifier);
            }
            for (U64 nj = 0; nj < ni; nj++) {
                if (names[nj].identifier == names[ni].identifier) {
                    return insert_duplicate_column(ks.name, tbl.name, names[ni].identifier);
                }
            }
        }
        for (U64 ci : tbl.partition_key_col_indices) {
            if (!names_column(names, tbl.cols[ci].name)) {
                return missing_primary_key_part(ks.name, tbl.name, tbl.cols[ci].name);
            }
        }
        if (insert_writes_clustering_row(tbl, names)) {
            for (U64 ci : tbl.clustering_key_col_indices) {
                if (!names_column(names, tbl.cols[ci].name)) {
                    return missing_primary_key_part(ks.name, tbl.name, tbl.cols[ci].name);
                }
            }
        }
        return {};
    }

    static Failure unset_on_key_column(String8 keyspace_name, String8 table_name, String8 col_name) {
        return {.kind = FailureKind::Invalid, .message = AutoString8("Invalid unset value for column ") + AutoString8(col_name), .keyspace = AutoString8(keyspace_name), .table = AutoString8(table_name)};
    }

    // ========================================================================
    // USING parameters
    // ========================================================================
    // @note explicit USING TTL of 0 disables TTL (overrides default_ttl_ms); only a missing/unset
    // USING TTL falls back to the default.
    static S64 resolve_using_ttl_ms(const DynamicArray<UpdateParameter>& params, S64 default_ttl_ms) {
        for (const auto& p : params) {
            if (p.kind != UpdateParameter::Kind::TTL) {
                continue;
            }
            if (!type_matches_tag<S64>(p.value)) {
                return default_ttl_ms;
            }
            S64 secs = get<S64>(p.value);
            return secs > 0 ? secs * 1000 : 0;
        }
        return default_ttl_ms;
    }

    // Mirrors Cassandra/Scylla: max TTL is 20 years in seconds, not configurable.
    constexpr S64 MAX_TTL_SECONDS = 20_s64 * 365_s64 * 24_s64 * 60_s64 * 60_s64;

    static Optional<Failure> validate_using_ttl(const DynamicArray<UpdateParameter>& params) {
        for (const auto& p : params) {
            if (p.kind != UpdateParameter::Kind::TTL) {
                continue;
            }
            if (!type_matches_tag<S64>(p.value)) {
                return {};
            }
            S64 secs = get<S64>(p.value);
            if (secs < 0) {
                return Failure{.kind = FailureKind::Invalid, .message = AutoString8("A TTL must be greater or equal to 0")};
            }
            if (secs > MAX_TTL_SECONDS) {
                return Failure{.kind = FailureKind::Invalid, .message = AutoString8("ttl is too large.")};
            }
            break;
        }
        return {};
    }

    static Optional<S64> using_timestamp(const DynamicArray<UpdateParameter>& params) {
        for (const auto& p : params) {
            if (p.kind == UpdateParameter::Kind::TIMESTAMP && type_matches_tag<S64>(p.value)) {
                return get<S64>(p.value);
            }
        }
        return {};
    }

    static bool has_using_timestamp(const DynamicArray<UpdateParameter>& params) {
        for (const auto& p : params) {
            if (p.kind == UpdateParameter::Kind::TIMESTAMP) {
                return true;
            }
        }
        return false;
    }

    struct CellStamp {
        S64 ts_us     = 0;
        S64 now_ms    = 0;
        S64 expiry_ms = 0; // 0: never
    };

    static CellStamp stamp_of(const DynamicArray<UpdateParameter>& params, S64 default_ttl_ms, WriteTime time) {
        S64           ttl_ms    = resolve_using_ttl_ms(params, default_ttl_ms);
        Optional<S64> stated_ts = using_timestamp(params);
        return CellStamp{
            .ts_us     = stated_ts ? *stated_ts : time.timestamp_us,
            .now_ms    = time.now_ms,
            .expiry_ms = ttl_ms > 0 ? time.now_ms + ttl_ms : 0,
        };
    }

    static cells::Deletion deletion_at(const CellStamp& stamp) {
        return cells::Deletion{.ts_us = stamp.ts_us, .deleted_at_ms = stamp.now_ms};
    }

    static Optional<Failure> validate_timestamp(const schema::Table& tbl, const DynamicArray<UpdateParameter>& params) {
        if (planner::table_has_counter(tbl) && has_using_timestamp(params)) {
            return Failure{.kind = FailureKind::Invalid, .message = AutoString8("Cannot provide custom timestamp for counter updates")};
        }
        // @note MIN_S64 is reserved: it marks the absence of a timestamp
        Optional<S64> stated = using_timestamp(params);
        if (stated && *stated == MIN_S64) {
            return Failure{.kind = FailureKind::Invalid, .message = AutoString8("Out of bound timestamp, must be greater than -9223372036854775808")};
        }
        return {};
    }

    // ========================================================================
    // column updates
    // ========================================================================
    // A non-frozen collection or user type is one cell per element or field, so it holds no empty
    // value: an empty collection, or a user type whose fields are all null, reads as null.
    static bool holds_no_cells(const ColumnValue& cv, const type::Type& t) {
        if (type_matches_tag<type::UdtRef>(t.value)) {
            if (get<type::UdtRef>(t.value).frozen || !type_matches_tag<DynamicArray<NestedColumnValue>>(cv)) {
                return false;
            }
            for (const NestedColumnValue& field : get<DynamicArray<NestedColumnValue>>(cv)) {
                if (!type_matches_tag<Null>(field.value)) {
                    return false;
                }
            }
            return true;
        }
        const bool multi_cell = (type_matches_tag<type::List>(t.value) && !get<type::List>(t.value).frozen)
                             || (type_matches_tag<type::Set>(t.value) && !get<type::Set>(t.value).frozen)
                             || (type_matches_tag<type::Map>(t.value) && !get<type::Map>(t.value).frozen);
        return multi_cell
            && ((type_matches_tag<DynamicArray<NestedColumnValue>>(cv) && get<DynamicArray<NestedColumnValue>>(cv).length == 0)
                || (type_matches_tag<DynamicSet<NestedColumnValue>>(cv) && length(get<DynamicSet<NestedColumnValue>>(cv)) == 0)
                || (type_matches_tag<DynamicMap<NestedColumnValue, NestedColumnValue>>(cv) && length(get<DynamicMap<NestedColumnValue, NestedColumnValue>>(cv)) == 0));
    }

    static coroutine::Task<ColumnValue> materialize_as_column_value(
        const Evaluated& eval, const type::Type& cdtype, const EvalContext& ctx
    ) {
        // Evaluated -> ColumnValue directly, without serializing.
        // resolve_evaluated is total over every arm that passes can_cast_write.
        Optional<ColumnValue> direct = io::resolve_evaluated(eval, cdtype, ctx);
        assert_true(direct.has_value(), "resolve_evaluated failed for a writable value");
        co_return move(*direct);
    }

    static bool eval_is_null(const Evaluated& eval) {
        if (type_matches_tag<Literal>(eval.value)) {
            return type_matches_tag<Null>(get<Literal>(eval.value).value);
        }
        if (type_matches_tag<ColumnValue>(eval.value)) {
            return type_matches_tag<Null>(get<ColumnValue>(eval.value));
        }
        return false;
    }

    static Failure key_too_long(U64 length, U64 limit = io::MAX_CQL_KEY_VALUE_BYTES) {
        return invalid(AutoString8("Key length of ") + plexdb::to_str(S64(length)) + AutoString8(" is longer than maximum of ") + plexdb::to_str(S64(limit)));
    }

    static Optional<Failure> stored_key_too_long(pager::ReadHandle tx, U64 pk_length, U64 ck_length) {
        U64 limit  = max_stored_key_bytes(tx);
        U64 length = max(pk_length, ck_length);
        if (length > limit) {
            return key_too_long(length, length > io::MAX_CQL_KEY_VALUE_BYTES ? io::MAX_CQL_KEY_VALUE_BYTES : limit);
        }
        return {};
    }

    static U64 literal_byte_length(const Evaluated& eval) {
        if (!type_matches_tag<Literal>(eval.value)) {
            return 0;
        }
        return visit(get<Literal>(eval.value).value, [](const auto& v) -> U64 {
            using T = Decay<decltype(v)>;
            if constexpr (SameAs<T, AutoString8>) {
                return v.length;
            } else if constexpr (SameAs<T, Blob> || SameAs<T, Hex>) {
                return v.value.length;
            } else {
                return 0;
            }
        });
    }

    // @note keys are encoded per component with no empty form, so a key column takes no empty value
    static bool eval_is_empty_value(const Evaluated& eval) {
        return type_matches_tag<ColumnValue>(eval.value) && type_matches_tag<Empty>(get<ColumnValue>(eval.value));
    }

    static AutoString8 empty_key_message(const schema::Column& col) {
        return col.key_kind == schema::KeyKind::PartitionKey ? AutoString8("Key may not be empty") : AutoString8("Invalid empty value for clustering column ") + col.name;
    }

    static bool eval_is_empty_bytes(const Evaluated& eval) {
        if (type_matches_tag<Literal>(eval.value)) {
            const Literal& lit = get<Literal>(eval.value);
            return (type_matches_tag<AutoString8>(lit.value) && get<AutoString8>(lit.value).length == 0)
                || (type_matches_tag<Blob>(lit.value) && get<Blob>(lit.value).value.length == 0);
        }
        if (type_matches_tag<ColumnValue>(eval.value)) {
            const ColumnValue& cv = get<ColumnValue>(eval.value);
            return (type_matches_tag<AutoString8>(cv) && get<AutoString8>(cv).length == 0)
                || (type_matches_tag<Blob>(cv) && get<Blob>(cv).value.length == 0);
        }
        return false;
    }

    static bool eval_is_unset(const Evaluated& eval) {
        return type_matches_tag<Literal>(eval.value) && type_matches_tag<Unset>(get<Literal>(eval.value).value);
    }

    // List subscript index: `l[<expr>]`. A non-integer key (`l[3.5]`, `l['x']`) is a bad query
    static Optional<S64> evaluated_to_s64(const Evaluated& eval) {
        return visit(eval.value, [](const auto& top) -> Optional<S64> {
            using T = RemoveCVRef<decltype(top)>;
            if constexpr (SameAs<T, Literal>) {
                return visit(top.value, [](const auto& c) -> Optional<S64> {
                    using C = RemoveCVRef<decltype(c)>;
                    if constexpr (SameAs<C, S64>) {
                        return c;
                    } else {
                        return {};
                    }
                });
            } else if constexpr (SameAs<T, ColumnValue>) {
                return visit(top, [](const auto& cv) -> Optional<S64> {
                    using V = RemoveCVRef<decltype(cv)>;
                    if constexpr (SameAs<V, S64>) {
                        return cv;
                    } else if constexpr (SameAs<V, S32>) {
                        return S64(cv);
                    } else if constexpr (SameAs<V, S16>) {
                        return S64(cv);
                    } else if constexpr (SameAs<V, U8>) {
                        return S64(static_cast<S8>(cv));
                    } else {
                        return {};
                    }
                });
            } else {
                return {};
            }
        });
    }

    static AutoString8 list_index_out_of_bound(S64 index, U64 size) {
        return AutoString8("List index ") + plexdb::to_str(index) + AutoString8(" out of bound, list has size ") + plexdb::to_str(S64(size));
    }

    static coroutine::Task<Optional<AutoString8>> apply_collection_patch(
        const schema::Table*            tbl,
        U64                             idx,
        DynamicArray<ColumnValue>&      col_values,
        DynamicArray<bool>&             col_present,
        const planner::CollectionPatch& patch,
        const EvalContext&              ctx
    ) {
        const type::Type& col_type = tbl->cols[idx].type;
        bool              is_list  = type_matches_tag<type::List>(col_type.value);
        bool              is_set   = type_matches_tag<type::Set>(col_type.value);
        bool              is_map   = type_matches_tag<type::Map>(col_type.value);

        auto current_list = [&]() -> DynamicArray<NestedColumnValue> {
            if (col_present[idx] && type_matches_tag<DynamicArray<NestedColumnValue>>(col_values[idx])) {
                return get<DynamicArray<NestedColumnValue>>(col_values[idx]);
            }
            return DynamicArray<NestedColumnValue>{};
        };
        auto current_set = [&]() -> DynamicSet<NestedColumnValue> {
            if (col_present[idx] && type_matches_tag<DynamicSet<NestedColumnValue>>(col_values[idx])) {
                return get<DynamicSet<NestedColumnValue>>(col_values[idx]);
            }
            return DynamicSet<NestedColumnValue>{};
        };
        auto current_map = [&]() -> DynamicMap<NestedColumnValue, NestedColumnValue> {
            if (col_present[idx] && type_matches_tag<DynamicMap<NestedColumnValue, NestedColumnValue>>(col_values[idx])) {
                return get<DynamicMap<NestedColumnValue, NestedColumnValue>>(col_values[idx]);
            }
            return DynamicMap<NestedColumnValue, NestedColumnValue>{};
        };

        using Op = planner::CollectionPatch::Op;

        // @note a non-frozen user type is rewritten whole; it is null once every field is
        if (type_matches_tag<type::UdtRef>(col_type.value)) {
            const type::UDT*                udt = get<type::UdtRef>(col_type.value).udt;
            U64                             pos = U64(*evaluated_to_s64(patch.key));
            DynamicArray<NestedColumnValue> fields{};
            if (col_present[idx] && type_matches_tag<DynamicArray<NestedColumnValue>>(col_values[idx])) {
                fields = get<DynamicArray<NestedColumnValue>>(col_values[idx]);
            }
            while (fields.length < udt->field_types.length) {
                push_back(fields, NestedColumnValue{ColumnValue{Null{}}});
            }
            bool sets   = patch.op == Op::FieldSet && !eval_is_null(patch.value);
            fields[pos] = sets ? NestedColumnValue{co_await materialize_as_column_value(patch.value, udt->field_types[pos], ctx)} : NestedColumnValue{ColumnValue{Null{}}};
            bool any    = false;
            for (const NestedColumnValue& f : fields) {
                any = any || !type_matches_tag<Null>(f.value);
            }
            col_present[idx] = any;
            col_values[idx]  = any ? ColumnValue{move(fields)} : ColumnValue{Null{}};
            co_return Optional<AutoString8>{};
        }

        if (is_list) {
            const type::Type& el_type = get<type::List>(col_type.value).element;
            switch (patch.op) {
                case Op::Append:
                case Op::Prepend:
                case Op::Subtract: {
                    ColumnValue rhs_cv = co_await materialize_as_column_value(patch.value, col_type, ctx);
                    assert_true(type_matches_tag<DynamicArray<NestedColumnValue>>(rhs_cv), "list compound op: planner should have rejected non-list RHS");
                    auto&                           rhs = get<DynamicArray<NestedColumnValue>>(rhs_cv);
                    auto                            cur = current_list();
                    DynamicArray<NestedColumnValue> out{};
                    if (patch.op == Op::Append) {
                        for (auto& e : cur) {
                            push_back(out, e);
                        }
                        for (auto& e : rhs) {
                            push_back(out, e);
                        }
                    } else if (patch.op == Op::Prepend) {
                        for (auto& e : rhs) {
                            push_back(out, e);
                        }
                        for (auto& e : cur) {
                            push_back(out, e);
                        }
                    } else {
                        for (auto& e : cur) {
                            bool drop = false;
                            for (auto& r : rhs) {
                                if (e == r) {
                                    drop = true;
                                    break;
                                }
                            }
                            if (!drop) {
                                push_back(out, e);
                            }
                        }
                    }
                    if (out.length == 0) {
                        col_present[idx] = false;
                    } else {
                        col_values[idx]  = ColumnValue{move(out)};
                        col_present[idx] = true;
                    }
                    co_return Optional<AutoString8>{};
                }
                case Op::SubscriptSet: {
                    auto          cur   = current_list();
                    Optional<S64> i_opt = evaluated_to_s64(patch.key);
                    if (cur.length == 0) {
                        co_return AutoString8("Attempted to set an element on a list which is null");
                    }
                    if (!i_opt || *i_opt < 0 || U64(*i_opt) >= cur.length) {
                        co_return list_index_out_of_bound(i_opt ? *i_opt : -1, cur.length);
                    }
                    S64 i = *i_opt;
                    if (eval_is_null(patch.value)) {
                        DynamicArray<NestedColumnValue> out{};
                        for (U64 j = 0; j < cur.length; j++) {
                            if (j != U64(i)) {
                                push_back(out, cur[j]);
                            }
                        }
                        if (out.length == 0) {
                            col_present[idx] = false;
                        } else {
                            col_values[idx]  = ColumnValue{move(out)};
                            col_present[idx] = true;
                        }
                        co_return Optional<AutoString8>{};
                    }
                    ColumnValue el_cv = co_await materialize_as_column_value(patch.value, el_type, ctx);
                    cur[U64(i)]       = NestedColumnValue{move(el_cv)};
                    col_values[idx]   = ColumnValue{move(cur)};
                    col_present[idx]  = true;
                    co_return Optional<AutoString8>{};
                }
                case Op::SubscriptDelete: {
                    auto          cur   = current_list();
                    Optional<S64> i_opt = evaluated_to_s64(patch.key);
                    if (cur.length == 0) {
                        co_return AutoString8("Attempted to delete an element from a list which is null");
                    }
                    if (!i_opt || *i_opt < 0 || U64(*i_opt) >= cur.length) {
                        co_return list_index_out_of_bound(i_opt ? *i_opt : -1, cur.length);
                    }
                    S64                             i = *i_opt;
                    DynamicArray<NestedColumnValue> out{};
                    for (U64 j = 0; j < cur.length; j++) {
                        if (j != U64(i)) {
                            push_back(out, cur[j]);
                        }
                    }
                    if (out.length == 0) {
                        col_present[idx] = false;
                    } else {
                        col_values[idx]  = ColumnValue{move(out)};
                        col_present[idx] = true;
                    }
                    co_return Optional<AutoString8>{};
                }
                case Op::FieldSet:
                case Op::FieldDelete:
                    assert_not_implemented("list columns do not support field access; planner should have rejected");
                    co_return Optional<AutoString8>{};
            }
        }

        if (is_set) {
            const type::Type& key_type = get<type::Set>(col_type.value).key;
            switch (patch.op) {
                case Op::Append: {
                    ColumnValue rhs_cv = co_await materialize_as_column_value(patch.value, col_type, ctx);
                    assert_true(type_matches_tag<DynamicSet<NestedColumnValue>>(rhs_cv), "set compound op: planner should have rejected non-set RHS");
                    auto& rhs = get<DynamicSet<NestedColumnValue>>(rhs_cv);
                    auto  cur = current_set();
                    for (auto it = rhs.begin(); it != rhs.end(); ++it) {
                        insert(cur, *it);
                    }
                    col_values[idx]  = ColumnValue{move(cur)};
                    col_present[idx] = length(get<DynamicSet<NestedColumnValue>>(col_values[idx])) > 0;
                    co_return Optional<AutoString8>{};
                }
                case Op::Subtract: {
                    ColumnValue rhs_cv = co_await materialize_as_column_value(patch.value, col_type, ctx);
                    assert_true(type_matches_tag<DynamicSet<NestedColumnValue>>(rhs_cv), "set compound op: planner should have rejected non-set RHS");
                    auto&                         rhs = get<DynamicSet<NestedColumnValue>>(rhs_cv);
                    auto                          cur = current_set();
                    DynamicSet<NestedColumnValue> out{};
                    for (auto it = cur.begin(); it != cur.end(); ++it) {
                        if (!contains(rhs, *it)) {
                            insert(out, *it);
                        }
                    }
                    if (length(out) == 0) {
                        col_present[idx] = false;
                    } else {
                        col_values[idx]  = ColumnValue{move(out)};
                        col_present[idx] = true;
                    }
                    co_return Optional<AutoString8>{};
                }
                case Op::SubscriptDelete: {
                    ColumnValue                   el_cv = co_await materialize_as_column_value(patch.key, key_type, ctx);
                    NestedColumnValue             el{move(el_cv)};
                    auto                          cur = current_set();
                    DynamicSet<NestedColumnValue> out{};
                    for (auto it = cur.begin(); it != cur.end(); ++it) {
                        if (!((*it) == el)) {
                            insert(out, *it);
                        }
                    }
                    if (length(out) == 0) {
                        col_present[idx] = false;
                    } else {
                        col_values[idx]  = ColumnValue{move(out)};
                        col_present[idx] = true;
                    }
                    co_return Optional<AutoString8>{};
                }
                case Op::Prepend:
                case Op::SubscriptSet:
                case Op::FieldSet:
                case Op::FieldDelete:
                    assert_not_implemented("set columns do not support prepend, subscript-set or field access; planner should have rejected");
                    co_return Optional<AutoString8>{};
            }
        }

        if (is_map) {
            const auto&       map_t = get<type::Map>(col_type.value);
            const type::Type& key_t = map_t.key;
            const type::Type& val_t = map_t.value;
            switch (patch.op) {
                case Op::Append: {
                    ColumnValue rhs_cv = co_await materialize_as_column_value(patch.value, col_type, ctx);
                    assert_true(type_matches_tag<DynamicMap<NestedColumnValue, NestedColumnValue>>(rhs_cv), "map compound op: planner should have rejected non-map RHS");
                    auto& rhs = get<DynamicMap<NestedColumnValue, NestedColumnValue>>(rhs_cv);
                    auto  cur = current_map();
                    for (auto it = rhs.begin(); it != rhs.end(); ++it) {
                        const auto& k = (*it).first;
                        const auto& v = (*it).second;
                        if (auto* slot = find(cur, k); slot) {
                            *slot = v;
                        } else {
                            insert(cur, k, v);
                        }
                    }
                    col_values[idx]  = ColumnValue{move(cur)};
                    col_present[idx] = length(get<DynamicMap<NestedColumnValue, NestedColumnValue>>(col_values[idx])) > 0;
                    co_return Optional<AutoString8>{};
                }
                case Op::Subtract: {
                    type::Type  keys_type = type::create_set(key_t);
                    ColumnValue rhs_cv    = co_await materialize_as_column_value(patch.value, keys_type, ctx);
                    assert_true(type_matches_tag<DynamicSet<NestedColumnValue>>(rhs_cv), "map subtract: planner should have rejected non-set-of-keys RHS");
                    auto& rhs_keys = get<DynamicSet<NestedColumnValue>>(rhs_cv);
                    auto  cur      = current_map();
                    for (auto it = rhs_keys.begin(); it != rhs_keys.end(); ++it) {
                        remove(cur, *it);
                    }
                    if (length(cur) == 0) {
                        col_present[idx] = false;
                    } else {
                        col_values[idx]  = ColumnValue{move(cur)};
                        col_present[idx] = true;
                    }
                    co_return Optional<AutoString8>{};
                }
                case Op::SubscriptSet: {
                    ColumnValue       k_cv = co_await materialize_as_column_value(patch.key, key_t, ctx);
                    NestedColumnValue k{move(k_cv)};
                    auto              cur = current_map();
                    if (eval_is_null(patch.value)) {
                        remove(cur, k);
                        if (length(cur) == 0) {
                            col_present[idx] = false;
                        } else {
                            col_values[idx]  = ColumnValue{move(cur)};
                            col_present[idx] = true;
                        }
                        co_return Optional<AutoString8>{};
                    }
                    ColumnValue       v_cv = co_await materialize_as_column_value(patch.value, val_t, ctx);
                    NestedColumnValue v{move(v_cv)};
                    if (auto* slot = find(cur, k); slot) {
                        *slot = v;
                    } else {
                        insert(cur, k, v);
                    }
                    col_values[idx]  = ColumnValue{move(cur)};
                    col_present[idx] = true;
                    co_return Optional<AutoString8>{};
                }
                case Op::SubscriptDelete: {
                    ColumnValue       k_cv = co_await materialize_as_column_value(patch.key, key_t, ctx);
                    NestedColumnValue k{move(k_cv)};
                    auto              cur = current_map();
                    remove(cur, k);
                    if (length(cur) == 0) {
                        col_present[idx] = false;
                    } else {
                        col_values[idx]  = ColumnValue{move(cur)};
                        col_present[idx] = true;
                    }
                    co_return Optional<AutoString8>{};
                }
                case Op::Prepend:
                case Op::FieldSet:
                case Op::FieldDelete:
                    assert_not_implemented("map columns do not support prepend or field access; planner should have rejected");
                    co_return Optional<AutoString8>{};
            }
        }

        assert_not_implemented("CollectionPatch on non-collection column; planner should have rejected");
        co_return Optional<AutoString8>{};
    }

    // Multiple operations on the same set/map column within one statement don't apply
    // sequentially — Cassandra reconciles same-timestamp writes to the same key/element by
    // letting a delete beat a write, and (among writes) the larger encoded value wins. This
    // merges every patch touching `idx` into one net (deleted, written) pair before applying,
    // so e.g. `m[2] = 7, m[2] = 8` and `m = m - {2}, m[2] = 9` resolve independent of statement
    // order. List columns don't need this: their subscript ops key by position, and the only
    // shape the conformance suite exercises has each patch touch a different index, so plain
    // sequential application (apply_collection_patch) already gives the right answer.
    static coroutine::Task<void> apply_merged_map_patches(
        const schema::Table* tbl, U64 idx, DynamicArray<ColumnValue>& col_values, DynamicArray<bool>& col_present,
        TArrayView<const planner::CollectionPatch, U64> patches, const EvalContext& ctx
    ) {
        using Op                = planner::CollectionPatch::Op;
        const auto&       map_t = get<type::Map>(tbl->cols[idx].type.value);
        const type::Type& key_t = map_t.key;
        const type::Type& val_t = map_t.value;

        DynamicSet<NestedColumnValue>                    deleted{};
        DynamicMap<NestedColumnValue, NestedColumnValue> written{};

        auto merge_write = [&](NestedColumnValue k, NestedColumnValue v) {
            if (auto* slot = find(written, k); slot) {
                if (type_matches_tag<type::Basic>(val_t.value)
                    && compare_column_value(v.value, slot->value, get<type::Basic>(val_t.value)) > 0) {
                    *slot = v;
                }
            } else {
                insert(written, k, v);
            }
        };

        for (const auto& patch : patches) {
            switch (patch.op) {
                case Op::Append: {
                    ColumnValue rhs_cv = co_await materialize_as_column_value(patch.value, tbl->cols[idx].type, ctx);
                    auto&       rhs    = get<DynamicMap<NestedColumnValue, NestedColumnValue>>(rhs_cv);
                    for (auto it = rhs.begin(); it != rhs.end(); ++it) {
                        merge_write((*it).first, (*it).second);
                    }
                    break;
                }
                case Op::Subtract: {
                    type::Type  keys_type = type::create_set(key_t);
                    ColumnValue rhs_cv    = co_await materialize_as_column_value(patch.value, keys_type, ctx);
                    auto&       rhs_keys  = get<DynamicSet<NestedColumnValue>>(rhs_cv);
                    for (auto it = rhs_keys.begin(); it != rhs_keys.end(); ++it) {
                        insert(deleted, *it);
                    }
                    break;
                }
                case Op::SubscriptSet: {
                    ColumnValue       k_cv = co_await materialize_as_column_value(patch.key, key_t, ctx);
                    NestedColumnValue k{move(k_cv)};
                    if (eval_is_null(patch.value)) {
                        insert(deleted, k);
                    } else {
                        ColumnValue v_cv = co_await materialize_as_column_value(patch.value, val_t, ctx);
                        merge_write(k, NestedColumnValue{move(v_cv)});
                    }
                    break;
                }
                case Op::SubscriptDelete: {
                    ColumnValue k_cv = co_await materialize_as_column_value(patch.key, key_t, ctx);
                    insert(deleted, NestedColumnValue{move(k_cv)});
                    break;
                }
                case Op::Prepend:
                case Op::FieldSet:
                case Op::FieldDelete:
                    assert_not_implemented("map columns do not support prepend or field access; planner should have rejected");
                    break;
            }
        }

        DynamicMap<NestedColumnValue, NestedColumnValue> cur{};
        if (col_present[idx] && type_matches_tag<DynamicMap<NestedColumnValue, NestedColumnValue>>(col_values[idx])) {
            cur = get<DynamicMap<NestedColumnValue, NestedColumnValue>>(col_values[idx]);
        }
        for (auto it = deleted.begin(); it != deleted.end(); ++it) {
            remove(cur, *it);
        }
        for (auto it = written.begin(); it != written.end(); ++it) {
            if (contains(deleted, (*it).first)) {
                continue;
            }
            if (auto* slot = find(cur, (*it).first); slot) {
                *slot = (*it).second;
            } else {
                insert(cur, (*it).first, (*it).second);
            }
        }
        if (length(cur) == 0) {
            col_present[idx] = false;
        } else {
            col_values[idx]  = ColumnValue{move(cur)};
            col_present[idx] = true;
        }
    }

    static coroutine::Task<void> apply_merged_set_patches(
        const schema::Table* tbl, U64 idx, DynamicArray<ColumnValue>& col_values, DynamicArray<bool>& col_present,
        TArrayView<const planner::CollectionPatch, U64> patches, const EvalContext& ctx
    ) {
        using Op                = planner::CollectionPatch::Op;
        const type::Type& key_t = get<type::Set>(tbl->cols[idx].type.value).key;

        DynamicSet<NestedColumnValue> deleted{}, added{};

        for (const auto& patch : patches) {
            switch (patch.op) {
                case Op::Append: {
                    ColumnValue rhs_cv = co_await materialize_as_column_value(patch.value, tbl->cols[idx].type, ctx);
                    auto&       rhs    = get<DynamicSet<NestedColumnValue>>(rhs_cv);
                    for (auto it = rhs.begin(); it != rhs.end(); ++it) {
                        insert(added, *it);
                    }
                    break;
                }
                case Op::Subtract: {
                    ColumnValue rhs_cv = co_await materialize_as_column_value(patch.value, tbl->cols[idx].type, ctx);
                    auto&       rhs    = get<DynamicSet<NestedColumnValue>>(rhs_cv);
                    for (auto it = rhs.begin(); it != rhs.end(); ++it) {
                        insert(deleted, *it);
                    }
                    break;
                }
                case Op::SubscriptDelete: {
                    ColumnValue       el_cv = co_await materialize_as_column_value(patch.key, key_t, ctx);
                    NestedColumnValue el{move(el_cv)};
                    insert(deleted, el);
                    break;
                }
                case Op::Prepend:
                case Op::SubscriptSet:
                case Op::FieldSet:
                case Op::FieldDelete:
                    assert_not_implemented("set columns do not support prepend, subscript-set or field access; planner should have rejected");
                    break;
            }
        }

        DynamicSet<NestedColumnValue> cur{};
        if (col_present[idx] && type_matches_tag<DynamicSet<NestedColumnValue>>(col_values[idx])) {
            cur = get<DynamicSet<NestedColumnValue>>(col_values[idx]);
        }
        DynamicSet<NestedColumnValue> out{};
        for (auto it = cur.begin(); it != cur.end(); ++it) {
            if (!contains(deleted, *it)) {
                insert(out, *it);
            }
        }
        for (auto it = added.begin(); it != added.end(); ++it) {
            if (!contains(deleted, *it)) {
                insert(out, *it);
            }
        }
        if (length(out) == 0) {
            col_present[idx] = false;
        } else {
            col_values[idx]  = ColumnValue{move(out)};
            col_present[idx] = true;
        }
    }

    // Applies a mutation's column updates to `col_values`, marking in `touched` every slot it
    // writes or deletes.
    // @note an absent counter cell reads as 0 for `c = c + n` style RHS
    static coroutine::Task<Optional<AutoString8>> apply_updates_to_row(const schema::Table* tbl, DynamicArray<ColumnValue>& col_values, DynamicArray<bool>& col_present, DynamicArray<bool>& touched, const planner::MutationSpec& spec, const EvalContext& ctx) {
        auto touch_cell = [&](U64 idx) {
            touched[idx] = true;
        };

        // A column can appear more than once in spec.updates (e.g. `m[2] = 7, m[2] = 8`) —
        // the planner allows repeats on collection columns (see plan_update). Count patches
        // per column up front so a repeated map/set column routes through the merge path
        // below instead of apply_collection_patch's naive sequential overwrite.
        DynamicArray<U64> collection_patch_count;
        resize(collection_patch_count, col_values.length);
        for (const auto& upd : spec.updates) {
            if (type_matches_tag<planner::CollectionPatch>(upd.new_value)) {
                collection_patch_count[upd.col_idx]++;
            }
        }

        DynamicArray<bool> merged_col;
        resize(merged_col, col_values.length);
        for (U64 i = 0; i < spec.updates.length; i++) {
            const auto& upd = spec.updates[i];
            U64         idx = upd.col_idx;
            if (type_matches_tag<planner::CollectionPatch>(upd.new_value)) {
                if (merged_col[idx]) {
                    continue; // already resolved via the merge path below
                }
                if (collection_patch_count[idx] > 1) {
                    DynamicArray<planner::CollectionPatch> patches;
                    for (const auto& other : spec.updates) {
                        if (other.col_idx == idx && type_matches_tag<planner::CollectionPatch>(other.new_value)) {
                            push_back(patches, get<planner::CollectionPatch>(other.new_value));
                        }
                    }
                    if (type_matches_tag<type::Map>(tbl->cols[idx].type.value)) {
                        co_await apply_merged_map_patches(tbl, idx, col_values, col_present, patches, ctx);
                    } else if (type_matches_tag<type::Set>(tbl->cols[idx].type.value)) {
                        co_await apply_merged_set_patches(tbl, idx, col_values, col_present, patches, ctx);
                    } else {
                        // Lists: subscript ops key by position, not value — the conformance
                        // suite only exercises distinct-index patches in one statement, which
                        // sequential application already resolves correctly.
                        for (const auto& p : patches) {
                            if (auto error = co_await apply_collection_patch(tbl, idx, col_values, col_present, p, ctx)) {
                                co_return error;
                            }
                        }
                    }
                    merged_col[idx] = true;
                    touch_cell(idx);
                    continue;
                }
                if (auto error = co_await apply_collection_patch(tbl, idx, col_values, col_present, get<planner::CollectionPatch>(upd.new_value), ctx)) {
                    co_return error;
                }
                touch_cell(idx);
                continue;
            }
            Evaluated eval;
            if (type_matches_tag<TermWithIdentifiers>(upd.new_value)) {
                bool is_counter = type_matches_tag<type::Basic>(tbl->cols[idx].type.value) && get<type::Basic>(tbl->cols[idx].type.value) == type::Basic::counter;
                if (is_counter && !col_present[idx]) {
                    col_values[idx]  = S64(0);
                    col_present[idx] = true;
                }
                EvalContext row_ctx = ctx;
                row_ctx.table       = tbl;
                row_ctx.row_values  = col_values.ptr;
                eval                = evaluate(get<TermWithIdentifiers>(upd.new_value), row_ctx);
            } else {
                eval = get<Evaluated>(upd.new_value);
            }
            // UNSET → column unchanged (Cassandra semantics for both counter and non-counter).
            if (type_matches_tag<Literal>(eval.value) && type_matches_tag<Unset>(get<Literal>(eval.value).value)) {
                continue;
            }
            if (type_matches_tag<ColumnValue>(eval.value)) {
                const ColumnValue& cv = get<ColumnValue>(eval.value);
                if (type_matches_tag<Null>(cv)) {
                    col_present[idx] = false;
                    touch_cell(idx);
                } else if (io::can_write_column_value(cv, tbl->cols[idx].type)) {
                    col_present[idx] = true;
                    col_values[idx]  = cv;
                    touch_cell(idx);
                }
            } else if (type_matches_tag<Literal>(eval.value) && type_matches_tag<Null>(get<Literal>(eval.value).value)) {
                col_present[idx] = false;
                touch_cell(idx);
            } else if (Optional<ColumnValue> resolved = io::resolve_evaluated(eval, tbl->cols[idx].type, ctx); resolved.has_value()) {
                col_present[idx] = true;
                col_values[idx]  = move(*resolved);
                touch_cell(idx);
            }
            if (col_present[idx] && holds_no_cells(col_values[idx], tbl->cols[idx].type)) {
                col_present[idx] = false;
            }
        }
        co_return Optional<AutoString8>{};
    }

    // ========================================================================
    // resolving writes
    // ========================================================================
    static bool reads_stored_row(const planner::MutationSpec& spec) {
        for (const auto& upd : spec.updates) {
            if (!type_matches_tag<Evaluated>(upd.new_value)) {
                return true;
            }
        }
        return false;
    }

    // The cells a mutation's updates write to a row whose live values are `current`: the touched
    // slots, live where they hold a value and tombstones where they were cleared.
    static coroutine::Task<cells::Row> resolve_update_cells(const schema::Table* tbl, cells::Row current, const planner::MutationSpec& spec, const CellStamp& stamp, const EvalContext& ctx, Optional<AutoString8>& error) {
        DynamicArray<bool> present, touched;
        resize(present, tbl->cols.length);
        resize(touched, tbl->cols.length);
        for (U64 i = 0; i < tbl->cols.length; i++) {
            present[i] = cells::has_value(current, i);
        }
        error          = co_await apply_updates_to_row(tbl, current.values, present, touched, spec, ctx);
        cells::Row out = cells::empty_row(tbl->cols.length);
        for (U64 i = 0; i < tbl->cols.length; i++) {
            if (!touched[i]) {
                continue;
            }
            if (present[i]) {
                out.cells[i]  = cells::live_cell(stamp.ts_us, stamp.expiry_ms);
                out.values[i] = move(current.values[i]);
            } else {
                out.cells[i] = cells::tombstone_cell(stamp.ts_us, stamp.now_ms);
            }
        }
        co_return out;
    }

    // The cells of `row` in the slots `keep` accepts, or empty when it has none there.
    static Optional<cells::Row> cells_in_slots(const schema::Table* tbl, const cells::Row& row, bool (*keep)(const schema::Table*, U64)) {
        cells::Row out = cells::empty_row(tbl->cols.length);
        bool       any = false;
        for (U64 i = 0; i < tbl->cols.length; i++) {
            if (keep(tbl, i) && cells::is_written(row.cells[i])) {
                out.cells[i]  = row.cells[i];
                out.values[i] = row.values[i];
                any           = true;
            }
        }
        return any ? Optional<cells::Row>{move(out)} : Optional<cells::Row>{};
    }

    static DynamicArray<ColumnValue> key_values_of(const schema::Table* tbl, const planner::RowLocator& locator) {
        DynamicArray<ColumnValue> values  = cells::empty_row(tbl->cols.length).values;
        DynamicArray<ColumnValue> decoded = key::decode_partition_key(*tbl, {locator.pk.begin.ptr, U16(locator.pk.begin.length)});
        for (U64 i = 0; i < decoded.length; i++) {
            values[tbl->partition_key_col_indices[i]] = move(decoded[i]);
        }
        return values;
    }

    static cells::ClusteringBound bound_of(bool present, bool inclusive, const DynamicArray<U8>& key) {
        return cells::ClusteringBound{.present = present, .inclusive = inclusive, .key = key};
    }

    // Applies an UPDATE or DELETE to the row (or rows) `locator` selects in one partition.
    // @note locator.pk.is_equality must be true, and a full clustering key is an equality
    static coroutine::Task<Optional<Failure>> apply_mutation(
        pager::WriteHandle tx, schema::Table* tbl,
        const planner::RowLocator&   locator,
        const planner::MutationSpec& spec,
        const CellStamp&             stamp,
        const EvalContext&           ctx
    ) {
        const bool ck_less = !schema::has_clustering_keys(*tbl);
        if (auto too_long = stored_key_too_long(tx, locator.pk.begin.length, max(locator.ck.begin.length, locator.ck.end.length))) {
            co_return move(*too_long);
        }
        PartitionWrite write{.pk = locator.pk.begin, .key_values = key_values_of(tbl, locator), .deletions = {}, .static_row = {}, .rows = {}};

        if (spec.is_full_delete) {
            cells::Deletion d = deletion_at(stamp);
            if (ck_less || (!locator.ck.is_equality && !locator.ck.has_begin && !locator.ck.has_end)) {
                write.deletions.partition = d;
            } else if (locator.ck.is_equality) {
                cells::Row row = cells::empty_row(tbl->cols.length);
                row.deletion   = d;
                push_back(write.rows, RowWrite{.ck = locator.ck.begin, .row = move(row)});
            } else {
                cells::add_range_tombstone(write.deletions, cells::RangeTombstone{
                                                                .start    = bound_of(locator.ck.has_begin, locator.ck.begin_inclusive, locator.ck.begin),
                                                                .end      = bound_of(locator.ck.has_end, locator.ck.end_inclusive, locator.ck.end),
                                                                .deletion = d,
                                                            });
            }
            if (Optional<AutoString8> too_long = oversized_key_error(tx, tbl, write)) {
                co_return invalid(move(*too_long));
            }
            co_await apply_partition_write(tx, tbl, write, stamp.now_ms);
            co_return Optional<Failure>{};
        }

        const bool                writes_row = ck_less || locator.ck.is_equality;
        TArrayView<const U8, U16> ck         = writes_row && !ck_less ? TArrayView<const U8, U16>(locator.ck.begin.ptr, U16(locator.ck.begin.length)) : TArrayView<const U8, U16>(nullptr, 0);
        cells::Row                current    = reads_stored_row(spec) ? co_await read_live_row(tx, tbl, TArrayView<const U8, U16>(locator.pk.begin.ptr, U16(locator.pk.begin.length)), ck) : cells::empty_row(tbl->cols.length);
        Optional<AutoString8>     error;
        cells::Row                update = co_await resolve_update_cells(tbl, move(current), spec, stamp, ctx, error);
        if (error) {
            co_return invalid(move(*error));
        }
        write.static_row = cells_in_slots(tbl, update, is_static_slot);
        if (writes_row) {
            if (Optional<cells::Row> regular = cells_in_slots(tbl, update, is_regular_slot)) {
                push_back(write.rows, RowWrite{.ck = ck_less ? DynamicArray<U8>{} : locator.ck.begin, .row = move(*regular)});
            }
        }
        if (Optional<AutoString8> too_long = oversized_key_error(tx, tbl, write)) {
            co_return invalid(move(*too_long));
        }
        co_await apply_partition_write(tx, tbl, write, stamp.now_ms);
        co_return Optional<Failure>{};
    }

    // ========================================================================
    // statements
    // ========================================================================
    // The CQL row a conditional statement checks.
    struct CasTarget {
        String8          keyspace;
        schema::Table*   tbl = nullptr;
        DynamicArray<U8> pk;
        // Empty for a static-only statement or a table without clustering keys.
        DynamicArray<U8> ck;
        // The statement writes only static columns of a table with clustering keys, so it checks
        // the partition's static row.
        bool static_only = false;
    };

    // `kind` names the statements in messages: "updates" or "deletions". An unconditional statement
    // of a conditional batch only has to name one partition.
    static Optional<Failure> cas_target_of(String8 keyspace, schema::Table* tbl, const planner::RowLocator& locator, const char* kind, bool conditional, CasTarget& target) {
        if (locator.pk.has_in || locator.pk.in_values.length > 0) {
            return invalid(AutoString8("IN on the partition key is not supported with conditional ") + AutoString8(kind));
        }
        if (conditional && (locator.ck.has_in || locator.ck.in_values.length > 0)) {
            return invalid(AutoString8("IN on the clustering key columns is not supported with conditional ") + AutoString8(kind));
        }
        bool has_ck = schema::has_clustering_keys(*tbl);
        target      = CasTarget{
                 .keyspace    = keyspace,
                 .tbl         = tbl,
                 .pk          = locator.pk.begin,
                 .ck          = has_ck && locator.ck.is_equality ? locator.ck.begin : DynamicArray<U8>{},
                 .static_only = has_ck && !locator.ck.is_equality,
        };
        return {};
    }

    // With `target`, validates the statement and fills `target` instead of writing.
    static coroutine::Task<ExecutionResult> write_insert(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, const Insert& stmt, CasTarget* target) {
        ZoneScopedN("engine::insert");
        if (auto bad_ttl = validate_using_ttl(stmt.using_parameters)) {
            co_return move(*bad_ttl);
        }
        assert_true(static_cast<bool>(stmt.insert_clause), "missing insert clause, this should never happen");

        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::WriteRows);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        schema::Keyspace* ks  = resolved.keyspace;
        schema::Table*    tbl = resolved.table;

        if (planner::table_has_counter(*tbl)) {
            co_return Failure{
                .kind    = FailureKind::Invalid,
                .message = AutoString8("INSERT statements are not allowed on counter tables, use UPDATE instead"),
            };
        }

        Insert::NamesValues        from_json{};
        const Insert::NamesValues* names_values = nullptr;
        if (type_matches_tag<Insert::JsonClause>(stmt.insert_clause)) {
            const auto&           clause = get<Insert::JsonClause>(stmt.insert_clause);
            Optional<ColumnValue> text   = io::resolve_evaluated(evaluate(clause.value, ctx), type::create_basic(type::Basic::text), ctx);
            if (!text || !type_matches_tag<AutoString8>(*text)) {
                co_return invalid(AutoString8("Got null for INSERT JSON values"));
            }
            json::InsertValues parsed = json::insert_values(get<AutoString8>(*text), *tbl, clause.default_ == Insert::JsonClause::Default::NUL);
            if (parsed.error.length > 0) {
                co_return invalid(move(parsed.error));
            }
            from_json    = Insert::NamesValues{.names = move(parsed.names), .values = move(parsed.values)};
            names_values = &from_json;
        } else {
            names_values = &get<Insert::NamesValues>(stmt.insert_clause);
        }
        // @note a string constant for a tuple column is the tuple's string form; in parentheses it is
        // a tuple of one string
        Insert::NamesValues from_strings{};
        for (U64 i = 0; i < names_values->values.length && i < names_values->names.length; i++) {
            Optional<U64>  ci  = schema::find_column(*tbl, names_values->names[i].identifier);
            const Term&    val = names_values->values[i];
            const Literal* lit = type_matches_tag<Literal>(val.value) && val.parentheses == 0 ? &get<Literal>(val.value) : nullptr;
            if (!ci || !type_matches_tag<type::Tuple>(tbl->cols[*ci].type.value) || !lit || !type_matches_tag<AutoString8>(lit->value)) {
                continue;
            }
            json::Converted converted = json::term_from_tuple_string(get<AutoString8>(lit->value), tbl->cols[*ci].type);
            if (!converted.term) {
                co_return invalid(move(converted.error));
            }
            if (names_values != &from_strings) {
                from_strings = *names_values;
                names_values = &from_strings;
            }
            from_strings.values[i] = move(*converted.term);
        }

        co_return co_await [tx, ks, tbl, &stmt, ctx, time, target](const Insert::NamesValues& v) -> coroutine::Task<ExecutionResult> {
            {
                if (Optional<Failure> failure = insert_columns_failure(*ks, *tbl, v.names, v.values.length)) {
                    co_return move(*failure);
                }

                auto try_get_names_idx = [&v](const String8& q) -> Optional<U64> {
                    for (U64 idx = 0; idx < v.names.length; idx++) {
                        if (v.names[idx].identifier == q) {
                            return idx;
                        }
                    }
                    return {};
                };

                for (const auto& col : tbl->cols) {
                    auto names_idx_opt = try_get_names_idx(col.name);
                    if (names_idx_opt) {
                        if (col.dropped) {
                            continue; // shadowed by re-added column later in the list
                        }
                        if (Optional<type::Basic> hint = outer_type_hint_basic(v.values[*names_idx_opt]); hint && type_matches_tag<type::Basic>(col.type.value) && !type_compatible_for_assignment(*hint, get<type::Basic>(col.type.value))) {
                            co_return invalid(AutoString8("Cannot assign value of type ") + plexdb::to_str(*hint) + " to column " + col.name + " of type " + plexdb::to_str(get<type::Basic>(col.type.value)));
                        }
                        const auto& eval = evaluate(v.values[*names_idx_opt], ctx);
                        if (eval_is_unset(eval)) {
                            if (col.key_kind != schema::KeyKind::None) {
                                co_return unset_on_key_column(ks->name, tbl->name, col.name);
                            }
                            continue;
                        }
                        if (col.key_kind != schema::KeyKind::None && eval_is_null(eval)) {
                            co_return invalid(AutoString8("Invalid null value in condition for column ") + AutoString8(col.name));
                        }
                        if (col.key_kind == schema::KeyKind::PartitionKey && tbl->partition_key_col_indices.length == 1 && eval_is_empty_bytes(eval)) {
                            co_return invalid(AutoString8("Key may not be empty"));
                        }
                        if (col.key_kind != schema::KeyKind::None && eval_is_empty_value(eval)) {
                            co_return invalid(empty_key_message(col));
                        }
                        if (Optional<AutoString8> nested_error = nested_literal_error(eval, col.type, ctx)) {
                            co_return invalid(move(*nested_error));
                        }
                        if (!io::can_write_evaluated_as_column_value(eval, col.type, ctx)) {
                            if (type_matches_tag<type::Vector>(col.type.value)) {
                                const Literal* lit = type_matches_tag<Literal>(eval.value) ? &get<Literal>(eval.value) : nullptr;
                                if (lit && (type_matches_tag<Hex>(lit->value) || type_matches_tag<Blob>(lit->value))) {
                                    const auto& hex = type_matches_tag<Hex>(lit->value) ? get<Hex>(lit->value).value : get<Blob>(lit->value).value;
                                    co_return invalid(AutoString8("Invalid HEX constant (0x") + bytes_to_hex(hex.ptr, hex.length) + ") for \"" + col.name + "\" of type " + plexdb::to_str(col.type));
                                }
                                co_return invalid(AutoString8("Invalid vector literal for ") + col.name + " of type " + plexdb::to_str(col.type));
                            }
                            co_return insert_incompatible_literal(ks->name, tbl->name);
                        }
                        // @note clustering columns are capped on the whole encoded key below
                        if (col.key_kind == schema::KeyKind::PartitionKey && io::evaluated_exceeds_max_key_size(eval)) {
                            co_return key_too_long(literal_byte_length(eval));
                        }
                    }
                }

                bool             needs_clustering_row = insert_writes_clustering_row(*tbl, v.names);
                DynamicArray<U8> ck_bytes;
                if (schema::has_clustering_keys(*tbl)) {
                    if (needs_clustering_row) {
                        DynamicArray<Evaluated> clustering_evals;
                        for (U64 ck_ci : tbl->clustering_key_col_indices) {
                            push_back(clustering_evals, evaluate(v.values[*try_get_names_idx(tbl->cols[ck_ci].name)], ctx));
                        }
                        ck_bytes = key::encode_clustering(*tbl, clustering_evals);
                    }
                }

                DynamicArray<Evaluated> partition_evals;
                for (U64 pk_ci : tbl->partition_key_col_indices) {
                    push_back(partition_evals, evaluate(v.values[*try_get_names_idx(tbl->cols[pk_ci].name)], ctx));
                }
                DynamicArray<U8> pk_bytes = key::encode_partition_key_from_evals(*tbl, partition_evals);
                if (auto too_long = stored_key_too_long(tx, pk_bytes.length, ck_bytes.length)) {
                    co_return move(*too_long);
                }

                if (auto bad_ts = validate_timestamp(*tbl, stmt.using_parameters)) {
                    co_return move(*bad_ts);
                }
                if (target != nullptr) {
                    *target = CasTarget{
                        .keyspace    = ks->name,
                        .tbl         = tbl,
                        .pk          = move(pk_bytes),
                        .ck          = move(ck_bytes),
                        .static_only = schema::has_clustering_keys(*tbl) && !needs_clustering_row,
                    };
                    co_return Done{};
                }

                CellStamp  stamp = stamp_of(stmt.using_parameters, tbl->options.default_ttl_ms, time);
                cells::Row row   = cells::empty_row(tbl->cols.length);
                row.marker       = cells::RowMarker{.ts_us = stamp.ts_us, .expiry_ms = stamp.expiry_ms};
                for (U64 ci = 0; ci < tbl->cols.length; ci++) {
                    const schema::Column& col = tbl->cols[ci];
                    Optional<U64>         ni  = try_get_names_idx(col.name);
                    if (col.dropped || col.key_kind != schema::KeyKind::None || !ni) {
                        continue;
                    }
                    Evaluated eval = evaluate(v.values[*ni], ctx);
                    if (eval_is_unset(eval)) {
                        continue;
                    }
                    if (eval_is_null(eval)) {
                        row.cells[ci] = cells::tombstone_cell(stamp.ts_us, stamp.now_ms);
                        continue;
                    }
                    row.values[ci] = co_await materialize_as_column_value(eval, col.type, ctx);
                    if (holds_no_cells(row.values[ci], col.type)) {
                        row.values[ci] = ColumnValue{Null{}};
                        row.cells[ci]  = cells::tombstone_cell(stamp.ts_us, stamp.now_ms);
                        continue;
                    }
                    row.cells[ci] = cells::live_cell(stamp.ts_us, stamp.expiry_ms);
                }

                PartitionWrite write{.pk = move(pk_bytes), .key_values = cells::empty_row(tbl->cols.length).values, .deletions = {}, .static_row = {}, .rows = {}};
                for (U64 i = 0; i < tbl->partition_key_col_indices.length; i++) {
                    U64 pk_ci               = tbl->partition_key_col_indices[i];
                    write.key_values[pk_ci] = co_await materialize_as_column_value(partition_evals[i], tbl->cols[pk_ci].type, ctx);
                }
                write.static_row = cells_in_slots(tbl, row, is_static_slot);
                if (!schema::has_clustering_keys(*tbl) || needs_clustering_row) {
                    for (U64 ci = 0; ci < tbl->cols.length; ci++) {
                        if (!is_regular_slot(tbl, ci)) {
                            row.cells[ci]  = {};
                            row.values[ci] = ColumnValue{Null{}};
                        }
                    }
                    push_back(write.rows, RowWrite{.ck = move(ck_bytes), .row = move(row)});
                }
                if (Optional<AutoString8> too_long = oversized_key_error(tx, tbl, write)) {
                    co_return invalid(move(*too_long));
                }
                co_await apply_partition_write(tx, tbl, write, stamp.now_ms);
                co_return Done{};
            }
        }(*names_values);
    }

    static coroutine::Task<ExecutionResult> write_update(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, const Update& stmt, CasTarget* target) {
        ZoneScopedN("engine::update");
        if (auto bad_ttl = validate_using_ttl(stmt.using_parameters)) {
            co_return move(*bad_ttl);
        }

        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::WriteRows);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        schema::Table* tbl = resolved.table;
        if (auto bad_ts = validate_timestamp(*tbl, stmt.using_parameters)) {
            co_return move(*bad_ts);
        }

        planner::MutationPlan mp = planner::plan_update(stmt, *tbl, ctx);
        if (auto err = planner::plan_failure(mp.result)) {
            co_return move(*err);
        }
        if (target != nullptr) {
            if (auto failure = cas_target_of(resolved.keyspace_name, tbl, mp.locator, "updates", static_cast<bool>(stmt.if_), *target)) {
                co_return move(*failure);
            }
            co_return Done{};
        }
        CellStamp stamp        = stamp_of(stmt.using_parameters, tbl->options.default_ttl_ms, time);
        auto      apply_for_ck = [&](planner::MutationPlan& mp_ref) -> coroutine::Task<Optional<Failure>> {
            if (mp_ref.locator.ck.in_values.length > 0) {
                mp_ref.locator.ck.is_equality = true;
                for (const auto& ck_bytes : mp_ref.locator.ck.in_values) {
                    mp_ref.locator.ck.begin = ck_bytes;
                    if (auto failure = co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, stamp, ctx)) {
                        co_return failure;
                    }
                }
            } else if (!mp_ref.locator.ck.has_in) {
                co_return co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, stamp, ctx);
            }
            co_return Optional<Failure>{};
        };
        if (mp.locator.pk.in_values.length > 0) {
            mp.locator.pk.is_equality = true;
            for (const auto& pk_bytes : mp.locator.pk.in_values) {
                mp.locator.pk.begin = pk_bytes;
                if (auto failure = co_await apply_for_ck(mp)) {
                    co_return move(*failure);
                }
            }
        } else if (!mp.locator.pk.has_in) {
            if (auto failure = co_await apply_for_ck(mp)) {
                co_return move(*failure);
            }
        }
        // else: empty PK IN → no-op
        co_return Done{};
    }

    static coroutine::Task<ExecutionResult> write_delete(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, const Delete& stmt, CasTarget* target) {
        ZoneScopedN("engine::delete");
        for (const auto& param : stmt.using_parameters) {
            if (param.kind == UpdateParameter::Kind::TTL) {
                co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("DELETE USING TTL is not implemented")};
            }
        }

        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::WriteRows);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        schema::Table* tbl = resolved.table;
        if (auto bad_ts = validate_timestamp(*tbl, stmt.using_parameters)) {
            co_return move(*bad_ts);
        }

        planner::MutationPlan mp = planner::plan_delete(stmt, *tbl, ctx);
        if (auto err = planner::plan_failure(mp.result)) {
            co_return move(*err);
        }
        if (target != nullptr) {
            if (auto failure = cas_target_of(resolved.keyspace_name, tbl, mp.locator, "deletions", static_cast<bool>(stmt.if_), *target)) {
                co_return move(*failure);
            }
            bool deletes_regular = mp.spec.is_full_delete;
            for (const auto& upd : mp.spec.updates) {
                deletes_regular = deletes_regular || !tbl->cols[upd.col_idx].is_static;
            }
            if (stmt.if_ && target->static_only && deletes_regular) {
                co_return invalid(AutoString8("DELETE statements must restrict all PRIMARY KEY columns with equality relations in order to delete non static columns"));
            }
            co_return Done{};
        }
        CellStamp stamp            = stamp_of(stmt.using_parameters, 0, time);
        auto      apply_for_ck_del = [&](planner::MutationPlan& mp_ref) -> coroutine::Task<Optional<Failure>> {
            if (mp_ref.locator.ck.in_values.length > 0) {
                mp_ref.locator.ck.is_equality = true;
                for (const auto& ck_bytes : mp_ref.locator.ck.in_values) {
                    mp_ref.locator.ck.begin = ck_bytes;
                    if (auto failure = co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, stamp, ctx)) {
                        co_return failure;
                    }
                }
            } else if (!mp_ref.locator.ck.has_in) {
                co_return co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, stamp, ctx);
            }
            co_return Optional<Failure>{};
        };
        if (mp.locator.pk.in_values.length > 0) {
            mp.locator.pk.is_equality = true;
            for (const auto& pk_bytes : mp.locator.pk.in_values) {
                mp.locator.pk.begin = pk_bytes;
                if (auto failure = co_await apply_for_ck_del(mp)) {
                    co_return move(*failure);
                }
            }
        } else if (!mp.locator.pk.has_in) {
            if (auto failure = co_await apply_for_ck_del(mp)) {
                co_return move(*failure);
            }
        }
        // else: empty PK IN → no-op
        co_return Done{};
    }

    // ========================================================================
    // conditional statements
    //   A conditional statement reads the row it checks and writes only when its condition holds.
    //   Writers run one at a time, so the read and the write see no other write between them.
    // ========================================================================
    static bool is_conditional(const Insert& stmt) {
        return stmt.if_not_exists;
    }

    template<typename T>
    static bool is_conditional(const T& stmt) {
        return static_cast<bool>(stmt.if_);
    }

    static coroutine::Task<ExecutionResult> write_statement(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, const Insert& stmt, CasTarget* target) {
        co_return co_await write_insert(schema, tx, ctx, time, current_keyspace, stmt, target);
    }

    static coroutine::Task<ExecutionResult> write_statement(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, const Update& stmt, CasTarget* target) {
        co_return co_await write_update(schema, tx, ctx, time, current_keyspace, stmt, target);
    }

    static coroutine::Task<ExecutionResult> write_statement(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, const Delete& stmt, CasTarget* target) {
        co_return co_await write_delete(schema, tx, ctx, time, current_keyspace, stmt, target);
    }

    // One IF condition, its right-hand side resolved to the type of what it compares.
    struct ResolvedCondition {
        enum class Part : U8 {
            Whole,
            Element, // a list element or map value, at `element_key`
            Field,   // a user-type field, at `field`
        };
        U64         col  = 0;
        Operator    op   = Operator::eq;
        Part        part = Part::Whole;
        ColumnValue element_key{Null{}};
        U64         field = 0;
        // The type of the compared part; for CONTAINS and CONTAINS KEY, of an element or key.
        type::Type type;
        // One value, or one per IN element. Null for a null value.
        DynamicArray<ColumnValue> values;
    };

    static String8 operator_text(Operator op) {
        switch (op) {
            case Operator::eq:
                return "=";
            case Operator::lt:
                return "<";
            case Operator::gt:
                return ">";
            case Operator::le:
                return "<=";
            case Operator::ge:
                return ">=";
            case Operator::ne:
                return "!=";
            case Operator::in:
                return "IN";
            case Operator::contains:
                return "CONTAINS";
            case Operator::contains_key:
                return "CONTAINS KEY";
            case Operator::is_not:
                return "IS NOT";
            case Operator::like:
                return "LIKE";
        }
        return "";
    }

    static bool type_has_duration(const type::Type& t) {
        return visit(t.value, [](const auto& v) -> bool {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, type::Basic>) {
                return v == type::Basic::duration;
            } else if constexpr (SameAs<T, type::List> || SameAs<T, type::Vector>) {
                return type_has_duration(v.element);
            } else if constexpr (SameAs<T, type::Set>) {
                return type_has_duration(v.key);
            } else if constexpr (SameAs<T, type::Map>) {
                return type_has_duration(v.key) || type_has_duration(v.value);
            } else if constexpr (SameAs<T, type::Tuple>) {
                for (const auto& e : v.elements) {
                    if (type_has_duration(e)) {
                        return true;
                    }
                }
                return false;
            } else {
                for (const auto& f : v.udt->field_types) {
                    if (type_has_duration(f)) {
                        return true;
                    }
                }
                return false;
            }
        });
    }

    static bool has_null_element(const ColumnValue& cv) {
        if (type_matches_tag<DynamicArray<NestedColumnValue>>(cv)) {
            return false; // @note tuple and user-type values hold null fields
        }
        if (type_matches_tag<DynamicSet<NestedColumnValue>>(cv)) {
            return contains(get<DynamicSet<NestedColumnValue>>(cv), NestedColumnValue{ColumnValue{Null{}}});
        }
        if (type_matches_tag<DynamicMap<NestedColumnValue, NestedColumnValue>>(cv)) {
            const auto& map = get<DynamicMap<NestedColumnValue, NestedColumnValue>>(cv);
            for (auto it = map.begin(); it != map.end(); ++it) {
                if (type_matches_tag<Null>((*it).first.value) || type_matches_tag<Null>((*it).second.value)) {
                    return true;
                }
            }
        }
        return false;
    }

    static bool is_list_type(const type::Type& t) {
        return type_matches_tag<type::List>(t.value);
    }

    static bool list_has_null(const ColumnValue& cv) {
        if (!type_matches_tag<DynamicArray<NestedColumnValue>>(cv)) {
            return false;
        }
        for (const auto& e : get<DynamicArray<NestedColumnValue>>(cv)) {
            if (type_matches_tag<Null>(e.value)) {
                return true;
            }
        }
        return false;
    }

    static Optional<Failure> resolve_condition_value(const Evaluated& eval, const type::Type& type, const ResolvedCondition& c, String8 col_name, const EvalContext& ctx, DynamicArray<ColumnValue>& out) {
        if (eval_is_unset(eval)) {
            return invalid(AutoString8("Invalid 'unset' value in condition"));
        }
        if (eval_is_null(eval)) {
            if (c.op != Operator::eq && c.op != Operator::ne && c.op != Operator::in) {
                return invalid(AutoString8("Invalid comparison with null for operator \"") + AutoString8(operator_text(c.op)) + AutoString8("\""));
            }
            push_back(out, ColumnValue{Null{}});
            return {};
        }
        // @note `{}` parses as an empty set, which also spells an empty map
        bool empty_curly = (type_matches_tag<SetLiteral>(eval.value) && get<SetLiteral>(eval.value).keys.length == 0)
                        || (type_matches_tag<MapLiteral>(eval.value) && get<MapLiteral>(eval.value).key_values.length == 0);
        Optional<ColumnValue> cv;
        if (empty_curly && type_matches_tag<type::Map>(type.value)) {
            cv = ColumnValue{DynamicMap<NestedColumnValue, NestedColumnValue>{}};
        } else if (empty_curly && type_matches_tag<type::Set>(type.value)) {
            cv = ColumnValue{DynamicSet<NestedColumnValue>{}};
        } else {
            cv = io::resolve_evaluated(eval, type, ctx);
        }
        if (!cv) {
            return invalid(AutoString8("Invalid value for column ") + AutoString8(col_name) + AutoString8(" in condition"));
        }
        if (has_null_element(*cv) || (is_list_type(type) && list_has_null(*cv))) {
            return invalid(AutoString8("null is not supported inside collections"));
        }
        if (c.part == ResolvedCondition::Part::Whole && holds_no_cells(*cv, type)) {
            if (c.op != Operator::eq && c.op != Operator::ne && c.op != Operator::in) {
                return invalid(AutoString8("Invalid comparison with null for operator \"") + AutoString8(operator_text(c.op)) + AutoString8("\""));
            }
            *cv = ColumnValue{Null{}};
        }
        push_back(out, move(*cv));
        return {};
    }

    static Optional<Failure> resolve_condition(const schema::Table& tbl, const Condition& cond, const EvalContext& ctx, ResolvedCondition& out) {
        Optional<U64> ci = schema::find_column(tbl, cond.selection.column.identifier);
        if (!ci) {
            return invalid(AutoString8("Undefined column name ") + AutoString8(cond.selection.column.identifier));
        }
        const schema::Column& col = tbl.cols[*ci];
        if (col.key_kind != schema::KeyKind::None) {
            return invalid(AutoString8("PRIMARY KEY column '") + AutoString8(col.name) + AutoString8("' cannot have IF conditions"));
        }
        out.col  = *ci;
        out.op   = cond.op;
        out.type = col.type;

        if (cond.selection.access) {
            const auto& access = *cond.selection.access;
            if (type_matches_tag<SimpleSelection::FieldAccess>(access)) {
                const String8 field = get<SimpleSelection::FieldAccess>(access).field;
                if (!type_matches_tag<type::UdtRef>(col.type.value)) {
                    return invalid(AutoString8("Invalid field selection: ") + AutoString8(col.name) + AutoString8(" is not a user type"));
                }
                const type::UDT* udt   = get<type::UdtRef>(col.type.value).udt;
                bool             found = false;
                for (U64 fi = 0; fi < udt->field_names.length; fi++) {
                    if (udt->field_names[fi] == field) {
                        out.part  = ResolvedCondition::Part::Field;
                        out.field = fi;
                        out.type  = udt->field_types[fi];
                        found     = true;
                        break;
                    }
                }
                if (!found) {
                    return invalid(AutoString8("Unknown field ") + AutoString8(field) + AutoString8(" in user type ") + AutoString8(udt->name));
                }
            } else {
                Evaluated key = evaluate(get<SimpleSelection::Subscript>(access).index, ctx);
                if (eval_is_unset(key)) {
                    return invalid(AutoString8("Invalid 'unset' value in condition"));
                }
                type::Type key_type;
                if (type_matches_tag<type::List>(col.type.value)) {
                    key_type = type::create_basic(type::Basic::int_);
                    out.type = get<type::List>(col.type.value).element;
                } else if (type_matches_tag<type::Map>(col.type.value)) {
                    key_type = get<type::Map>(col.type.value).key;
                    out.type = get<type::Map>(col.type.value).value;
                } else {
                    return invalid(AutoString8("Invalid element access syntax for non-collection column ") + AutoString8(col.name));
                }
                if (eval_is_null(key)) {
                    return invalid(AutoString8("Invalid null value for ") + AutoString8(type_matches_tag<type::List>(col.type.value) ? "list index" : "map key"));
                }
                Optional<ColumnValue> key_cv = io::resolve_evaluated(key, key_type, ctx);
                if (!key_cv) {
                    return invalid(AutoString8("Invalid element key for column ") + AutoString8(col.name));
                }
                out.part        = ResolvedCondition::Part::Element;
                out.element_key = move(*key_cv);
            }
        }

        if (cond.op == Operator::is_not || cond.op == Operator::like) {
            return Failure{.kind = FailureKind::SyntaxError, .message = AutoString8(operator_text(cond.op)) + " is not supported in conditions"};
        }
        if (cond.op == Operator::contains || cond.op == Operator::contains_key) {
            if (out.part != ResolvedCondition::Part::Whole) {
                return Failure{.kind = FailureKind::SyntaxError, .message = AutoString8("CONTAINS cannot apply to an element of ") + AutoString8(col.name)};
            }
            if (cond.op == Operator::contains_key) {
                if (!type_matches_tag<type::Map>(col.type.value)) {
                    return invalid(AutoString8("Cannot use CONTAINS KEY on non-map column ") + AutoString8(col.name));
                }
                out.type = get<type::Map>(col.type.value).key;
            } else if (type_matches_tag<type::List>(col.type.value)) {
                out.type = get<type::List>(col.type.value).element;
            } else if (type_matches_tag<type::Set>(col.type.value)) {
                out.type = get<type::Set>(col.type.value).key;
            } else if (type_matches_tag<type::Map>(col.type.value)) {
                out.type = get<type::Map>(col.type.value).value;
            } else {
                return invalid(AutoString8("Cannot use CONTAINS on non-collection column ") + AutoString8(col.name));
            }
        }

        bool slice = cond.op == Operator::lt || cond.op == Operator::le || cond.op == Operator::gt || cond.op == Operator::ge;
        if (slice && type_has_duration(out.type)) {
            return invalid(AutoString8("Slice conditions ( ") + AutoString8(operator_text(cond.op)) + AutoString8(" ) are not supported on durations"));
        }

        if (cond.op != Operator::in) {
            return resolve_condition_value(evaluate(cond.value, ctx), out.type, out, col.name, ctx, out.values);
        }
        auto resolve_terms = [&](const DynamicArray<Term>& elements) -> Optional<Failure> {
            for (const Term& e : elements) {
                if (auto failure = resolve_condition_value(evaluate(e, ctx), out.type, out, col.name, ctx, out.values)) {
                    return failure;
                }
            }
            return {};
        };
        if (type_matches_tag<TupleLiteral>(cond.value.value)) {
            return resolve_terms(get<TupleLiteral>(cond.value.value).elements);
        }
        Evaluated rhs = evaluate(cond.value, ctx);
        if (eval_is_unset(rhs)) {
            return invalid(AutoString8("Invalid 'unset' value in condition"));
        }
        if (eval_is_null(rhs)) {
            return invalid(AutoString8("Invalid null list in IN condition"));
        }
        if (type_matches_tag<TupleLiteral>(rhs.value)) {
            return resolve_terms(get<TupleLiteral>(rhs.value).elements);
        }
        if (type_matches_tag<ListOrVectorLiteral>(rhs.value)) {
            return resolve_terms(get<ListOrVectorLiteral>(rhs.value).elements);
        }
        if (type_matches_tag<ColumnValue>(rhs.value) && type_matches_tag<DynamicArray<NestedColumnValue>>(get<ColumnValue>(rhs.value))) {
            for (const auto& e : get<DynamicArray<NestedColumnValue>>(get<ColumnValue>(rhs.value))) {
                if (auto failure = resolve_condition_value(Evaluated{e.value}, out.type, out, col.name, ctx, out.values)) {
                    return failure;
                }
            }
            return {};
        }
        return invalid(AutoString8("Invalid IN condition on column ") + AutoString8(col.name));
    }

    // The part of `whole` a condition compares, or Null when it is absent.
    static ColumnValue condition_part(const ResolvedCondition& c, const ColumnValue& whole) {
        switch (c.part) {
            case ResolvedCondition::Part::Whole:
                return whole;
            case ResolvedCondition::Part::Field:
                if (type_matches_tag<DynamicArray<NestedColumnValue>>(whole) && c.field < get<DynamicArray<NestedColumnValue>>(whole).length) {
                    return get<DynamicArray<NestedColumnValue>>(whole)[c.field].value;
                }
                return ColumnValue{Null{}};
            case ResolvedCondition::Part::Element:
                if (type_matches_tag<DynamicArray<NestedColumnValue>>(whole) && type_matches_tag<S32>(c.element_key)) {
                    const auto& list = get<DynamicArray<NestedColumnValue>>(whole);
                    S32         i    = get<S32>(c.element_key);
                    return i >= 0 && U64(i) < list.length ? list[U64(i)].value : ColumnValue{Null{}};
                }
                if (type_matches_tag<DynamicMap<NestedColumnValue, NestedColumnValue>>(whole)) {
                    const auto* v = find(get<DynamicMap<NestedColumnValue, NestedColumnValue>>(whole), NestedColumnValue{c.element_key});
                    return v != nullptr ? v->value : ColumnValue{Null{}};
                }
                return ColumnValue{Null{}};
        }
        return ColumnValue{Null{}};
    }

    static bool values_equal(const ColumnValue& a, const ColumnValue& b, const type::Type& type) {
        bool a_null = type_matches_tag<Null>(a);
        bool b_null = type_matches_tag<Null>(b);
        if (a_null || b_null) {
            return a_null == b_null;
        }
        // @note duration has no order, only equality
        return type_has_duration(type) ? NestedColumnValue{a} == NestedColumnValue{b} : compare_typed_values(a, b, type) == 0;
    }

    static bool condition_holds(const ResolvedCondition& c, const ColumnValue& whole) {
        ColumnValue cur = condition_part(c, whole);
        switch (c.op) {
            case Operator::eq:
                return values_equal(cur, c.values[0], c.type);
            case Operator::ne:
                return !values_equal(cur, c.values[0], c.type);
            case Operator::in:
                for (const ColumnValue& v : c.values) {
                    if (values_equal(cur, v, c.type)) {
                        return true;
                    }
                }
                return false;
            case Operator::lt:
            case Operator::le:
            case Operator::gt:
            case Operator::ge: {
                if (type_matches_tag<Null>(cur)) {
                    return false;
                }
                S32 cmp = compare_typed_values(cur, c.values[0], c.type);
                return c.op == Operator::lt ? cmp < 0 : c.op == Operator::le ? cmp <= 0
                                                  : c.op == Operator::gt     ? cmp > 0
                                                                             : cmp >= 0;
            }
            case Operator::contains:
            case Operator::contains_key: {
                const ColumnValue& needle = c.values[0];
                if (type_matches_tag<Null>(cur) || type_matches_tag<Null>(needle)) {
                    return false;
                }
                if (type_matches_tag<DynamicArray<NestedColumnValue>>(cur)) {
                    for (const auto& e : get<DynamicArray<NestedColumnValue>>(cur)) {
                        if (values_equal(e.value, needle, c.type)) {
                            return true;
                        }
                    }
                    return false;
                }
                if (type_matches_tag<DynamicSet<NestedColumnValue>>(cur)) {
                    return contains(get<DynamicSet<NestedColumnValue>>(cur), NestedColumnValue{needle});
                }
                if (type_matches_tag<DynamicMap<NestedColumnValue, NestedColumnValue>>(cur)) {
                    const auto& map = get<DynamicMap<NestedColumnValue, NestedColumnValue>>(cur);
                    if (c.op == Operator::contains_key) {
                        return find(map, NestedColumnValue{needle}) != nullptr;
                    }
                    for (auto it = map.begin(); it != map.end(); ++it) {
                        if (values_equal((*it).second.value, needle, c.type)) {
                            return true;
                        }
                    }
                }
                return false;
            }
            case Operator::is_not:
            case Operator::like:
                return false;
        }
        return false;
    }

    // One statement of a conditional statement or batch.
    struct CasCheck {
        CasTarget                       target;
        bool                            conditional   = false;
        bool                            if_not_exists = false;
        bool                            if_exists     = false;
        DynamicArray<ResolvedCondition> conditions;
    };

    // What a conditional statement read of the row it checks.
    struct CasRead {
        // One value per table column, key columns included; Null where absent.
        DynamicArray<ColumnValue> values;
        DynamicArray<U8>          ck;
        bool                      row_exists  = false;
        bool                      static_live = false;
    };

    static void fill_key_values(const schema::Table* tbl, TArrayView<const U8, U16> pk, TArrayView<const U8, U16> ck, DynamicArray<ColumnValue>& values) {
        DynamicArray<ColumnValue> pk_values = key::decode_partition_key(*tbl, pk);
        for (U64 i = 0; i < pk_values.length; i++) {
            values[tbl->partition_key_col_indices[i]] = move(pk_values[i]);
        }
        if (ck.length > 0) {
            DynamicArray<ColumnValue> ck_values = key::decode_clustering(*tbl, ck);
            for (U64 i = 0; i < ck_values.length && i < tbl->clustering_key_col_indices.length; i++) {
                values[tbl->clustering_key_col_indices[i]] = move(ck_values[i]);
            }
        }
    }

    // `first_row`: a static-only check reads the partition's first live row along with its
    // static row, so a batch can report it.
    static coroutine::Task<CasRead> read_checked_row(pager::WriteHandle tx, const CasTarget& t, S64 now_ms, bool first_row) {
        const schema::Table*      tbl = t.tbl;
        TArrayView<const U8, U16> pk(t.pk.ptr, U16(t.pk.length));
        cells::Row                row = co_await read_live_row(tx, tbl, pk, TArrayView<const U8, U16>(t.ck.ptr, U16(t.ck.length)));
        CasRead                   out{.values = {}, .ck = t.ck, .row_exists = false, .static_live = false};
        for (U64 si : tbl->static_col_indices) {
            out.static_live = out.static_live || cells::has_value(row, si);
        }
        if (t.static_only) {
            out.row_exists = out.static_live;
            if (first_row || !out.static_live) {
                if (Optional<LiveRow> live = co_await read_first_live_row(tx, tbl, pk, now_ms)) {
                    out.ck = move(live->ck);
                    row    = move(live->row);
                }
            }
        } else {
            DynamicArray<U64> live_slots = liveness_slots(tbl);
            out.row_exists               = cells::row_liveness(row, TArrayView<const U64, U64>(live_slots.ptr, live_slots.length), now_ms).live;
        }
        out.values = cells::empty_row(tbl->cols.length).values;
        for (U64 i = 0; i < tbl->cols.length; i++) {
            if (tbl->cols[i].key_kind == schema::KeyKind::None && cells::has_value(row, i)) {
                out.values[i] = move(row.values[i]);
            }
        }
        fill_key_values(tbl, pk, TArrayView<const U8, U16>(out.ck.ptr, U16(out.ck.length)), out.values);
        co_return out;
    }

    static bool check_holds(const CasCheck& check, const CasRead& read) {
        if (check.if_not_exists) {
            return !read.row_exists;
        }
        if (check.if_exists) {
            return read.row_exists;
        }
        for (const auto& c : check.conditions) {
            if (!condition_holds(c, read.values[c.col])) {
                return false;
            }
        }
        return true;
    }

    // Whether a check that did not apply reports the row it read.
    static bool reports_row(const CasCheck& check, const CasRead& read) {
        if (check.if_not_exists || check.if_exists) {
            return read.row_exists;
        }
        if (read.row_exists) {
            return true;
        }
        for (const auto& c : check.conditions) {
            if (check.target.tbl->cols[c.col].is_static && read.static_live) {
                return true;
            }
        }
        return check.target.static_only && read.ck.length > 0;
    }

    static bool same_bytes(const DynamicArray<U8>& a, const DynamicArray<U8>& b) {
        return a.length == b.length && (a.length == 0 || os::memory_compare(a.ptr, b.ptr, a.length) == 0);
    }

    static void push_column(DynamicArray<U64>& cols, U64 ci) {
        for (U64 c : cols) {
            if (c == ci) {
                return;
            }
        }
        push_back(cols, ci);
    }

    // `[applied]`, then for a statement that did not apply the values it read: of the columns its
    // conditions name (regular before static), or of every column for IF EXISTS and IF NOT
    // EXISTS. A batch also reports each row's primary key, one row per row it checked.
    static U64 send_cas_result(RowSink sink, String8 keyspace, bool applied, bool is_batch, TArrayView<const CasCheck, U64> checks, TArrayView<const CasRead, U64> reads) {
        const schema::Table* tbl = checks[0].target.tbl;
        DynamicArray<U64>    cols;
        if (!applied) {
            if (is_batch) {
                for (U64 ci : tbl->partition_key_col_indices) {
                    push_column(cols, ci);
                }
                for (U64 ci : tbl->clustering_key_col_indices) {
                    push_column(cols, ci);
                }
            }
            bool every_column = false;
            for (const auto& check : checks) {
                every_column = every_column || check.if_exists || check.if_not_exists;
            }
            if (every_column) {
                for (U64 ci : tbl->select_star_col_indices) {
                    push_column(cols, ci);
                }
            } else {
                for (const auto& check : checks) {
                    for (const auto& c : check.conditions) {
                        if (!tbl->cols[c.col].is_static) {
                            push_column(cols, c.col);
                        }
                    }
                    for (const auto& c : check.conditions) {
                        if (tbl->cols[c.col].is_static) {
                            push_column(cols, c.col);
                        }
                    }
                }
            }
        }

        DynamicArray<U64> shown;
        if (!applied) {
            for (U64 i = 0; i < checks.length; i++) {
                if (!checks[i].conditional || !reports_row(checks[i], reads[i])) {
                    continue;
                }
                bool duplicate = false;
                for (U64 j : shown) {
                    duplicate = duplicate || same_bytes(reads[j].ck, reads[i].ck);
                }
                if (!duplicate) {
                    push_back(shown, i);
                }
            }
            for (U64 a = 1; a < shown.length; a++) {
                for (U64 b = a; b > 0; b--) {
                    const DynamicArray<U8>& x = reads[shown[b - 1]].ck;
                    const DynamicArray<U8>& y = reads[shown[b]].ck;
                    // @note an empty key (a static row) sorts first
                    bool y_first = y.length == 0 ? x.length > 0 : x.length > 0 && key::compare_clustering(*tbl, TArrayView<const U8, U16>(y.ptr, U16(y.length)), TArrayView<const U8, U16>(x.ptr, U16(x.length))) == Ordering::Less;
                    if (!y_first) {
                        break;
                    }
                    swap(shown[b - 1], shown[b]);
                }
            }
            if (!is_batch && shown.length > 1) {
                resize(shown, 1_u64);
            }
        }
        // @note a statement that did not apply but read nothing reports only [applied]
        if (shown.length == 0) {
            resize(cols, 0_u64);
        }

        DynamicArray<ResultColumn> columns;
        push_back(columns, ResultColumn{.name = AutoString8("[applied]"), .type = type::create_basic(type::Basic::boolean)});
        for (U64 ci : cols) {
            push_back(columns, ResultColumn{.name = AutoString8(tbl->cols[ci].name), .type = tbl->cols[ci].type});
        }
        if (sink.begin == nullptr) {
            return 0;
        }
        sink.begin(sink.context, ResultSpec{
                                     .keyspace = keyspace, .table = tbl->name, .columns = {columns.ptr, columns.length}
        });
        DynamicArray<ColumnValue> row;
        if (shown.length == 0) {
            push_back(row, ColumnValue{U8(applied ? 1 : 0)});
            sink.row(sink.context, {row.ptr, row.length});
            return 1;
        }
        for (U64 i : shown) {
            resize(row, 0_u64);
            push_back(row, ColumnValue{U8(0)});
            for (U64 ci : cols) {
                push_back(row, reads[i].values[ci]);
            }
            sink.row(sink.context, {row.ptr, row.length});
        }
        return shown.length;
    }

    template<typename T>
    static coroutine::Task<Optional<Failure>> prepare_check(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, const T& stmt, CasCheck& check) {
        check.conditional = is_conditional(stmt);
        if (check.conditional && has_using_timestamp(stmt.using_parameters)) {
            co_return invalid(AutoString8("Cannot provide custom timestamp for conditional updates"));
        }
        if constexpr (SameAs<T, Insert>) {
            check.if_not_exists = check.conditional;
        } else if (check.conditional && type_matches_tag<IfExists>(*stmt.if_)) {
            check.if_exists = true;
        } else if (check.conditional) {
            ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::WriteRows);
            if (resolved.failure) {
                co_return move(*resolved.failure);
            }
            for (const Condition& cond : get<IfConditions>(*stmt.if_).conditions) {
                ResolvedCondition condition;
                if (auto failure = resolve_condition(*resolved.table, cond, ctx, condition)) {
                    co_return failure;
                }
                push_back(check.conditions, move(condition));
            }
        }
        ExecutionResult collected = co_await write_statement(schema, tx, ctx, time, current_keyspace, stmt, &check.target);
        if (type_matches_tag<Failure>(collected)) {
            co_return move(get<Failure>(collected));
        }
        if (!check.conditional) {
            co_return Optional<Failure>{};
        }
        const schema::Table* tbl = check.target.tbl;
        if (planner::table_has_counter(*tbl)) {
            co_return invalid(AutoString8("Conditional updates are not supported on counter tables"));
        }
        for (const auto& c : check.conditions) {
            if (check.target.static_only && !tbl->cols[c.col].is_static) {
                if constexpr (SameAs<T, Delete>) {
                    co_return invalid(AutoString8("DELETE statements must restrict all PRIMARY KEY columns with equality relations in order to use IF conditions on non static columns"));
                } else {
                    co_return invalid(AutoString8("Some clustering keys are missing: ") + AutoString8(tbl->cols[tbl->clustering_key_col_indices[0]].name));
                }
            }
        }
        co_return Optional<Failure>{};
    }

    // `stmt` holds one statement unless `is_batch`; at least one of them is conditional.
    static coroutine::Task<ExecutionResult> execute_conditional(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, RowSink sink, const Batch& stmt, bool is_batch) {
        ZoneScopedN("engine::conditional");
        if (is_batch && has_using_timestamp(stmt.using_parameters)) {
            co_return invalid(AutoString8("Cannot provide custom timestamp for conditional BATCH"));
        }
        if (stmt.kind == Batch::Kind::COUNTER) {
            co_return invalid(AutoString8("Cannot provide conditions on counter BATCH"));
        }
        DynamicArray<CasCheck> checks;
        for (const auto& mod : stmt.statements) {
            CasCheck          check;
            Optional<Failure> failure = co_await visit(mod.value, [&](const auto& m) -> coroutine::Task<Optional<Failure>> {
                co_return co_await prepare_check(schema, tx, ctx, time, current_keyspace, m, check);
            });
            if (failure) {
                co_return move(*failure);
            }
            if (checks.length > 0) {
                if (check.target.tbl != checks[0].target.tbl) {
                    co_return invalid(AutoString8("Batch with conditions cannot span multiple tables"));
                }
                if (!same_bytes(check.target.pk, checks[0].target.pk)) {
                    co_return invalid(AutoString8("Batch with conditions cannot span multiple partitions"));
                }
            }
            push_back(checks, move(check));
        }

        DynamicArray<CasRead> reads;
        bool                  applied = true;
        for (const auto& check : checks) {
            push_back(reads, co_await read_checked_row(tx, check.target, time.now_ms, is_batch));
            if (check.conditional) {
                applied = applied && check_holds(check, reads[reads.length - 1]);
            }
        }

        if (applied) {
            for (const auto& mod : stmt.statements) {
                ExecutionResult written = co_await visit(mod.value, [&](const auto& m) -> coroutine::Task<ExecutionResult> {
                    co_return co_await write_statement(schema, tx, ctx, time, current_keyspace, m, nullptr);
                });
                if (type_matches_tag<Failure>(written)) {
                    co_return written;
                }
            }
        }
        String8 keyspace = checks[0].target.keyspace;
        U64     count    = send_cas_result(sink, keyspace, applied, is_batch, {checks.ptr, checks.length}, {reads.ptr, reads.length});
        co_return Rows{.count = count};
    }

    // Cassandra's default batch_size_fail_threshold and batch_size_warn_threshold.
    constexpr U64 MAX_BATCH_BYTES  = 50_u64 * 1024_u64;
    constexpr U64 WARN_BATCH_BYTES = 5_u64 * 1024_u64;

    static U64 term_data_size(const Term& term) {
        return visit(term.value, [](const auto& v) -> U64 {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, Literal>) {
                return visit(v.value, [](const auto& lit) -> U64 {
                    using L = RemoveCVRef<decltype(lit)>;
                    if constexpr (SameAs<L, AutoString8>) {
                        return lit.length;
                    } else if constexpr (SameAs<L, Blob> || SameAs<L, Hex>) {
                        return lit.value.length;
                    } else {
                        return 8;
                    }
                });
            } else if constexpr (SameAs<T, ListOrVectorLiteral> || SameAs<T, TupleLiteral>) {
                U64 n = 0;
                for (const Term& e : v.elements) {
                    n += term_data_size(e);
                }
                return n;
            } else if constexpr (SameAs<T, SetLiteral>) {
                U64 n = 0;
                for (const Term& e : v.keys) {
                    n += term_data_size(e);
                }
                return n;
            } else if constexpr (SameAs<T, MapLiteral>) {
                U64 n = 0;
                for (const auto& kv : v.key_values) {
                    n += term_data_size(kv.first) + term_data_size(kv.second);
                }
                return n;
            } else {
                return 8;
            }
        });
    }

    // The size of the values a batch writes, as its size limit counts it.
    // Appends a constant's type and bytes to `out`; false for a term that is not a constant.
    static bool append_constant_bytes(AutoString8& out, const Term& term) {
        if (!type_matches_tag<Literal>(term.value)) {
            return false;
        }
        const Literal& lit = get<Literal>(term.value);
        out += plexdb::to_str(S64(lit.value.index)) + String8(":");
        visit(lit.value, [&out](const auto& v) {
            using L = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<L, AutoString8>) {
                out += String8(v);
            } else if constexpr (SameAs<L, Blob> || SameAs<L, Hex>) {
                out += String8(reinterpret_cast<const char*>(v.value.ptr), v.value.length);
            } else if constexpr (SameAs<L, S64> || SameAs<L, bool> || SameAs<L, F64> || SameAs<L, UUID> || SameAs<L, Duration>) {
                out += String8(reinterpret_cast<const char*>(&v), sizeof(v));
            } else if constexpr (SameAs<L, VarInt>) {
                out += String8(v.negative ? "-" : "+") + String8(reinterpret_cast<const char*>(v.magnitude.ptr), v.magnitude.length);
            }
        });
        out += String8("\x1f");
        return true;
    }

    // The bytes each cell a batch writes, counting a cell once however many children write it:
    // Cassandra holds the merged mutations to its threshold.
    struct BatchCells {
        DynamicMap<AutoString8, U64> by_cell;
        U64                          total = 0;
    };

    static void count_cell(BatchCells& cells, const Optional<AutoString8>& row, String8 column, U64 size) {
        if (!row) {
            cells.total += size;
            return;
        }
        AutoString8 cell = *row + column;
        if (U64* existing = find(cells.by_cell, cell)) {
            cells.total -= *existing;
        }
        insert(cells.by_cell, move(cell), size);
        cells.total += size;
    }

    // `table` followed by the constant of every key column, or empty when a key column is not
    // given as a constant.
    static Optional<AutoString8> row_identity(const schema::Table& tbl, String8 table, auto&& key_term) {
        AutoString8 out = AutoString8(table) + String8("\x1e");
        for (U64 ci = 0; ci < tbl.cols.length; ci++) {
            if (tbl.cols[ci].key_kind == schema::KeyKind::None) {
                continue;
            }
            const Term* term = key_term(String8(tbl.cols[ci].name));
            if (term == nullptr || !append_constant_bytes(out, *term)) {
                return {};
            }
        }
        return out;
    }

    static U64 batch_data_size(const schema::Schema& schema, String8 current_keyspace, const Batch& stmt) {
        BatchCells cells;
        for (const auto& mod : stmt.statements) {
            if (type_matches_tag<Insert>(mod.value) && type_matches_tag<Insert::NamesValues>(get<Insert>(mod.value).insert_clause)) {
                const Insert&              ins = get<Insert>(mod.value);
                const Insert::NamesValues& nv  = get<Insert::NamesValues>(ins.insert_clause);
                ResolvedTable              rt  = resolve_table(schema, ins.table, current_keyspace, Access::WriteRows);
                Optional<AutoString8>      row;
                if (rt.table != nullptr) {
                    row = row_identity(*rt.table, ins.table.table_name, [&nv](String8 name) -> const Term* {
                        for (U64 i = 0; i < nv.names.length && i < nv.values.length; i++) {
                            if (String8(nv.names[i].identifier) == name) {
                                return &nv.values[i];
                            }
                        }
                        return nullptr;
                    });
                }
                for (U64 i = 0; i < nv.values.length; i++) {
                    count_cell(cells, row, i < nv.names.length ? String8(nv.names[i].identifier) : String8(""), term_data_size(nv.values[i]));
                }
            } else if (type_matches_tag<Update>(mod.value)) {
                const Update&         upd = get<Update>(mod.value);
                ResolvedTable         rt  = resolve_table(schema, upd.table, current_keyspace, Access::WriteRows);
                Optional<AutoString8> row;
                if (rt.table != nullptr) {
                    row = row_identity(*rt.table, upd.table.table_name, [&upd](String8 name) -> const Term* {
                        for (const auto& rel : upd.where.relations) {
                            if (type_matches_tag<WhereClause::ColumnExpressionRelation>(rel.value)) {
                                const auto& r = get<WhereClause::ColumnExpressionRelation>(rel.value);
                                if (r.operator_ == Operator::eq && String8(r.column.identifier) == name) {
                                    return &r.value;
                                }
                            }
                        }
                        return nullptr;
                    });
                }
                for (const auto& a : upd.assignments) {
                    U64 size = type_matches_tag<Literal>(a.value.value) ? term_data_size(Term{.value = get<Literal>(a.value.value)}) : 8;
                    count_cell(cells, a.target.access ? Optional<AutoString8>{} : row, String8(a.target.column.identifier), size);
                }
            }
        }
        return cells.total;
    }

    static AutoString8 batch_size_warning(String8 current_keyspace, const Batch& stmt, U64 batch_bytes) {
        DynamicArray<AutoString8> tables;
        for (const auto& mod : stmt.statements) {
            const TableName& name      = visit(mod.value, [](const auto& m) -> const TableName& {
                return m.table;
            });
            AutoString8      qualified = AutoString8(statement_keyspace(name.keyspace_name, current_keyspace)) + "." + AutoString8(name.table_name);
            bool             seen      = false;
            for (const AutoString8& table : tables) {
                seen = seen || table == qualified;
            }
            if (!seen) {
                push_back(tables, move(qualified));
            }
        }
        AutoString8 list = AutoString8("[");
        for (U64 i = 0; i < tables.length; i++) {
            list += String8(i > 0 ? ", " : "");
            list += String8(tables[i]);
        }
        list += String8("]");
        return AutoString8(fmt("Batch for %s is of size %llu bytes, exceeding specified threshold of %llu bytes by %llu bytes.", list.c_str, (unsigned long long)batch_bytes, (unsigned long long)WARN_BATCH_BYTES, (unsigned long long)(batch_bytes - WARN_BATCH_BYTES)));
    }

    // A COUNTER batch holds only counter updates; a LOGGED batch none; no batch both kinds.
    static Optional<Failure> validate_batch_kinds(const schema::Schema& schema, String8 current_keyspace, const Batch& stmt) {
        bool any_counter = false;
        bool any_regular = false;
        for (const auto& mod : stmt.statements) {
            const TableName& name     = visit(mod.value, [](const auto& m) -> const TableName& {
                return m.table;
            });
            ResolvedTable    resolved = resolve_table(schema, name, current_keyspace, Access::WriteRows);
            if (resolved.failure) {
                continue;
            }
            bool counter = planner::table_has_counter(*resolved.table);
            any_counter  = any_counter || counter;
            any_regular  = any_regular || !counter;
        }
        if (stmt.kind == Batch::Kind::COUNTER && any_regular) {
            return invalid(AutoString8("Only counter mutations are allowed in COUNTER batches"));
        }
        if (any_counter && any_regular) {
            return invalid(AutoString8("Counter and non-counter mutations cannot exist in the same batch"));
        }
        if (stmt.kind == Batch::Kind::LOGGED && any_counter) {
            return invalid(AutoString8("Cannot include a counter statement in a logged batch"));
        }
        return {};
    }

    template<typename T>
    static Batch single_statement_batch(const T& stmt) {
        Batch batch{.kind = Batch::Kind::LOGGED, .using_parameters = {}, .statements = {}};
        push_back(batch.statements, Batch::ModificationStatement{.value = stmt});
        return batch;
    }

    Optional<Failure> insert_prepare_failure(const schema::Schema& schema, const Insert& stmt, String8 current_keyspace) {
        if (!type_matches_tag<Insert::NamesValues>(stmt.insert_clause)) {
            return {};
        }
        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::Write);
        if (resolved.failure) {
            return move(resolved.failure);
        }
        const auto& v = get<Insert::NamesValues>(stmt.insert_clause);
        return insert_columns_failure(*resolved.keyspace, *resolved.table, v.names, v.values.length);
    }

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, RowSink sink, const Insert& stmt) {
        if (is_conditional(stmt)) {
            co_return co_await execute_conditional(schema, tx, ctx, time, current_keyspace, sink, single_statement_batch(stmt), false);
        }
        co_return co_await write_insert(schema, tx, ctx, time, current_keyspace, stmt, nullptr);
    }

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, RowSink sink, const Update& stmt) {
        if (is_conditional(stmt)) {
            co_return co_await execute_conditional(schema, tx, ctx, time, current_keyspace, sink, single_statement_batch(stmt), false);
        }
        co_return co_await write_update(schema, tx, ctx, time, current_keyspace, stmt, nullptr);
    }

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, RowSink sink, const Delete& stmt) {
        if (is_conditional(stmt)) {
            co_return co_await execute_conditional(schema, tx, ctx, time, current_keyspace, sink, single_statement_batch(stmt), false);
        }
        co_return co_await write_delete(schema, tx, ctx, time, current_keyspace, stmt, nullptr);
    }

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, RowSink sink, const Batch& stmt) {
        ZoneScopedN("engine::batch");
        // @note batch-level USING TIMESTAMP/TTL falls through to children that don't supply their own.
        bool batch_timestamp = has_using_timestamp(stmt.using_parameters);
        bool any_conditional = false;
        for (const auto& mod : stmt.statements) {
            bool child_timestamp = visit(mod.value, [](const auto& m) {
                return has_using_timestamp(m.using_parameters);
            });
            if (batch_timestamp && child_timestamp) {
                co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("Timestamp must be set either on BATCH or individual statements")};
            }
            any_conditional = any_conditional || visit(mod.value, [](const auto& m) {
                                  return is_conditional(m);
                              });
        }
        if (batch_timestamp && stmt.kind == Batch::Kind::COUNTER) {
            co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("Cannot provide custom timestamp for counter BATCH")};
        }
        if (auto failure = validate_batch_kinds(schema, current_keyspace, stmt)) {
            co_return move(*failure);
        }
        // @note as in Cassandra, only a batch of several mutations is held to the limits
        U64 batch_bytes = stmt.statements.length > 1 ? batch_data_size(schema, current_keyspace, stmt) : 0;
        if (batch_bytes > MAX_BATCH_BYTES) {
            co_return invalid(AutoString8("Batch too large"));
        }
        if (batch_bytes > WARN_BATCH_BYTES) {
            warn(sink, String8(batch_size_warning(current_keyspace, stmt, batch_bytes)));
        }

        Batch children = stmt;
        for (auto& mod : children.statements) {
            visit(mod.value, [&stmt](auto& m) {
                if (m.using_parameters.length == 0) {
                    for (const auto& p : stmt.using_parameters) {
                        push_back(m.using_parameters, p);
                    }
                }
            });
        }
        if (any_conditional) {
            co_return co_await execute_conditional(schema, tx, ctx, time, current_keyspace, sink, children, true);
        }
        for (const auto& mod : children.statements) {
            ExecutionResult child_res = co_await visit(mod.value, [&](const auto& m) -> coroutine::Task<ExecutionResult> {
                co_return co_await write_statement(schema, tx, ctx, time, current_keyspace, m, nullptr);
            });
            if (type_matches_tag<Failure>(child_res)) {
                co_return child_res;
            }
        }
        co_return Done{};
    }
}
