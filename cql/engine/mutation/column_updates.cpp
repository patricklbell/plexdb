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
    using Set  = DynamicTaggedSet<NestedColumnValue>;

    // ========================================================================
    // elements
    //   each change writes elements with the statement's timestamp, so the order of the changes to a
    //   column does not matter: a removed element wins over a written one, then the greater value
    // ========================================================================
    struct ElementWriter {
        const type::Type&      type;
        const cells::Elements& current; // read for a list, whose elements are named by index or value
        const CellStamp&       stamp;
        cells::Elements        written = {};
    };

    static const type::Type& key_type(const type::Type& type) {
        return *type::contained_type(type, type_matches_tag<type::Map>(type.value));
    }

    static void add_elements(ElementWriter& w, cells::Elements elements) {
        cells::reconcile_elements(w.written, move(elements), w.type, w.stamp.now_ms);
    }

    static void write_element(ElementWriter& w, DynamicArray<U8> path, ColumnValue value) {
        cells::Elements one;
        bool            is_null = type_matches_tag<Null>(value);
        push_back(one.cells, cells::ElementCell{.path = move(path), .cell = stamped_cell(w.stamp, is_null), .value = move(value)});
        add_elements(w, move(one));
    }

    static void remove_element(ElementWriter& w, DynamicArray<U8> path) {
        write_element(w, move(path), Null{});
    }

    static cells::Elements stamped_elements(const ColumnValue& value, const type::Type& type, const CellStamp& stamp) {
        return cells::elements_of(value, type, stamped_cell(stamp, false));
    }

    static Expected<U64, AutoString8> list_element(const ElementWriter& w, S32 index, String8 null_list_message) {
        U64           length = 0;
        Optional<U64> found;
        for (U64 i = 0; i < w.current.cells.length; i++) {
            if (cells::is_live(w.current.cells[i].cell, w.stamp.now_ms)) {
                found = S64(length) == S64(index) ? Optional<U64>{i} : found;
                length++;
            }
        }
        if (length == 0) {
            return Unexpected<AutoString8>{AutoString8(null_list_message)};
        }
        if (!found) {
            return Unexpected<AutoString8>{"List index "_as + to_str(index) + " out of bound, list has size " + to_str(length)};
        }
        return *found;
    }

    static void prepend(ElementWriter& w, const List& elements) {
        cells::Elements added;
        resize(added.cells, elements.length);
        // @note each path comes before the last one given, so the last element takes the first
        for (U64 i = elements.length; i-- > 0;) {
            added.cells[i] = {.path = cells::prepended_path(), .cell = stamped_cell(w.stamp, false), .value = elements[i].value};
        }
        add_elements(w, move(added));
    }

    static void remove_all(ElementWriter& w, const ColumnValue& elements) {
        const cells::CellHeader removed = stamped_cell(w.stamp, true);
        if (type_matches_tag<Set>(elements)) {
            add_elements(w, cells::elements_of(elements, type::create_set(key_type(w.type)), removed));
            return;
        }
        cells::Elements tombstones;
        for (const cells::ElementCell& e : w.current.cells) {
            if (cells::is_live(e.cell, w.stamp.now_ms) && contains(get<List>(elements), NestedColumnValue{e.value})) {
                push_back(tombstones.cells, cells::ElementCell{.path = e.path, .cell = removed, .value = Null{}});
            }
        }
        add_elements(w, move(tombstones));
    }

    // what is wrong with the change given the elements the row holds, or empty
    static Optional<AutoString8> write_change(ElementWriter& w, const ColumnUpdate& update) {
        const bool is_list = type_matches_tag<type::List>(w.type.value);
        return visit(update.change, [&](const auto& change) -> Optional<AutoString8> {
            using C = RemoveCVRef<decltype(change)>;
            if constexpr (SameAs<C, Assign>) {
                // @note hides only what was written before this timestamp, so the elements that two
                // writes with one timestamp assign are merged
                add_elements(w, {
                                    .deletion = {.ts_us = w.stamp.ts_us - 1, .deleted_at_ms = w.stamp.now_ms},
                                      .cells = {}
                });
                add_elements(w, stamped_elements(change.value, w.type, w.stamp));
            } else if constexpr (SameAs<C, ClearColumn>) {
                add_elements(w, {.deletion = stamped_deletion(w.stamp), .cells = {}});
            } else if constexpr (SameAs<C, Append>) {
                add_elements(w, stamped_elements(change.elements, w.type, w.stamp));
            } else if constexpr (SameAs<C, Prepend>) {
                prepend(w, get<List>(change.elements));
            } else if constexpr (SameAs<C, Remove>) {
                remove_all(w, change.elements);
            } else if constexpr (SameAs<C, SetField>) {
                write_element(w, cells::field_path(change.field), change.value);
            } else if constexpr (SameAs<C, SetElement> || SameAs<C, RemoveElement>) {
                constexpr bool   sets = SameAs<C, SetElement>;
                DynamicArray<U8> path;
                if (is_list) {
                    auto element = list_element(
                        w, get<S32>(change.key),
                        sets ? "Attempted to set an element on a list which is null" : "Attempted to delete an element from a list which is null"
                    );
                    if (!element) {
                        return move(element.error());
                    }
                    path = w.current.cells[*element].path;
                } else {
                    path = cells::key_path(change.key, key_type(w.type));
                }
                if constexpr (sets) {
                    write_element(w, move(path), change.value);
                } else {
                    remove_element(w, move(path));
                }
            } else {
                assert_true(false, "change does not apply to a column with elements");
            }
            return {};
        });
    }

    // ========================================================================
    // rows
    // ========================================================================
    void assign_column(cells::Row& row, U64 slot, ColumnValue value, const type::Type& type, const CellStamp& stamp) {
        if (type::is_multi_cell(type)) {
            ElementWriter w{.type = type, .current = row.elements[slot], .stamp = stamp};
            write_change(w, ColumnUpdate{.col_idx = slot, .change = Assign{.value = move(value)}});
            cells::set_elements(row, slot, move(w.written), type, stamp.now_ms);
            return;
        }
        row.cells[slot]  = stamped_cell(stamp, type_matches_tag<Null>(value));
        row.values[slot] = move(value);
    }

    bool reads_row(const schema::Table& tbl, const DynamicArray<ColumnUpdate>& updates) {
        for (const ColumnUpdate& update : updates) {
            bool is_list  = type_matches_tag<type::List>(tbl.cols[update.col_idx].type.value);
            bool by_value = type_matches_tag<Remove>(update.change) || type_matches_tag<SetElement>(update.change) || type_matches_tag<RemoveElement>(update.change);
            if (type_matches_tag<AddToCounter>(update.change) || (is_list && by_value)) {
                return true;
            }
        }
        return false;
    }

    Expected<cells::Row, AutoString8> updated_cells(
        const schema::Table& tbl, const cells::Row& current, const DynamicArray<ColumnUpdate>& updates, const CellStamp& stamp
    ) {
        cells::Row out = cells::empty_row(tbl.cols.length);
        for (const ColumnUpdate& update : updates) {
            U64               ci   = update.col_idx;
            const type::Type& type = tbl.cols[ci].type;
            if (type::is_multi_cell(type)) {
                ElementWriter w{.type = type, .current = current.elements[ci], .stamp = stamp, .written = move(out.elements[ci])};
                if (Optional<AutoString8> error = write_change(w, update)) {
                    return Unexpected<AutoString8>{move(*error)};
                }
                cells::set_elements(out, ci, move(w.written), type, stamp.now_ms);
            } else if (type_matches_tag<AddToCounter>(update.change)) {
                // @note counters start at 0 and wrap
                S64 count = type_matches_tag<S64>(current.values[ci]) ? get<S64>(current.values[ci]) : 0;
                assign_column(out, ci, S64(U64(count) + U64(get<AddToCounter>(update.change).amount)), type, stamp);
            } else {
                assign_column(out, ci, type_matches_tag<Assign>(update.change) ? get<Assign>(update.change).value : ColumnValue{Null{}}, type, stamp);
            }
        }
        return out;
    }
}
