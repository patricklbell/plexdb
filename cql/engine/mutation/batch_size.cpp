module cql.engine.mutation.batch_size;

import plexdb.dynamic.tagged_union;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.plan.mutation_plan;
import cql.engine.schema;
import cql.engine.storage.cells;
import cql.engine.storage.io;
import cql.engine.storage.partition;
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
    struct StoredBytes {
        DynamicTaggedMap<AutoString8, U64> by_cell;
        U64                                total = 0;
    };

    static U64 stored_bytes(const ColumnValue& value, const type::Type& type) {
        if (type_matches_tag<Null>(value)) {
            return 0;
        }
        DynamicArray<U8> encoded;
        io::write_column_value(encoded, value, type);
        return encoded.length;
    }

    static void append_bytes(AutoString8& out, const U8* ptr, U64 length) {
        out += String8(reinterpret_cast<const char*>(ptr), length);
    }

    // identifies a row; `ck` is a prefix for a range of rows
    static AutoString8 row_id(const schema::Table* table, const DynamicArray<U8>& pk, const DynamicArray<U8>& ck) {
        AutoString8 id;
        append_bytes(id, reinterpret_cast<const U8*>(&table), sizeof(table));
        append_bytes(id, reinterpret_cast<const U8*>(&pk.length), sizeof(pk.length));
        append_bytes(id, pk.ptr, pk.length);
        append_bytes(id, ck.ptr, ck.length);
        return id;
    }

    static void count_once(StoredBytes& bytes, AutoString8 id, U64 size) {
        if (U64* counted = find(bytes.by_cell, id)) {
            bytes.total += size - *counted;
            *counted = size;
        } else {
            bytes.total += size;
            insert(bytes.by_cell, move(id), size);
        }
    }

    static AutoString8 cell_id(const AutoString8& row, U64 ci) {
        return row + "/" + to_str(ci);
    }

    static void count_row(StoredBytes& bytes, const AutoString8& row, const cells::Row& cells, const schema::Table& tbl) {
        for (U64 ci = 0; ci < cells.values.length; ci++) {
            if (cells::is_written(cells.cells[ci])) {
                count_once(bytes, cell_id(row, ci), stored_bytes(cells.values[ci], tbl.cols[ci].type));
            }
        }
    }

    static void count_partition(StoredBytes& bytes, const PartitionWrite& write, const schema::Table& tbl) {
        AutoString8 static_row = row_id(&tbl, write.pk, {});
        count_once(bytes, static_row, write.pk.length);
        if (write.static_row) {
            count_row(bytes, static_row, *write.static_row, tbl);
        }
        for (const RowWrite& row : write.rows) {
            AutoString8 id = row_id(&tbl, write.pk, row.ck);
            count_once(bytes, id, write.pk.length + row.ck.length);
            count_row(bytes, id, row.row, tbl);
        }
    }

    static U64 change_bytes(const planner::ColumnUpdate& update, const type::Type& type) {
        return visit(update.change, [&](const auto& change) -> U64 {
            using C = RemoveCVRef<decltype(change)>;
            if constexpr (SameAs<C, planner::Assign>) {
                return stored_bytes(change.value, type);
            } else if constexpr (SameAs<C, planner::Append> || SameAs<C, planner::Prepend>) {
                return stored_bytes(change.elements, type);
            } else if constexpr (SameAs<C, planner::SetElement>) {
                return stored_bytes(change.value, *type::contained_type(type, false));
            } else if constexpr (SameAs<C, planner::SetField>) {
                return stored_bytes(change.value, get<type::UdtRef>(type.value).udt->field_types[change.field]);
            } else if constexpr (SameAs<C, planner::AddToCounter>) {
                return sizeof(change.amount);
            } else {
                return 0; // a removal stores no value
            }
        });
    }

    static void count_mutation(StoredBytes& bytes, const planner::BoundMutation& mutation, const schema::Table& tbl) {
        for (const DynamicArray<U8>& pk : *mutation.locator.partitions) {
            for (const KeyBounds& ck : mutation.locator.clustering) {
                AutoString8 row = row_id(&tbl, pk, ck.begin);
                count_once(bytes, row, pk.length + ck.begin.length);
                if (!type_matches_tag<DynamicArray<planner::ColumnUpdate>>(mutation.change)) {
                    continue;
                }
                for (const planner::ColumnUpdate& update : get<DynamicArray<planner::ColumnUpdate>>(mutation.change)) {
                    U64 size = change_bytes(update, tbl.cols[update.col_idx].type);
                    if (type_matches_tag<planner::Assign>(update.change) || type_matches_tag<planner::ClearColumn>(update.change)) {
                        count_once(bytes, cell_id(row, update.col_idx), size);
                    } else {
                        bytes.total += size;
                    }
                }
            }
        }
    }

    U64 batch_bytes(const DynamicArray<BoundWrite>& writes) {
        StoredBytes bytes;
        for (const BoundWrite& write : writes) {
            if (type_matches_tag<PartitionWrite>(write.change)) {
                count_partition(bytes, get<PartitionWrite>(write.change), *write.table);
            } else {
                count_mutation(bytes, get<planner::BoundMutation>(write.change), *write.table);
            }
        }
        return bytes.total;
    }

    AutoString8 batch_size_warning(const DynamicArray<BoundWrite>& writes, U64 bytes) {
        DynamicArray<AutoString8> tables;
        for (const BoundWrite& write : writes) {
            AutoString8 name = AutoString8(write.keyspace) + "." + write.table->name;
            if (!contains(tables, name)) {
                push_back(tables, move(name));
            }
        }
        return "Batch for ["_as + join(tables, ", ") + "] is of size " + to_str(bytes) + " bytes, exceeding specified threshold of " + to_str(WARN_BATCH_BYTES) + " bytes by " + to_str(bytes - WARN_BATCH_BYTES) + " bytes.";
    }
}
