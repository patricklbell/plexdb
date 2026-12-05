module keyvalue.engine;

import plexdb.base;
import plexdb.dynamic.containers;

namespace keyvalue::engine {
    ExecutionResult create_not_found() {
        ExecutionResult r;
        r.status = ExecutionStatus::NotFound;
        return r;
    }
    ExecutionResult create_close() {
        ExecutionResult r;
        r.status = ExecutionStatus::Close;
        return r;
    }
    ExecutionResult create_error(AutoString8 msg) {
        ExecutionResult r;
        r.status        = ExecutionStatus::Error;
        r.error_message = move(msg);
        return r;
    }
    ExecutionResult create_simple(String8 s) {
        ExecutionResult r;
        r.kind = ResultKind::SimpleStr;
        r.str  = s;
        return r;
    }
    ExecutionResult create_bulk(AutoString8 s) {
        ExecutionResult r;
        r.kind = ResultKind::BulkStr;
        r.str  = move(s);
        return r;
    }
    ExecutionResult create_int(S64 n) {
        ExecutionResult r;
        r.kind    = ResultKind::Int;
        r.integer = n;
        return r;
    }
    ExecutionResult create_arr(DynamicArray<AutoString8> a) {
        ExecutionResult r;
        r.kind = ResultKind::Arr;
        r.arr  = move(a);
        return r;
    }
    ExecutionResult create_null_arr(DynamicArray<Optional<AutoString8>> a) {
        ExecutionResult r;
        r.kind     = ResultKind::NullArr;
        r.null_arr = move(a);
        return r;
    }
    ExecutionResult create_scan(AutoString8 cursor, DynamicArray<AutoString8> keys) {
        ExecutionResult r;
        r.kind   = ResultKind::Scan;
        r.cursor = move(cursor);
        r.arr    = move(keys);
        return r;
    }
}
