export module cql.test.engine_helpers;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.column_types;
import cql.engine;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::test {
    // A SELECT's result, copied out of the sink it was delivered to.
    struct CollectedRows {
        DynamicArray<AutoString8>               columns;
        DynamicArray<DynamicArray<ColumnValue>> rows;
    };

    engine::RowSink collect_rows(CollectedRows& rows);
    engine::RowSink discard_rows();
}
