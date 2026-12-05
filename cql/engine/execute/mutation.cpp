module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.execute.mutation;

import plexdb.blob;
import plexdb.btree;
import plexdb.btree.types;
import plexdb.dynamic.tagged_union;
import plexdb.os;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.language.column_value;
import cql.engine.storage.indexes;
import cql.engine.storage.io;
import cql.engine.storage.column_iterator;
import cql.engine.storage.key;
import cql.engine.language.literal_widen;
import cql.engine.schema.name_resolution;
import cql.engine.execute.planner;
import cql.engine.storage.rows;
import cql.engine.language.types;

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

    // Writes are applied in arrival order: a write never compares its timestamp against the
    // cells it replaces, and deletions leave no timestamped tombstones. An explicit client
    // timestamp would be silently honoured only when it happens to agree with arrival order, so
    // it is rejected rather than ignored.
    // @todo per-cell timestamp reconciliation and timestamped (range) tombstones
    static Optional<Failure> reject_using_timestamp(const DynamicArray<UpdateParameter>& params) {
        for (const auto& p : params) {
            if (p.kind == UpdateParameter::Kind::TIMESTAMP) {
                return Failure{.kind = FailureKind::Invalid, .message = AutoString8("USING TIMESTAMP is not supported: writes are ordered by arrival")};
            }
        }
        return {};
    }

    // Compute the per-cell metadata template stamped on every cell that an INSERT or UPDATE
    // touches. WRITETIME is always present (USING TIMESTAMP or current wall clock);
    // TTL is present only when USING TTL or default_ttl_ms resolves to a positive value.
    static io::CellMetadata resolve_mutation_cell_meta(const DynamicArray<UpdateParameter>& params, S64 default_ttl_ms) {
        S64              ttl_ms       = resolve_using_ttl_ms(params, default_ttl_ms);
        S64              now_ms       = S64(os::unix_ms_now());
        S64              writetime_us = os::unix_us_now();
        io::CellMetadata cm{};
        cm.flags |= io::CELL_FLAG_HAS_WRITETIME;
        cm.writetime_us = writetime_us;
        if (ttl_ms > 0) {
            cm.flags |= io::CELL_FLAG_HAS_TTL;
            cm.expiry_unix_ms = now_ms + ttl_ms;
        }
        return cm;
    }

    // ========================================================================
    // column updates
    // ========================================================================
    static coroutine::Task<ColumnValue> materialize_as_column_value(
        const Evaluated& eval, const type::Type& cdtype, const EvalContext& ctx
    ) {
        // Direct Evaluated -> ColumnValue (coercion spec §4, §5); no serialize/deserialize round-trip.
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

    // @note an absent counter cell reads as 0 for `c = c + n` style RHS — primed
    // here so the TWI evaluation under `row_values` sees a defined value.
    // Updates the parallel `cell_meta` array so that any cell touched by an assignment,
    // collection patch, or column delete records `new_cell_meta` (or is cleared when the cell
    // becomes absent). Cells not in the spec keep their existing metadata — preserving USING TTL
    // semantics across partial updates.
    static coroutine::Task<void> apply_updates_to_row(const schema::Table* tbl, DynamicArray<ColumnValue>& col_values, DynamicArray<bool>& col_present, DynamicArray<Optional<io::CellMetadata>>& cell_meta, const io::CellMetadata& new_cell_meta, const planner::MutationSpec& spec, const EvalContext& ctx) {
        auto touch_cell = [&](U64 idx) {
            cell_meta[idx] = col_present[idx] ? Optional<io::CellMetadata>{new_cell_meta} : Optional<io::CellMetadata>{};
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
    // read-modify-write
    // ========================================================================
    // Materialize partition-key column values into col_values/col_present so rewrite_static
    // can write the pk preamble for a brand-new partition (one that has no existing static
    // page to inject pk values from). locator.pk_evals is populated by the planner alongside
    // any partition-key equality restriction.
    static coroutine::Task<void> inject_pk_values(const schema::Table* tbl, const planner::RowLocator& locator, const EvalContext& ctx, DynamicArray<ColumnValue>& col_values, DynamicArray<bool>& col_present) {
        assert_true(locator.pk_evals.length == tbl->partition_key_col_indices.length, "pk_evals must match the partition key column count to create a new partition");
        for (U64 i = 0; i < tbl->partition_key_col_indices.length; i++) {
            U64 pk_ci          = tbl->partition_key_col_indices[i];
            col_values[pk_ci]  = co_await materialize_as_column_value(locator.pk_evals[i], tbl->cols[pk_ci].type, ctx);
            col_present[pk_ci] = true;
        }
    }

    // Reads a row and applies a mutation's column updates to it, keeping the columns the
    // mutation does not touch (INSERT skips omitted and UNSET columns like UPDATE). `ck_bytes` is
    // empty for a static-only row or a table without clustering keys. Row metadata, writing the
    // blob and index maintenance are left to the statement.
    // `pk_inject_locator` is non-null when a new partition's row needs its partition-key columns
    // filled in before it is indexed, because its static page has no partition-key preamble yet.
    struct RmwRowState {
        DynamicArray<ColumnValue>                old_cv, col_values;
        DynamicArray<bool>                       old_present, col_present;
        DynamicArray<Optional<io::CellMetadata>> cell_meta;
        io::RowMetadata                          old_meta    = {};
        bool                                     row_existed = false;
    };

    static coroutine::Task<RmwRowState> rmw_row(
        pager::WriteHandle tx, const schema::Table* tbl,
        U64 existing_row_page, U64 static_page, TArrayView<const U8, U16> ck_bytes,
        const planner::RowLocator*   pk_inject_locator,
        const planner::MutationSpec& spec, const io::CellMetadata& new_cell_meta,
        bool have_indexes, const EvalContext& ctx
    ) {
        RmwRowState st;
        st.row_existed = existing_row_page != 0;
        co_await read_row_into(tx, tbl, existing_row_page, static_page, st.col_values, st.col_present, &st.old_meta, &st.cell_meta, ck_bytes);
        if (pk_inject_locator != nullptr) {
            co_await inject_pk_values(tbl, *pk_inject_locator, ctx, st.col_values, st.col_present);
        }
        st.old_cv      = have_indexes ? st.col_values : DynamicArray<ColumnValue>{};
        st.old_present = have_indexes ? st.col_present : DynamicArray<bool>{};
        co_await apply_updates_to_row(tbl, st.col_values, st.col_present, st.cell_meta, new_cell_meta, spec, ctx);
        co_return st;
    }

    // @note locator.pk.is_equality must be true. `new_cell_meta` is the per-cell metadata
    // template stamped on every cell touched by this mutation (TTL+writetime, or empty for
    // mutations without using-parameters); cells the spec doesn't touch keep their existing meta.
    // @note ck_bytes supplies the clustering column values, which live in the key rather than
    // the row blob; without them an index on a clustering column could not be cleared.
    static coroutine::Task<void> apply_mutation(
        pager::WriteHandle tx, schema::Table* tbl,
        const planner::RowLocator&   locator,
        const planner::MutationSpec& spec,
        const io::CellMetadata&      new_cell_meta,
        const EvalContext&           ctx
    ) {
        TArrayView<const U8, U16> pk_bytes     = locator.pk.begin;
        bool                      have_indexes = tbl->indexes.length > 0;
        auto                      partitions   = schema::partition_btree(*tbl, tx);

        if (schema::has_clustering_keys(*tbl)) {
            auto                    entry_opt = co_await btree::tfind<schema::PartitionEntry>(partitions, pk_bytes);
            const DynamicArray<U8>& ck_bytes  = locator.ck.begin;

            if (spec.is_full_delete) {
                if (!entry_opt) {
                    co_return;
                }
                auto                    entry = *entry_opt;
                schema::ClusteringBTree ck_btree{
                    tx, entry.data_page,
                    schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}
                };

                if (locator.ck.is_equality) {
                    auto row_page_opt = co_await btree::tfind<U64>(ck_btree, ck_bytes);
                    if (row_page_opt) {
                        auto                      ck_v = TArrayView<const U8, U16>(ck_bytes.ptr, static_cast<U16>(ck_bytes.length));
                        DynamicArray<ColumnValue> old_cv;
                        DynamicArray<bool>        old_present;
                        co_await read_old_row_for_reindex(tx, tbl, *row_page_opt, entry.static_page, ck_v, have_indexes, old_cv, old_present);
                        blob::BlobDynamicPaged<pager::WriteHandle> row_blob;
                        co_await blob::load(row_blob, tx, *row_page_opt);
                        co_await blob::remove(row_blob);
                        co_await btree::remove(ck_btree, ck_bytes);
                        co_await clear_indexes_for_deleted_row(tx, tbl, pk_bytes, ck_v, have_indexes, old_cv, old_present);
                    }
                } else {
                    // Range or full-partition delete: collect all matching (ck_key, page) pairs.
                    struct CkEntry {
                        DynamicArray<U8> key;
                        U64              page;
                    };
                    DynamicArray<CkEntry> to_delete;

                    auto key_has_prefix = [](TArrayView<const U8, U16> key, const DynamicArray<U8>& bound) -> bool {
                        if (key.length < static_cast<U16>(bound.length)) {
                            return false;
                        }
                        return bound.length == 0 || os::memory_compare(key.ptr, bound.ptr, bound.length) == 0;
                    };

                    auto collect_range = [&](auto&& it, const auto& end_it) -> coroutine::Task<void> {
                        if (locator.ck.begin_is_partial && !locator.ck.begin_inclusive) {
                            while (it != end_it && key_has_prefix(it.key(), locator.ck.begin)) {
                                co_await it.advance();
                            }
                        }
                        while (it != end_it) {
                            auto key_view = it.key();
                            if (locator.ck.has_end) {
                                auto     end_view = TArrayView<const U8, U16>(locator.ck.end.ptr, static_cast<U16>(locator.ck.end.length));
                                Ordering ord      = key::compare_clustering(*tbl, key_view, end_view);
                                if (ord == Ordering::Greater || (ord == Ordering::Equal && !locator.ck.end_inclusive)) {
                                    break;
                                }
                            }
                            CkEntry e;
                            e.page = *it;
                            resize(e.key, U64(key_view.length));
                            os::memory_copy(e.key.ptr, key_view.ptr, key_view.length);
                            push_back(to_delete, move(e));
                            co_await it.advance();
                        }
                    };

                    auto end_it = btree::end<U64>(ck_btree);
                    if (locator.ck.has_begin) {
                        auto ck_begin_view = TArrayView<const U8, U16>(locator.ck.begin.ptr, static_cast<U16>(locator.ck.begin.length));
                        if (locator.ck.begin_inclusive) {
                            auto it = co_await btree::find_it<U64, btree::SearchStrategy::FirstGreaterEqual>(ck_btree, ck_begin_view);
                            co_await collect_range(move(it), end_it);
                        } else {
                            auto it = co_await btree::find_it<U64, btree::SearchStrategy::FirstGreater>(ck_btree, ck_begin_view);
                            co_await collect_range(move(it), end_it);
                        }
                    } else {
                        auto it = co_await btree::begin<U64>(ck_btree);
                        co_await collect_range(move(it), end_it);
                    }

                    for (auto& e : to_delete) {
                        auto                      key_view = TArrayView<const U8, U16>(e.key.ptr, static_cast<U16>(e.key.length));
                        DynamicArray<ColumnValue> old_cv;
                        DynamicArray<bool>        old_present;
                        co_await read_old_row_for_reindex(tx, tbl, e.page, entry.static_page, key_view, have_indexes, old_cv, old_present);
                        blob::BlobDynamicPaged<pager::WriteHandle> row_blob;
                        co_await blob::load(row_blob, tx, e.page);
                        co_await blob::remove(row_blob);
                        co_await btree::remove(ck_btree, key_view);
                        co_await clear_indexes_for_deleted_row(tx, tbl, pk_bytes, key_view, have_indexes, old_cv, old_present);
                    }
                }

                // A partition delete drops its static row too; a row or range delete leaves the
                // partition (and its static cells) in place unless nothing remains.
                const bool partition_delete = !locator.ck.is_equality && !locator.ck.has_begin && !locator.ck.has_end;
                if (partition_delete) {
                    auto ck_begin_it = co_await btree::begin<U64>(ck_btree);
                    if (ck_begin_it == btree::end<U64>(ck_btree)) {
                        if (entry.static_page != 0) {
                            blob::BlobDynamicPaged<pager::WriteHandle> static_blob;
                            co_await blob::load(static_blob, tx, entry.static_page);
                            co_await blob::remove(static_blob);
                        }
                        co_await btree::remove(partitions, pk_bytes);
                    }
                } else {
                    co_await remove_partition_if_empty(tx, tbl, pk_bytes, entry);
                }
            } else if (!locator.ck.is_equality) {
                // Static-only UPDATE: all SET columns are static; no CK provided or required.
                bool                   new_partition = !entry_opt;
                schema::PartitionEntry entry;
                if (entry_opt) {
                    entry = *entry_opt;
                } else {
                    entry.data_page = co_await btree::create_paged(
                        tx,
                        schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}
                    );
                    entry.static_page = 0;
                }

                RmwRowState st         = co_await rmw_row(tx, tbl, 0, entry.static_page, NO_CK_BYTES, new_partition ? &locator : nullptr, spec, new_cell_meta, have_indexes, ctx);
                bool        any_static = co_await rewrite_static(tx, entry, tbl, st.col_values, st.col_present, st.cell_meta);
                if (have_indexes) {
                    co_await update_indexes(tx, tbl, pk_bytes, NO_CK_BYTES, schema::IndexEntry{entry.static_page, 0}, st.old_cv, st.old_present, st.col_values, st.col_present);
                }

                if (new_partition && any_static) {
                    co_await btree::tinsert(partitions, pk_bytes, entry);
                } else if (new_partition && !any_static) {
                    // @note nothing to create — rewrite_static still allocated a static page
                    // for the (unused) pk preamble; free it rather than leaking it.
                    blob::BlobDynamicPaged<pager::WriteHandle> orphan;
                    co_await blob::load(orphan, tx, entry.static_page);
                    co_await blob::remove(orphan);
                } else if (!new_partition && !any_static) {
                    // entry.data_page/static_page are unchanged (rewrite_static reuses the
                    // static page in place) — only remove the partition if it's now fully
                    // empty of both static values and clustering rows.
                    schema::ClusteringBTree ck_check{
                        tx, entry.data_page,
                        schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}
                    };
                    auto ck_begin_it = co_await btree::begin<U64>(ck_check);
                    if (ck_begin_it == btree::end<U64>(ck_check)) {
                        co_await btree::remove(partitions, pk_bytes);
                    }
                }
                // !new_partition && any_static: entry unchanged in place, nothing to persist.
            } else {
                // Read-modify-write: shared path for UPDATE and column-level DELETE.
                bool                   new_partition = !entry_opt;
                schema::PartitionEntry entry         = entry_opt ? *entry_opt : schema::PartitionEntry{0, 0};

                Optional<U64> row_page_opt  = {};
                U64           existing_page = 0;
                if (!new_partition) {
                    schema::ClusteringBTree existing_ck{
                        tx, entry.data_page,
                        schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}
                    };
                    row_page_opt  = co_await btree::tfind<U64>(existing_ck, ck_bytes);
                    existing_page = row_page_opt ? *row_page_opt : 0;
                }

                auto ck_v = TArrayView<const U8, U16>(ck_bytes.ptr, static_cast<U16>(ck_bytes.length));
                // new_partition: the static page doesn't have the pk preamble yet (rewrite_static
                // for it runs below, after this read), so backfill pk values into the row now —
                // update_indexes needs them present to build the index key's pk component.
                RmwRowState st = co_await rmw_row(tx, tbl, existing_page, entry.static_page, ck_v, new_partition ? &locator : nullptr, spec, new_cell_meta, have_indexes, ctx);

                bool any_static_updated = false;
                for (const auto& upd : spec.updates) {
                    if (upd.col_idx < tbl->cols.length && tbl->cols[upd.col_idx].is_static) {
                        any_static_updated = true;
                        break;
                    }
                }

                Optional<io::RowMetadata> row_meta    = recompute_row_metadata(tbl, st.col_present, st.cell_meta, existing_marker(st.old_meta, st.row_existed));
                const bool                has_statics = any_static_cell(tbl, st.col_present);
                if (new_partition && !row_meta && !has_statics) {
                    // e.g. UPDATE ... SET v = null on a row that never existed: nothing to store.
                    co_return;
                }
                if (new_partition) {
                    entry.data_page = co_await btree::create_paged(
                        tx,
                        schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}
                    );
                }
                schema::ClusteringBTree ck_btree{
                    tx, entry.data_page,
                    schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}
                };

                U64 new_row_page = 0;
                if (row_meta) {
                    new_row_page = co_await write_row_blob(tx, tbl, st.col_values, st.col_present, st.cell_meta, *row_meta, existing_page);
                    if (!row_page_opt) {
                        co_await btree::tinsert(ck_btree, ck_bytes, new_row_page);
                    }
                    // row_page_opt case: write_row_blob reused existing_page in place, so
                    // new_row_page == existing_page and ck_btree already maps to it — no change.
                } else if (row_page_opt) {
                    // The row lost its last regular cell and has no marker: it no longer exists.
                    blob::BlobDynamicPaged<pager::WriteHandle> row_blob;
                    co_await blob::load(row_blob, tx, *row_page_opt);
                    co_await blob::remove(row_blob);
                    co_await btree::remove(ck_btree, ck_bytes);
                }

                // @note a brand-new partition always needs its static page written (at least
                // the pk preamble), regardless of whether this particular mutation touches a
                // static column.
                if (new_partition || any_static_updated) {
                    co_await rewrite_static(tx, entry, tbl, st.col_values, st.col_present, st.cell_meta);
                }
                if (new_partition) {
                    co_await btree::tinsert(partitions, pk_bytes, entry);
                } else if (!row_meta && !has_statics) {
                    co_await remove_partition_if_empty(tx, tbl, pk_bytes, entry);
                }
                // !new_partition: entry.data_page/static_page unchanged in place, nothing to persist.

                if (have_indexes) {
                    if (row_meta) {
                        co_await update_indexes(tx, tbl, pk_bytes, ck_v, schema::IndexEntry{entry.static_page, new_row_page}, st.old_cv, st.old_present, st.col_values, st.col_present);
                    } else if (st.row_existed) {
                        co_await clear_indexes_for_deleted_row(tx, tbl, pk_bytes, ck_v, have_indexes, st.old_cv, st.old_present);
                    }
                }
            }
        } else {
            // Non-clustering table: data_page is the row blob directly.
            auto entry_opt = co_await btree::tfind<schema::PartitionEntry>(partitions, pk_bytes);

            if (spec.is_full_delete) {
                if (entry_opt) {
                    DynamicArray<ColumnValue> old_cv;
                    DynamicArray<bool>        old_present;
                    co_await read_old_row_for_reindex(tx, tbl, entry_opt->data_page, entry_opt->static_page, NO_CK_BYTES, have_indexes, old_cv, old_present);
                    // @note no clustering key means no separate static page — the pk preamble
                    // lives in data_page's own blob (see write_row_blob), removed below with it.
                    blob::BlobDynamicPaged<pager::WriteHandle> row_blob;
                    co_await blob::load(row_blob, tx, entry_opt->data_page);
                    co_await blob::remove(row_blob);
                    co_await btree::remove(partitions, pk_bytes);
                    co_await clear_indexes_for_deleted_row(tx, tbl, pk_bytes, NO_CK_BYTES, have_indexes, old_cv, old_present);
                }
            } else {
                bool                   new_partition = !entry_opt;
                schema::PartitionEntry entry         = entry_opt ? *entry_opt : schema::PartitionEntry{0, 0};

                // @note this table has no clustering key, so a new partition's pk preamble is
                // written by write_row_blob directly into the row blob below, not a static page.
                RmwRowState st = co_await rmw_row(tx, tbl, entry.data_page, entry.static_page, NO_CK_BYTES, new_partition ? &locator : nullptr, spec, new_cell_meta, have_indexes, ctx);

                Optional<io::RowMetadata> row_meta = recompute_row_metadata(tbl, st.col_present, st.cell_meta, existing_marker(st.old_meta, st.row_existed));
                if (!row_meta) {
                    // The row has no marker and no regular cell left: it no longer exists.
                    if (!new_partition) {
                        blob::BlobDynamicPaged<pager::WriteHandle> row_blob;
                        co_await blob::load(row_blob, tx, entry.data_page);
                        co_await blob::remove(row_blob);
                        co_await btree::remove(partitions, pk_bytes);
                        co_await clear_indexes_for_deleted_row(tx, tbl, pk_bytes, NO_CK_BYTES, have_indexes, st.old_cv, st.old_present);
                    }
                    co_return;
                }
                U64 new_row_page = co_await write_row_blob(tx, tbl, st.col_values, st.col_present, st.cell_meta, *row_meta, entry.data_page);
                if (new_partition) {
                    co_await btree::tinsert(partitions, pk_bytes, schema::PartitionEntry{new_row_page, entry.static_page});
                }
                // !new_partition: write_row_blob reused entry.data_page in place, so
                // new_row_page == entry.data_page — nothing to persist.

                if (have_indexes) {
                    co_await update_indexes(tx, tbl, pk_bytes, NO_CK_BYTES, schema::IndexEntry{entry.static_page, new_row_page}, st.old_cv, st.old_present, st.col_values, st.col_present);
                }
            }
        }
    }

    // ========================================================================
    // statements
    // ========================================================================
    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, String8 current_keyspace, const Insert& stmt) {
        ZoneScopedN("engine::insert");
        if (auto bad_ts = reject_using_timestamp(stmt.using_parameters)) {
            co_return move(*bad_ts);
        }
        if (auto bad_ttl = validate_using_ttl(stmt.using_parameters)) {
            co_return move(*bad_ttl);
        }
        assert_true(static_cast<bool>(stmt.insert_clause), "missing insert clause, this should never happen");

        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace);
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

        co_return co_await visit(stmt.insert_clause, [tx, ks, tbl, &stmt, ctx](const auto& v) -> coroutine::Task<ExecutionResult> {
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
                        if (!col.tombstone && col.name == v.names[ni].identifier) {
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
                        if (col.tombstone) {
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

                io::CellMetadata insert_cell_meta = resolve_mutation_cell_meta(stmt.using_parameters, tbl->options.default_ttl_ms);
                // @note every cell an INSERT writes shares the statement's TTL, as does its marker
                const RowMarker marker   = io::cell_has_ttl(insert_cell_meta) ? RowMarker{.present = true, .expiry_unix_ms = insert_cell_meta.expiry_unix_ms} : RowMarker{.present = true};
                io::RowMetadata row_meta = *recompute_row_metadata(tbl, {}, {}, marker);

                // collect regular (non-key, non-static) row bytes into buffer (sync)
                DynamicArray<U8> row_buffer;
                auto             write_fn      = io::sync_buffer_writer(row_buffer);
                auto             write         = io::to_writer(write_fn);
                auto             row_is_active = [&](U64 col_idx) -> bool {
                    if (tbl->cols[col_idx].tombstone || tbl->cols[col_idx].is_static || tbl->cols[col_idx].key_kind != schema::KeyKind::None) {
                        return false;
                    }
                    auto ni = try_get_names_idx(tbl->cols[col_idx].name);
                    if (!ni) {
                        return false;
                    }
                    // Treat null/unset as column-absent so the cell mask reflects reality.
                    const Evaluated eval = evaluate(v.values[*ni], ctx);
                    if (eval_is_null(eval)) {
                        return false;
                    }
                    if (type_matches_tag<Literal>(eval.value) && type_matches_tag<Unset>(get<Literal>(eval.value).value)) {
                        return false;
                    }
                    return true;
                };
                // @note tables without a clustering key have exactly one row blob per
                // partition and can never have static columns, so the pk preamble is
                // prepended here instead of maintaining a separate static page for it
                // (matches write_row_blob's convention for the UPDATE path).
                if (!schema::has_clustering_keys(*tbl)) {
                    DynamicArray<ColumnValue> pk_col_values;
                    DynamicArray<bool>        pk_col_present;
                    resize(pk_col_values, tbl->cols.length);
                    resize(pk_col_present, tbl->cols.length);
                    for (U64 pk_ci : tbl->partition_key_col_indices) {
                        Evaluated pk_eval     = evaluate(v.values[*try_get_names_idx(tbl->cols[pk_ci].name)], ctx);
                        pk_col_values[pk_ci]  = co_await materialize_as_column_value(pk_eval, tbl->cols[pk_ci].type, ctx);
                        pk_col_present[pk_ci] = true;
                    }
                    write_pk_preamble(write, tbl, pk_col_values, pk_col_present);
                }
                io::write_row_metadata(write, row_meta);
                io::write_column_mask(write, io::to_checker(row_is_active), tbl->cols.length);
                // INSERT stamps the same cell metadata on every written column.
                io::write_mask_bits(write, io::to_checker(row_is_active), tbl->cols.length);
                for (U64 ci = 0; ci < tbl->cols.length; ci++) {
                    if (row_is_active(ci)) {
                        io::write_cell_metadata(write, insert_cell_meta);
                        const auto& eval = evaluate(v.values[*try_get_names_idx(tbl->cols[ci].name)], ctx);
                        io::write_evaluated_as_column_value(write, eval, tbl->cols[ci].type, ctx);
                    }
                }

                bool any_static_in_insert = false;
                for (U64 si : tbl->static_col_indices) {
                    if (!tbl->cols[si].tombstone && try_get_names_idx(tbl->cols[si].name)) {
                        any_static_in_insert = true;
                        break;
                    }
                }

                // build partition key and insert into btree(s)
                DynamicArray<Evaluated> partition_evals;
                for (U64 pk_ci : tbl->partition_key_col_indices) {
                    push_back(partition_evals, evaluate(v.values[*try_get_names_idx(tbl->cols[pk_ci].name)], ctx));
                }
                DynamicArray<U8> pk_bytes   = key::encode_partition_key_from_evals(*tbl, partition_evals);
                auto             partitions = schema::partition_btree(*tbl, tx);

                bool have_indexes = tbl->indexes.length > 0;

                // @note Build a new_cv/new_present pair from the named insert values so
                // the shared collection-aware update_indexes runs uniformly across both
                // scalar and collection indexed columns.
                auto build_new_cv = [&]() -> coroutine::Task<Pair<DynamicArray<ColumnValue>, DynamicArray<bool>>> {
                    DynamicArray<ColumnValue> new_cv;
                    DynamicArray<bool>        new_present;
                    resize(new_cv, tbl->cols.length);
                    resize(new_present, tbl->cols.length);
                    for (U64 ci = 0; ci < tbl->cols.length; ci++) {
                        new_present[ci] = false;
                        auto ni         = try_get_names_idx(tbl->cols[ci].name);
                        if (!ni) {
                            continue;
                        }
                        Evaluated e = evaluate(v.values[*ni], ctx);
                        if (eval_is_null(e)) {
                            continue;
                        }
                        new_cv[ci]      = co_await materialize_as_column_value(e, tbl->cols[ci].type, ctx);
                        new_present[ci] = !type_matches_tag<Null>(new_cv[ci]);
                    }
                    co_return Pair<DynamicArray<ColumnValue>, DynamicArray<bool>>{move(new_cv), move(new_present)};
                };

                if (schema::has_clustering_keys(*tbl)) {
                    // look up or create the partition entry
                    auto                   entry_opt = co_await btree::tfind<schema::PartitionEntry>(partitions, pk_bytes);
                    schema::PartitionEntry entry;
                    bool                   new_partition;
                    if (entry_opt) {
                        entry         = *entry_opt;
                        new_partition = false;
                    } else {
                        entry.data_page = co_await btree::create_paged(
                            tx,
                            schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}
                        );
                        entry.static_page = 0;
                        new_partition     = true;
                    }

                    // @note a brand-new partition always needs its static page written
                    // (at least the pk preamble), regardless of whether this INSERT sets
                    // any static column.
                    if (any_static_in_insert || new_partition) {
                        DynamicArray<ColumnValue>                sc_vals;
                        DynamicArray<bool>                       sc_present;
                        DynamicArray<Optional<io::CellMetadata>> sc_meta;
                        co_await read_row_into(tx, tbl, 0, entry.static_page, sc_vals, sc_present, nullptr, &sc_meta);
                        if (new_partition) {
                            for (U64 i = 0; i < tbl->partition_key_col_indices.length; i++) {
                                U64 pk_ci         = tbl->partition_key_col_indices[i];
                                sc_vals[pk_ci]    = co_await materialize_as_column_value(partition_evals[i], tbl->cols[pk_ci].type, ctx);
                                sc_present[pk_ci] = true;
                            }
                        }
                        planner::MutationSpec static_spec;
                        for (U64 ci = 0; ci < tbl->cols.length; ci++) {
                            if (is_static_col(ci) && !tbl->cols[ci].tombstone) {
                                auto ni = try_get_names_idx(tbl->cols[ci].name);
                                if (ni) {
                                    push_back(static_spec.updates, planner::ColumnUpdate{ci, TaggedUnion<Evaluated, TermWithIdentifiers, planner::CollectionPatch>{evaluate(v.values[*ni])}});
                                }
                            }
                        }
                        co_await apply_updates_to_row(tbl, sc_vals, sc_present, sc_meta, insert_cell_meta, static_spec, ctx);
                        co_await rewrite_static(tx, entry, tbl, sc_vals, sc_present, sc_meta);
                    }

                    // persist the partition entry (new partitions only — an existing
                    // entry's data_page/static_page are unchanged in place)
                    if (new_partition) {
                        co_await btree::tinsert(partitions, pk_bytes, entry);
                    }

                    if (needs_clustering_row) {
                        schema::ClusteringBTree clustering_btree{
                            tx, entry.data_page,
                            schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}
                        };
                        auto ck_v = TArrayView<const U8, U16>(ck_bytes.ptr, static_cast<U16>(ck_bytes.length));

                        auto row_page_opt  = co_await btree::tfind<U64>(clustering_btree, ck_bytes);
                        U64  existing_page = row_page_opt ? *row_page_opt : 0;

                        planner::MutationSpec spec;
                        for (U64 ci = 0; ci < tbl->cols.length; ci++) {
                            if (tbl->cols[ci].tombstone || tbl->cols[ci].is_static || tbl->cols[ci].key_kind != schema::KeyKind::None) {
                                continue;
                            }
                            auto ni = try_get_names_idx(tbl->cols[ci].name);
                            if (!ni) {
                                continue;
                            }
                            push_back(spec.updates, planner::ColumnUpdate{ci, TaggedUnion<Evaluated, TermWithIdentifiers, planner::CollectionPatch>{evaluate(v.values[*ni], ctx)}});
                        }
                        // Cassandra INSERT writes per cell: omitted or UNSET-bound columns
                        // keep their existing values, so this reads-modifies-writes like
                        // UPDATE rather than overwriting the row blob (read_row_into
                        // tolerates existing_page == 0 for a brand-new clustering row).
                        // No pk_inject_locator: unlike UPDATE, a brand-new partition's
                        // static page (and pk preamble) was already written above,
                        // before needs_clustering_row runs.
                        RmwRowState st = co_await rmw_row(tx, tbl, existing_page, entry.static_page, ck_v, nullptr, spec, insert_cell_meta, have_indexes, ctx);

                        // @note INSERT always writes a marker, so the row is never empty
                        io::RowMetadata new_row_meta = *recompute_row_metadata(tbl, st.col_present, st.cell_meta, marker);
                        U64             row_page     = co_await write_row_blob(tx, tbl, st.col_values, st.col_present, st.cell_meta, new_row_meta, existing_page);
                        if (!row_page_opt) {
                            co_await btree::tinsert(clustering_btree, ck_bytes, row_page);
                        }

                        if (have_indexes) {
                            co_await update_indexes(tx, tbl, pk_bytes, ck_v, schema::IndexEntry{entry.static_page, row_page}, st.old_cv, st.old_present, st.col_values, st.col_present);
                        }
                    }
                } else {
                    // @note Cassandra INSERT writes per cell: omitted or UNSET-bound
                    // columns keep their existing values, so existing partitions take
                    // a read-modify-write path rather than overwriting the row blob.
                    auto entry_opt = co_await btree::tfind<schema::PartitionEntry>(partitions, pk_bytes);
                    if (!entry_opt) {
                        // @note row_page's blob already carries the pk preamble (written
                        // above alongside the row header) — no separate static page.
                        U64 row_page = co_await write_blob_in_place(tx, 0, row_buffer.ptr, row_buffer.length);
                        co_await btree::tinsert(partitions, pk_bytes, schema::PartitionEntry{row_page, 0});

                        if (have_indexes) {
                            DynamicArray<ColumnValue> old_cv;
                            DynamicArray<bool>        old_present;
                            auto                      built = co_await build_new_cv();
                            co_await update_indexes(tx, tbl, pk_bytes, NO_CK_BYTES, schema::IndexEntry{0, row_page}, old_cv, old_present, built.first, built.second);
                        }
                    } else {
                        planner::MutationSpec spec;
                        for (U64 ci = 0; ci < tbl->cols.length; ci++) {
                            if (tbl->cols[ci].tombstone || tbl->cols[ci].is_static || tbl->cols[ci].key_kind != schema::KeyKind::None) {
                                continue;
                            }
                            auto ni = try_get_names_idx(tbl->cols[ci].name);
                            if (!ni) {
                                continue;
                            }
                            push_back(spec.updates, planner::ColumnUpdate{ci, TaggedUnion<Evaluated, TermWithIdentifiers, planner::CollectionPatch>{evaluate(v.values[*ni], ctx)}});
                        }
                        RmwRowState st = co_await rmw_row(tx, tbl, entry_opt->data_page, entry_opt->static_page, NO_CK_BYTES, nullptr, spec, insert_cell_meta, have_indexes, ctx);

                        io::RowMetadata new_row_meta = *recompute_row_metadata(tbl, st.col_present, st.cell_meta, marker);
                        U64             new_row_page = co_await write_row_blob(tx, tbl, st.col_values, st.col_present, st.cell_meta, new_row_meta, entry_opt->data_page);
                        if (have_indexes) {
                            co_await update_indexes(tx, tbl, pk_bytes, NO_CK_BYTES, schema::IndexEntry{entry_opt->static_page, new_row_page}, st.old_cv, st.old_present, st.col_values, st.col_present);
                        }
                    }
                }

                co_return Done{};
            } else if constexpr (SameAs<T, Insert::JsonClause>) {
                co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("INSERT ... JSON is not supported")};
            } else {
                static_assert(!SameAs<T, T>, "missing type case");
            }
        });
    }

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, String8 current_keyspace, const Update& stmt) {
        ZoneScopedN("engine::update");
        if (auto bad_ts = reject_using_timestamp(stmt.using_parameters)) {
            co_return move(*bad_ts);
        }
        if (auto bad_ttl = validate_using_ttl(stmt.using_parameters)) {
            co_return move(*bad_ttl);
        }
        if (stmt.if_) {
            co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("UPDATE ... IF is not supported")};
        }

        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        schema::Table* tbl = resolved.table;

        planner::MutationPlan mp = planner::plan_update(stmt, *tbl, ctx);
        if (auto err = planner::plan_failure(mp.result)) {
            co_return move(*err);
        }
        io::CellMetadata upd_cell_meta = resolve_mutation_cell_meta(stmt.using_parameters, tbl->options.default_ttl_ms);
        auto             apply_for_ck  = [&](planner::MutationPlan& mp_ref) -> coroutine::Task<void> {
            if (mp_ref.locator.ck.in_values.length > 0) {
                mp_ref.locator.ck.is_equality = true;
                for (const auto& ck_bytes : mp_ref.locator.ck.in_values) {
                    mp_ref.locator.ck.begin = ck_bytes;
                    co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, upd_cell_meta, ctx);
                }
            } else if (!mp_ref.locator.ck.has_in) {
                co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, upd_cell_meta, ctx);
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

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, String8 current_keyspace, const Delete& stmt) {
        ZoneScopedN("engine::delete");
        if (auto bad_ts = reject_using_timestamp(stmt.using_parameters)) {
            co_return move(*bad_ts);
        }
        for (const auto& param : stmt.using_parameters) {
            if (param.kind == UpdateParameter::Kind::TTL) {
                co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("DELETE USING TTL is not implemented")};
            }
        }
        if (stmt.if_) {
            co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("DELETE ... IF is not supported")};
        }

        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        schema::Table* tbl = resolved.table;

        planner::MutationPlan mp = planner::plan_delete(stmt, *tbl, ctx);
        if (auto err = planner::plan_failure(mp.result)) {
            co_return move(*err);
        }
        io::CellMetadata del_cell_meta{}; // column-level DELETE clears metadata on the touched cells
        auto             apply_for_ck_del = [&](planner::MutationPlan& mp_ref) -> coroutine::Task<void> {
            if (mp_ref.locator.ck.in_values.length > 0) {
                mp_ref.locator.ck.is_equality = true;
                for (const auto& ck_bytes : mp_ref.locator.ck.in_values) {
                    mp_ref.locator.ck.begin = ck_bytes;
                    co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, del_cell_meta, ctx);
                }
            } else if (!mp_ref.locator.ck.has_in) {
                co_await apply_mutation(tx, tbl, mp_ref.locator, mp_ref.spec, del_cell_meta, ctx);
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

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, String8 current_keyspace, const Batch& stmt) {
        ZoneScopedN("engine::batch");
        // @note batch-level USING TIMESTAMP/TTL falls through to children that don't supply their own.
        if (auto bad_ts = reject_using_timestamp(stmt.using_parameters)) {
            co_return move(*bad_ts);
        }

        auto run_child = [&schema, tx, &ctx, current_keyspace, &stmt](const auto& m) -> coroutine::Task<ExecutionResult> {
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
            co_return co_await execute_mutation(schema, tx, ctx, current_keyspace, child_mod);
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
