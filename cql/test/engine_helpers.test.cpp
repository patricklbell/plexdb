module cql.test.engine_helpers;

import cql.column_types;
import cql.engine.column_value;

using namespace cql::column_types;

namespace cql::test {
    static void collect_begin(void* context, const engine::ResultSpec& spec) {
        auto& rows = *static_cast<CollectedRows*>(context);
        rows.begins += 1;
        clear(rows.columns);
        for (const auto& column : spec.columns) {
            push_back(rows.columns, column);
        }
    }

    static void collect_row(void* context, TArrayView<const ColumnValue> values) {
        auto&       rows = *static_cast<CollectedRows*>(context);
        AutoString8 text{""};
        String8     separator = "";
        for (U64 i = 0; i < values.length; i++) {
            text      = text + separator + to_str(values[i], rows.columns[i].type);
            separator = ", ";
        }
        push_back(rows.rows, move(text));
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
