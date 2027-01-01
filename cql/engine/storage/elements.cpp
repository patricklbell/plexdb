module cql.engine.storage.cells;

import plexdb.os;
import plexdb.sort;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.column_types.uuid;
import cql.language.codec;

namespace cql::cells {
    // ========================================================================
    // paths
    // ========================================================================
    DynamicArray<U8> key_path(const ColumnValue& key, const type::Type& key_type) {
        DynamicArray<U8> path;
        codec::append_body(path, key, key_type);
        return path;
    }

    DynamicArray<U8> field_path(U64 field) {
        DynamicArray<U8> path;
        resize(path, sizeof(U16));
        codec::store_be(path.ptr, U16(field));
        return path;
    }

    constexpr U64 LIST_ORIGIN = 1_u64 << 63;

    static DynamicArray<U8> list_path(U64 position) {
        DynamicArray<U8> path;
        resize(path, sizeof(U64));
        codec::store_be(path.ptr, position);
        return path;
    }

    DynamicArray<U8> appended_path() {
        return list_path(LIST_ORIGIN + unique_ticks());
    }

    DynamicArray<U8> prepended_path() {
        return list_path(LIST_ORIGIN - unique_ticks());
    }

    const type::Type& element_type(const type::Type& type, const U8* path) {
        if (type_matches_tag<type::UdtRef>(type.value)) {
            return get<type::UdtRef>(type.value).udt->field_types[codec::load_be<U16>(path)];
        }
        return *type::contained_type(type, false);
    }

    const type::Type& element_type(const type::Type& type, const DynamicArray<U8>& path) {
        return element_type(type, path.ptr);
    }

    // ========================================================================
    // assembly
    // ========================================================================
    using List = DynamicArray<NestedColumnValue>;
    using Set  = DynamicTaggedSet<NestedColumnValue>;
    using Map  = DynamicTaggedMap<NestedColumnValue, NestedColumnValue>;

    struct Assembler {
        const type::Type& type;
        S64               now_ms;
        CellHeader        live     = {}; // the live elements' latest write and expiry
        CellHeader        dead     = {}; // the latest deletion
        bool              any_live = false;
        List              list     = {};
        Set               set      = {};
        Map               map      = {};
    };

    static Assembler make_assembler(const Deletion& deletion, const type::Type& type, S64 now_ms) {
        Assembler a{.type = type, .now_ms = now_ms};
        a.dead = CellHeader{.ts_us = deletion.ts_us, .dead_from_ms = deletion.deleted_at_ms, .flags = CELL_TOMBSTONE};
        if (type_matches_tag<type::UdtRef>(type.value)) {
            resize(a.list, get<type::UdtRef>(type.value).udt->field_types.length);
            for (NestedColumnValue& field : a.list) {
                field.value = Null{};
            }
        }
        return a;
    }

    static void add_header(Assembler& a, const CellHeader& cell) {
        if (!is_live(cell, a.now_ms)) {
            a.dead.ts_us        = max(a.dead.ts_us, cell.ts_us);
            a.dead.dead_from_ms = max(a.dead.dead_from_ms, cell.dead_from_ms);
            return;
        }
        bool forever        = !is_expiring(cell) || (a.any_live && !is_expiring(a.live));
        a.live.ts_us        = max(a.live.ts_us, cell.ts_us);
        a.live.dead_from_ms = forever ? 0 : max(a.live.dead_from_ms, cell.dead_from_ms);
        a.live.flags        = forever ? U8(0) : U8(CELL_EXPIRING);
        a.any_live          = true;
    }

    static void add_live(Assembler& a, const U8* path, U64 path_length, ColumnValue value) {
        visit(a.type.value, [&](const auto& type) {
            using T = RemoveCVRef<decltype(type)>;
            if constexpr (SameAs<T, type::Set>) {
                insert(a.set, NestedColumnValue{codec::decode_body(path, path_length, type.key)});
            } else if constexpr (SameAs<T, type::Map>) {
                insert(a.map, NestedColumnValue{codec::decode_body(path, path_length, type.key)}, NestedColumnValue{move(value)});
            } else if constexpr (SameAs<T, type::UdtRef>) {
                a.list[codec::load_be<U16>(path)].value = move(value);
            } else if constexpr (SameAs<T, type::List>) {
                push_back(a.list, NestedColumnValue{move(value)});
            } else {
                assert_true(false, "only a multi-cell column has elements");
            }
        });
    }

    static Assembled assembled(Assembler a) {
        if (!a.any_live) {
            bool written = is_written(a.dead);
            return Assembled{.cell = written ? a.dead : CellHeader{}, .value = Null{}};
        }
        if (type_matches_tag<type::Set>(a.type.value)) {
            return Assembled{.cell = a.live, .value = move(a.set)};
        }
        if (type_matches_tag<type::Map>(a.type.value)) {
            return Assembled{.cell = a.live, .value = move(a.map)};
        }
        return Assembled{.cell = a.live, .value = move(a.list)};
    }

    Assembled assemble_elements(const Elements& elements, const type::Type& type, S64 now_ms) {
        Assembler a = make_assembler(elements.deletion, type, now_ms);
        for (const ElementCell& e : elements.cells) {
            add_header(a, e.cell);
            if (is_live(e.cell, now_ms)) {
                add_live(a, e.path.ptr, e.path.length, e.value);
            }
        }
        return assembled(move(a));
    }

    // a value sent by a client may name one element by several keys
    static void merge_equal_paths(DynamicArray<ElementCell>& cells, const type::Type& type) {
        U64 merged = 0;
        for (ElementCell& e : cells) {
            if (merged == 0 || compare_paths(cells[merged - 1].path, e.path, type) != Ordering::Equal) {
                cells[merged++] = move(e);
            } else if (compare_values(e.value, cells[merged - 1].value, element_type(type, e.path)) == Ordering::Greater) {
                cells[merged - 1] = move(e);
            }
        }
        resize(cells, merged);
    }

    Elements elements_of(const ColumnValue& value, const type::Type& type, const CellHeader& cell) {
        Elements out;
        auto     add = [&](DynamicArray<U8> path, ColumnValue element) {
            push_back(out.cells, ElementCell{.path = move(path), .cell = cell, .value = move(element)});
        };
        if (type_matches_tag<Set>(value)) {
            for (const NestedColumnValue& key : get<Set>(value)) {
                add(key_path(key.value, get<type::Set>(type.value).key), Null{});
            }
        } else if (type_matches_tag<Map>(value)) {
            for (const auto& entry : get<Map>(value)) {
                add(key_path(entry.first.value, get<type::Map>(type.value).key), entry.second.value);
            }
        } else if (type_matches_tag<List>(value)) {
            const List& list   = get<List>(value);
            bool        fields = type_matches_tag<type::UdtRef>(type.value);
            for (U64 i = 0; i < list.length; i++) {
                if (!type_matches_tag<Null>(list[i].value)) {
                    add(fields ? field_path(i) : appended_path(), list[i].value);
                }
            }
        }
        sort::sort(TArrayView(out.cells.ptr, out.cells.length), [&](const ElementCell& a, const ElementCell& b) {
            return compare_paths(a.path, b.path, type) == Ordering::Less;
        });
        merge_equal_paths(out.cells, type);
        return out;
    }

    void set_elements(Row& row, U64 slot, Elements elements, const type::Type& type, S64 now_ms) {
        Assembled assembled = assemble_elements(elements, type, now_ms);
        row.cells[slot]     = assembled.cell;
        row.values[slot]    = move(assembled.value);
        row.elements[slot]  = move(elements);
    }

    // ========================================================================
    // stored form
    //   U32 size of what follows, the deletion: S64 ts, S64 deleted at
    //   per element: U32 path length, path, U8 flags, S64 ts, [S64 dead from], value as [bytes]
    // ========================================================================
    void append_elements(DynamicArray<U8>& out, const Elements& elements, const type::Type& type) {
        U64 start = out.length;
        put(out, U32(0));
        put_deletion(out, elements.deletion);
        for (const ElementCell& e : elements.cells) {
            put(out, U32(e.path.length));
            put_bytes(out, e.path.ptr, e.path.length);
            put_cell_header(out, e.cell);
            codec::append_value(out, e.value, element_type(type, e.path));
        }
        U64 size = out.length - start - sizeof(U32);
        assert_true_always(size <= MAX_U32, "a collection is larger than a stored cell may be");
        U32 stored = U32(size);
        os::memory_copy(out.ptr + start, &stored, sizeof(stored));
    }

    ByteReader take_elements(ByteReader& r) {
        U32 size = take<U32>(r);
        return reader_of(take_bytes(r, size));
    }

    struct StoredElement {
        TArrayView<const U8> path;
        CellHeader           cell;
        ColumnValue          value;
    };

    static StoredElement take_element(ByteReader& r, const type::Type& type) {
        U32                  path_length = take<U32>(r);
        TArrayView<const U8> path        = take_bytes(r, path_length);
        CellHeader           cell        = take_cell_header(r);
        return {.path = path, .cell = cell, .value = codec::decode_value(r.ptr, r.end, element_type(type, path.ptr))};
    }

    Elements decode_elements(ByteReader stored, const type::Type& type) {
        Elements out{.deletion = take_deletion(stored), .cells = {}};
        while (remaining(stored) > 0) {
            StoredElement e = take_element(stored, type);
            ElementCell&  c = push_back(out.cells, ElementCell{.path = {}, .cell = e.cell, .value = move(e.value)});
            put_bytes(c.path, e.path.ptr, e.path.length);
        }
        return out;
    }

    Assembled assemble_stored_elements(ByteReader stored, const type::Type& type, S64 now_ms) {
        Assembler a = make_assembler(take_deletion(stored), type, now_ms);
        while (remaining(stored) > 0) {
            StoredElement e = take_element(stored, type);
            add_header(a, e.cell);
            if (is_live(e.cell, now_ms)) {
                add_live(a, e.path.ptr, e.path.length, move(e.value));
            }
        }
        return assembled(move(a));
    }
}
