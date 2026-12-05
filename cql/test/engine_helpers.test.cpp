module cql.test.engine_helpers;

namespace cql::test {
    static void collect_begin(void* context, const engine::ResultSpec& spec) {
        auto& rows = *static_cast<CollectedRows*>(context);
        for (const auto& column : spec.columns) {
            push_back(rows.columns, column.name);
        }
    }

    static void collect_row(void* context, TArrayView<const ColumnValue> values) {
        auto&                     rows = *static_cast<CollectedRows*>(context);
        DynamicArray<ColumnValue> row;
        for (const auto& value : values) {
            push_back(row, value);
        }
        push_back(rows.rows, move(row));
    }

    engine::RowSink collect_rows(CollectedRows& rows) {
        return {.context = &rows, .begin = collect_begin, .row = collect_row};
    }

    static void ignore_begin(void*, const engine::ResultSpec&) {
    }
    static void ignore_row(void*, TArrayView<const ColumnValue>) {
    }

    engine::RowSink discard_rows() {
        return {.context = nullptr, .begin = ignore_begin, .row = ignore_row};
    }
}
