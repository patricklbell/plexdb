module;
#include <plexdb/macros/macros.h>

module plexdb.tcp.types;

import plexdb.os;
import plexdb.base;
import plexdb.coroutine;

namespace plexdb::tcp {
    void complete(IOWaiter& w, Error error, U32 count, const U8* received) {
        if (coroutine::empty(w.waiter)) {
            return;
        }
        w.result->error = error;
        w.result->count = count;
        if (received && w.out && error == Error::None) {
            DynamicArray<U8>& out = *w.out;
            if (out.capacity < out.length + count) {
                reserve(out, max(out.length + count, out.capacity * 2));
            }
            os::memory_copy(out.ptr + out.length, received, count);
            out.length += count;
        }
        w.result = nullptr;
        w.out    = nullptr;
        coroutine::wake_all(w.waiter);
    }

    bool still_open(const Connection& conn, U32 generation) {
        return !conn.closed && !conn.closing && conn.generation == generation;
    }
}
