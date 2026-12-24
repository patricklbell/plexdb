module cql.engine.mutation.column_updates;

import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.language.column_value;
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
    using namespace planner;

    using List = DynamicArray<NestedColumnValue>;
    using Set  = DynamicSet<NestedColumnValue>;
    using Map  = DynamicMap<NestedColumnValue, NestedColumnValue>;

    // A column that holds null reads as an empty collection.
    template<typename Collection>
    static Collection collection_of(const ColumnValue& value) {
        return type_matches_tag<Collection>(value) ? get<Collection>(value) : Collection{};
    }

    // ========================================================================
    // lists and user types
    //   A list's changes apply in the order the statement gives them.
    // ========================================================================
    static Expected<U64, AutoString8> list_index(const ColumnValue& key, const List& list, String8 null_list_message) {
        if (list.length == 0) {
            return Unexpected<AutoString8>{AutoString8(null_list_message)};
        }
        S32 index = get<S32>(key);
        if (index < 0 || U64(index) >= list.length) {
            return Unexpected<AutoString8>{AutoString8("List index ") + to_str(index) + " out of bound, list has size " + to_str(list.length)};
        }
        return U64(index);
    }

    static List without_index(const List& list, U64 index) {
        List out;
        for (U64 i = 0; i < list.length; i++) {
            if (i != index) {
                push_back(out, list[i]);
            }
        }
        return out;
    }

    static List concatenated(const List& a, const List& b) {
        List out = a;
        for (const NestedColumnValue& element : b) {
            push_back(out, element);
        }
        return out;
    }

    static Expected<ColumnValue, AutoString8> changed_list(const List& current, const ColumnUpdate& update) {
        return visit(update.change, [&](const auto& change) -> Expected<ColumnValue, AutoString8> {
            using C = RemoveCVRef<decltype(change)>;
            if constexpr (SameAs<C, Append>) {
                return ColumnValue{concatenated(current, get<List>(change.elements))};
            } else if constexpr (SameAs<C, Prepend>) {
                return ColumnValue{concatenated(get<List>(change.elements), current)};
            } else if constexpr (SameAs<C, Remove>) {
                List out;
                for (const NestedColumnValue& element : current) {
                    if (!contains(get<List>(change.elements), element)) {
                        push_back(out, element);
                    }
                }
                return ColumnValue{move(out)};
            } else if constexpr (SameAs<C, SetElement> || SameAs<C, RemoveElement>) {
                constexpr bool sets  = SameAs<C, SetElement>;
                auto           index = list_index(change.key, current, sets ? "Attempted to set an element on a list which is null" : "Attempted to delete an element from a list which is null");
                if (!index) {
                    return Unexpected<AutoString8>{move(index.error())};
                }
                if constexpr (sets) {
                    if (!type_matches_tag<Null>(change.value)) {
                        List out    = current;
                        out[*index] = NestedColumnValue{change.value};
                        return ColumnValue{move(out)};
                    }
                }
                return ColumnValue{without_index(current, *index)};
            } else {
                assert_true(false, "change does not apply to a list");
                return ColumnValue{Null{}};
            }
        });
    }

    static ColumnValue changed_field(const ColumnValue& current, const SetField& change, const type::UDT& udt) {
        List fields = collection_of<List>(current);
        while (fields.length < udt.field_types.length) {
            push_back(fields, NestedColumnValue{ColumnValue{Null{}}});
        }
        fields[change.field] = NestedColumnValue{change.value};
        return ColumnValue{move(fields)};
    }

    // ========================================================================
    // sets and maps
    //   The changes one statement makes to a set or map carry one timestamp, so they reconcile
    //   whatever their order: assigning the column replaces what it held, then a removed key wins
    //   over a written one, and the greater of two values written to a key wins.
    // ========================================================================
    static ColumnValue changed_set(ColumnValue current, const DynamicArray<const ColumnUpdate*>& updates) {
        Set added;
        Set removed;
        for (const ColumnUpdate* update : updates) {
            visit(update->change, [&](const auto& change) {
                using C = RemoveCVRef<decltype(change)>;
                if constexpr (SameAs<C, Assign>) {
                    current = change.value;
                } else if constexpr (SameAs<C, Append>) {
                    for (const NestedColumnValue& element : get<Set>(change.elements)) {
                        insert(added, element);
                    }
                } else if constexpr (SameAs<C, Remove>) {
                    for (const NestedColumnValue& element : get<Set>(change.elements)) {
                        insert(removed, element);
                    }
                } else if constexpr (SameAs<C, RemoveElement>) {
                    insert(removed, NestedColumnValue{change.key});
                } else {
                    assert_true(false, "change does not apply to a set");
                }
            });
        }
        Set out = collection_of<Set>(current);
        for (const NestedColumnValue& element : added) {
            insert(out, element);
        }
        for (const NestedColumnValue& element : removed) {
            remove(out, element);
        }
        return ColumnValue{move(out)};
    }

    static ColumnValue changed_map(ColumnValue current, const type::Map& type, const DynamicArray<const ColumnUpdate*>& updates) {
        Map  written;
        Set  removed;
        auto write = [&](const NestedColumnValue& key, const NestedColumnValue& value) {
            const NestedColumnValue* existing = find(written, key);
            if (existing == nullptr || compare_typed_values(value.value, existing->value, type.value) > 0) {
                insert(written, key, value);
            }
        };
        for (const ColumnUpdate* update : updates) {
            visit(update->change, [&](const auto& change) {
                using C = RemoveCVRef<decltype(change)>;
                if constexpr (SameAs<C, Assign>) {
                    current = change.value;
                } else if constexpr (SameAs<C, Append>) {
                    for (const auto& entry : get<Map>(change.elements)) {
                        write(entry.first, entry.second);
                    }
                } else if constexpr (SameAs<C, Remove>) {
                    for (const NestedColumnValue& key : get<Set>(change.elements)) {
                        insert(removed, key);
                    }
                } else if constexpr (SameAs<C, RemoveElement>) {
                    insert(removed, NestedColumnValue{change.key});
                } else if constexpr (SameAs<C, SetElement>) {
                    if (type_matches_tag<Null>(change.value)) {
                        insert(removed, NestedColumnValue{change.key});
                    } else {
                        write(NestedColumnValue{change.key}, NestedColumnValue{change.value});
                    }
                } else {
                    assert_true(false, "change does not apply to a map");
                }
            });
        }
        Map out = collection_of<Map>(current);
        for (const auto& entry : written) {
            insert(out, entry.first, entry.second);
        }
        for (const NestedColumnValue& key : removed) {
            remove(out, key);
        }
        return ColumnValue{move(out)};
    }

    // ========================================================================
    // rows
    // ========================================================================
    static Expected<ColumnValue, AutoString8> changed_value(const type::Type& type, ColumnValue current, const DynamicArray<const ColumnUpdate*>& updates) {
        // @note null and empty are distinct values of a frozen collection, which is only ever assigned
        if (updates.length == 1 && type_matches_tag<Assign>(updates[0]->change)) {
            return get<Assign>(updates[0]->change).value;
        }
        if (type_matches_tag<type::Set>(type.value)) {
            return changed_set(move(current), updates);
        }
        if (type_matches_tag<type::Map>(type.value)) {
            return changed_map(move(current), get<type::Map>(type.value), updates);
        }
        for (const ColumnUpdate* update : updates) {
            if (type_matches_tag<Assign>(update->change)) {
                current = get<Assign>(update->change).value;
            } else if (type_matches_tag<AddToCounter>(update->change)) {
                // @note counters start at 0 and wrap
                S64 count = type_matches_tag<S64>(current) ? get<S64>(current) : 0;
                current   = S64(U64(count) + U64(get<AddToCounter>(update->change).amount));
            } else if (type_matches_tag<SetField>(update->change)) {
                current = changed_field(current, get<SetField>(update->change), *get<type::UdtRef>(type.value).udt);
            } else {
                auto changed = changed_list(collection_of<List>(current), *update);
                if (!changed) {
                    return changed;
                }
                current = move(*changed);
            }
        }
        return current;
    }

    bool reads_row(const DynamicArray<ColumnUpdate>& updates) {
        for (const ColumnUpdate& update : updates) {
            if (!type_matches_tag<Assign>(update.change)) {
                return true;
            }
        }
        return false;
    }

    Expected<cells::Row, AutoString8> updated_cells(const schema::Table& tbl, cells::Row current, const DynamicArray<ColumnUpdate>& updates, const CellStamp& stamp) {
        DynamicArray<DynamicArray<const ColumnUpdate*>> by_column;
        resize(by_column, tbl.cols.length);
        for (const ColumnUpdate& update : updates) {
            push_back(by_column[update.col_idx], &update);
        }
        cells::Row out = cells::empty_row(tbl.cols.length);
        for (U64 ci = 0; ci < tbl.cols.length; ci++) {
            if (by_column[ci].length == 0) {
                continue;
            }
            const type::Type& type  = tbl.cols[ci].type;
            auto              value = changed_value(type, move(current.values[ci]), by_column[ci]);
            if (!value) {
                return Unexpected<AutoString8>{move(value.error())};
            }
            bool is_null  = is_stored_as_null(*value, type);
            out.cells[ci] = stamped_cell(stamp, is_null);
            if (!is_null) {
                out.values[ci] = move(*value);
            }
        }
        return out;
    }
}
