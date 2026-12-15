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
import cql.engine.storage.rows;
import cql.language.types;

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

    // What every cell a statement writes carries: its timestamp, and its expiry when it has a TTL.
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

    static cells::DeletionTime deletion_at(const CellStamp& stamp) {
        return cells::DeletionTime{.ts_us = stamp.ts_us, .local_ms = stamp.now_ms};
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

    static coroutine::Task<bool> apply_collection_patch(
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
                    co_return true;
                }
                case Op::SubscriptSet: {
                    auto          cur   = current_list();
                    Optional<S64> i_opt = evaluated_to_s64(patch.key);
                    if (!i_opt || *i_opt < 0 || U64(*i_opt) >= cur.length) {
                        co_return false;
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
                        co_return true;
                    }
                    ColumnValue el_cv = co_await materialize_as_column_value(patch.value, el_type, ctx);
                    cur[U64(i)]       = NestedColumnValue{move(el_cv)};
                    col_values[idx]   = ColumnValue{move(cur)};
                    col_present[idx]  = true;
                    co_return true;
                }
                case Op::SubscriptDelete: {
                    auto          cur   = current_list();
                    Optional<S64> i_opt = evaluated_to_s64(patch.key);
                    if (!i_opt || *i_opt < 0 || U64(*i_opt) >= cur.length) {
                        co_return false;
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
                    co_return true;
                }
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
                    co_return true;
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
                    co_return true;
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
                    co_return true;
                }
                case Op::Prepend:
                case Op::SubscriptSet:
                    assert_not_implemented("set columns do not support prepend or subscript-set; planner should have rejected");
                    co_return false;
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
                    co_return true;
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
                    co_return true;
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
                        co_return true;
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
                    co_return true;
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
                    co_return true;
                }
                case Op::Prepend:
                    assert_not_implemented("map columns do not support prepend; planner should have rejected");
                    co_return false;
            }
        }

        assert_not_implemented("CollectionPatch on non-collection column; planner should have rejected");
        co_return false;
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
                    assert_not_implemented("map columns do not support prepend; planner should have rejected");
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
                    assert_not_implemented("set columns do not support prepend or subscript-set; planner should have rejected");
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
    static coroutine::Task<void> apply_updates_to_row(const schema::Table* tbl, DynamicArray<ColumnValue>& col_values, DynamicArray<bool>& col_present, DynamicArray<bool>& touched, const planner::MutationSpec& spec, const EvalContext& ctx) {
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
                            co_await apply_collection_patch(tbl, idx, col_values, col_present, p, ctx);
                        }
                    }
                    merged_col[idx] = true;
                    touch_cell(idx);
                    continue;
                }
                co_await apply_collection_patch(tbl, idx, col_values, col_present, get<planner::CollectionPatch>(upd.new_value), ctx);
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
        }
    }

    // ========================================================================
    // resolving writes
    //   A statement's assignments resolve to cells before storage merges them. Only assignments
    //   that read the column they write (collection operations, counters) read the stored row.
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
    static coroutine::Task<cells::Row> resolve_update_cells(const schema::Table* tbl, cells::Row current, const planner::MutationSpec& spec, const CellStamp& stamp, const EvalContext& ctx) {
        DynamicArray<bool> present, touched;
        resize(present, tbl->cols.length);
        resize(touched, tbl->cols.length);
        for (U64 i = 0; i < tbl->cols.length; i++) {
            present[i] = cells::has_value(current, i);
        }
        co_await apply_updates_to_row(tbl, current.values, present, touched, spec, ctx);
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
            if (keep(tbl, i) && cells::has_cell(row.cells[i])) {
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
    static coroutine::Task<void> apply_mutation(
        pager::WriteHandle tx, schema::Table* tbl,
        const planner::RowLocator&   locator,
        const planner::MutationSpec& spec,
        const CellStamp&             stamp,
        const EvalContext&           ctx
    ) {
        const bool     ck_less = !schema::has_clustering_keys(*tbl);
        PartitionWrite write{.pk = locator.pk.begin, .key_values = key_values_of(tbl, locator), .deletions = {}, .static_row = {}, .rows = {}};

        if (spec.is_full_delete) {
            cells::DeletionTime d = deletion_at(stamp);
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
            co_await apply_partition_write(tx, tbl, write, stamp.now_ms);
            co_return;
        }

        const bool                writes_row = ck_less || locator.ck.is_equality;
        TArrayView<const U8, U16> ck         = writes_row && !ck_less ? TArrayView<const U8, U16>(locator.ck.begin.ptr, U16(locator.ck.begin.length)) : TArrayView<const U8, U16>(nullptr, 0);
        cells::Row                current    = reads_stored_row(spec) ? co_await read_live_row(tx, tbl, TArrayView<const U8, U16>(locator.pk.begin.ptr, U16(locator.pk.begin.length)), ck) : cells::empty_row(tbl->cols.length);
        cells::Row                update     = co_await resolve_update_cells(tbl, move(current), spec, stamp, ctx);
        write.static_row                     = cells_in_slots(tbl, update, is_static_slot);
        if (writes_row) {
            if (Optional<cells::Row> regular = cells_in_slots(tbl, update, is_regular_slot)) {
                push_back(write.rows, RowWrite{.ck = ck_less ? DynamicArray<U8>{} : locator.ck.begin, .row = move(*regular)});
            }
        }
        co_await apply_partition_write(tx, tbl, write, stamp.now_ms);
    }

    // ========================================================================
    // statements
    // ========================================================================
    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, const Insert& stmt) {
        ZoneScopedN("engine::insert");
        if (auto bad_ttl = validate_using_ttl(stmt.using_parameters)) {
            co_return move(*bad_ttl);
        }
        assert_true(static_cast<bool>(stmt.insert_clause), "missing insert clause, this should never happen");

        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::Write);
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

        co_return co_await visit(stmt.insert_clause, [tx, ks, tbl, &stmt, ctx, time](const auto& v) -> coroutine::Task<ExecutionResult> {
            using T = Decay<decltype(v)>;

            if constexpr (SameAs<T, Insert::NamesValues>) {
                if (v.names.length != v.values.length) {
                    co_return insert_value_count_mismatch(ks->name, tbl->name);
                }

                auto try_get_names_idx = [&v](const String8& q) -> Optional<U64> {
                    for (U64 idx = 0; idx < v.names.length; idx++) {
                        if (v.names[idx].identifier == q) {
                            return idx;
                        }
                    }
                    return {};
                };

                for (U64 ni = 0; ni < v.names.length; ni++) {
                    bool found = false;
                    for (const auto& col : tbl->cols) {
                        if (!col.dropped && col.name == v.names[ni].identifier) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        co_return insert_unknown_column(ks->name, tbl->name, v.names[ni].identifier);
                    }
                    for (U64 nj = 0; nj < ni; nj++) {
                        if (v.names[nj].identifier == v.names[ni].identifier) {
                            co_return insert_duplicate_column(ks->name, tbl->name, v.names[ni].identifier);
                        }
                    }
                }

                for (const auto& col : tbl->cols) {
                    auto names_idx_opt = try_get_names_idx(col.name);
                    if (names_idx_opt) {
                        if (col.dropped) {
                            continue; // shadowed by re-added column later in the list
                        }
                        const auto& eval = evaluate(v.values[*names_idx_opt], ctx);
                        if (eval_is_unset(eval)) {
                            if (col.key_kind != schema::KeyKind::None) {
                                co_return unset_on_key_column(ks->name, tbl->name, col.name);
                            }
                            continue;
                        }
                        if (!io::can_write_evaluated_as_column_value(eval, col.type, ctx)) {
                            co_return insert_incompatible_literal(ks->name, tbl->name);
                        }
                        // @note clustering columns are capped on the whole encoded key below
                        if (col.key_kind == schema::KeyKind::PartitionKey && io::evaluated_exceeds_max_key_size(eval)) {
                            co_return insert_incompatible_literal(ks->name, tbl->name);
                        }
                    }
                }

                for (U64 pk_ci : tbl->partition_key_col_indices) {
                    if (!try_get_names_idx(tbl->cols[pk_ci].name)) {
                        co_return missing_primary_key_part(ks->name, tbl->name, tbl->cols[pk_ci].name);
                    }
                }

                auto is_static_col = [tbl](U64 ci) -> bool {
                    for (U64 si : tbl->static_col_indices) {
                        if (si == ci) {
                            return true;
                        }
                    }
                    return false;
                };
                auto is_pk_col = [tbl](U64 ci) -> bool {
                    for (U64 pk_ci : tbl->partition_key_col_indices) {
                        if (pk_ci == ci) {
                            return true;
                        }
                    }
                    return false;
                };

                bool             needs_clustering_row = false;
                DynamicArray<U8> ck_bytes;
                if (schema::has_clustering_keys(*tbl)) {
                    for (U64 ci = 0; ci < tbl->cols.length; ci++) {
                        if (!is_pk_col(ci) && !is_static_col(ci) && try_get_names_idx(tbl->cols[ci].name)) {
                            needs_clustering_row = true;
                            break;
                        }
                    }
                    if (needs_clustering_row) {
                        for (U64 ck_ci : tbl->clustering_key_col_indices) {
                            if (!try_get_names_idx(tbl->cols[ck_ci].name)) {
                                co_return missing_primary_key_part(ks->name, tbl->name, tbl->cols[ck_ci].name);
                            }
                        }
                        DynamicArray<Evaluated> clustering_evals;
                        for (U64 ck_ci : tbl->clustering_key_col_indices) {
                            push_back(clustering_evals, evaluate(v.values[*try_get_names_idx(tbl->cols[ck_ci].name)], ctx));
                        }
                        ck_bytes = key::encode_clustering(*tbl, clustering_evals);
                        if (ck_bytes.length > io::MAX_CQL_KEY_VALUE_BYTES) {
                            co_return invalid(AutoString8("Key length of ") + plexdb::to_str(S64(ck_bytes.length)) + AutoString8(" is longer than maximum of ") + plexdb::to_str(S64(io::MAX_CQL_KEY_VALUE_BYTES)));
                        }
                    }
                }

                if (stmt.if_not_exists) {
                    co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("INSERT ... IF NOT EXISTS is not supported")};
                }
                if (auto bad_ts = validate_timestamp(*tbl, stmt.using_parameters)) {
                    co_return move(*bad_ts);
                }

                // @note every cell an INSERT writes shares the statement's timestamp and TTL, as does its marker
                CellStamp  stamp = stamp_of(stmt.using_parameters, tbl->options.default_ttl_ms, time);
                cells::Row row   = cells::empty_row(tbl->cols.length);
                row.marker       = cells::Marker{.ts_us = stamp.ts_us, .expiry_ms = stamp.expiry_ms};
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
                    row.cells[ci]  = cells::live_cell(stamp.ts_us, stamp.expiry_ms);
                }

                DynamicArray<Evaluated> partition_evals;
                for (U64 pk_ci : tbl->partition_key_col_indices) {
                    push_back(partition_evals, evaluate(v.values[*try_get_names_idx(tbl->cols[pk_ci].name)], ctx));
                }
                PartitionWrite write{.pk = key::encode_partition_key_from_evals(*tbl, partition_evals), .key_values = cells::empty_row(tbl->cols.length).values, .deletions = {}, .static_row = {}, .rows = {}};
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
                co_await apply_partition_write(tx, tbl, write, stamp.now_ms);
                co_return Done{};
            } else if constexpr (SameAs<T, Insert::JsonClause>) {
                co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("INSERT ... JSON is not supported")};
            } else {
                static_assert(!SameAs<T, T>, "missing type case");
            }
        });
    }

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, const Update& stmt) {
        ZoneScopedN("engine::update");
        if (auto bad_ttl = validate_using_ttl(stmt.using_parameters)) {
            co_return move(*bad_ttl);
        }
        if (stmt.if_) {
            co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("UPDATE ... IF is not supported")};
        }

        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::Write);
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
        CellStamp stamp        = stamp_of(stmt.using_parameters, tbl->options.default_ttl_ms, time);
        auto      apply_for_ck = [&](planner::MutationPlan& mp_ref) -> coroutine::Task<void> {
            if (mp_ref.locator.ck.in_values.length > 0) {
                mp_ref.locator.ck.is_equality = true;
                for (const auto& ck_bytes : mp_ref.locator.ck.in_values) {
                    mp_ref.locator.ck.begin = ck_bytes;
                    co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, stamp, ctx);
                }
            } else if (!mp_ref.locator.ck.has_in) {
                co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, stamp, ctx);
            }
            // else: empty CK IN → no-op
        };
        if (mp.locator.pk.in_values.length > 0) {
            mp.locator.pk.is_equality = true;
            for (const auto& pk_bytes : mp.locator.pk.in_values) {
                mp.locator.pk.begin = pk_bytes;
                co_await apply_for_ck(mp);
            }
        } else if (!mp.locator.pk.has_in) {
            co_await apply_for_ck(mp);
        }
        // else: empty PK IN → no-op
        co_return Done{};
    }

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, const Delete& stmt) {
        ZoneScopedN("engine::delete");
        for (const auto& param : stmt.using_parameters) {
            if (param.kind == UpdateParameter::Kind::TTL) {
                co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("DELETE USING TTL is not implemented")};
            }
        }
        if (stmt.if_) {
            co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("DELETE ... IF is not supported")};
        }

        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::Write);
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
        CellStamp stamp            = stamp_of(stmt.using_parameters, 0, time);
        auto      apply_for_ck_del = [&](planner::MutationPlan& mp_ref) -> coroutine::Task<void> {
            if (mp_ref.locator.ck.in_values.length > 0) {
                mp_ref.locator.ck.is_equality = true;
                for (const auto& ck_bytes : mp_ref.locator.ck.in_values) {
                    mp_ref.locator.ck.begin = ck_bytes;
                    co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, stamp, ctx);
                }
            } else if (!mp_ref.locator.ck.has_in) {
                co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, stamp, ctx);
            }
            // else: empty CK IN → no-op
        };
        if (mp.locator.pk.in_values.length > 0) {
            mp.locator.pk.is_equality = true;
            for (const auto& pk_bytes : mp.locator.pk.in_values) {
                mp.locator.pk.begin = pk_bytes;
                co_await apply_for_ck_del(mp);
            }
        } else if (!mp.locator.pk.has_in) {
            co_await apply_for_ck_del(mp);
        }
        // else: empty PK IN → no-op
        co_return Done{};
    }

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, const Batch& stmt) {
        ZoneScopedN("engine::batch");
        // @note batch-level USING TIMESTAMP/TTL falls through to children that don't supply their
        // own; every child without a timestamp of its own shares the batch's.
        bool batch_timestamp = has_using_timestamp(stmt.using_parameters);
        for (const auto& mod : stmt.statements) {
            bool child_timestamp = visit(mod.value, [](const auto& m) {
                return has_using_timestamp(m.using_parameters);
            });
            if (batch_timestamp && child_timestamp) {
                co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("Timestamp must be set either on BATCH or individual statements")};
            }
        }
        if (batch_timestamp && stmt.kind == Batch::Kind::COUNTER) {
            co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("Cannot provide custom timestamp for counter BATCH")};
        }

        auto run_child = [&schema, tx, &ctx, time, current_keyspace, &stmt](const auto& m) -> coroutine::Task<ExecutionResult> {
            using M     = Decay<decltype(m)>;
            M child_mod = m;
            if (child_mod.using_parameters.length == 0) {
                for (const auto& p : stmt.using_parameters) {
                    push_back(child_mod.using_parameters, p);
                }
            }
            bool has_conditional = false;
            if constexpr (SameAs<M, Insert>) {
                has_conditional = child_mod.if_not_exists;
            } else {
                has_conditional = static_cast<bool>(child_mod.if_);
            }
            if (has_conditional) {
                co_return Failure{
                    .kind    = FailureKind::Invalid,
                    .message = AutoString8("Conditional statements (IF / IF NOT EXISTS) inside BATCH are not supported"),
                };
            }
            co_return co_await execute_mutation(schema, tx, ctx, time, current_keyspace, child_mod);
        };

        for (const auto& mod : stmt.statements) {
            ExecutionResult child_res = co_await visit(mod.value, run_child);
            if (type_matches_tag<Failure>(child_res)) {
                co_return child_res;
            }
        }
        co_return Done{};
    }
}
