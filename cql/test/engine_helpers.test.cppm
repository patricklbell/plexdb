export module cql.test.engine_helpers;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine;

using namespace plexdb;

export namespace cql::test {
    // A SELECT's result as delivered to its sink, each row rendered as its values joined by ", ".
    struct CollectedRows {
        U64                                begins = 0;
        DynamicArray<engine::ResultColumn> columns;
        DynamicArray<AutoString8>          rows;
    };

    engine::RowSink collect_rows(CollectedRows& rows);
    engine::RowSink discard_rows();
}
