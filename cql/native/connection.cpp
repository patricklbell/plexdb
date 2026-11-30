module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.native.connection;

import plexdb.base;
import plexdb.os;
import plexdb.os.uring;
import plexdb.aio;
import plexdb.dynamic.containers;
import plexdb.btree;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.coroutine;
import plexdb.tcp;
import plexdb.pager;

import cql.crc;
import cql.parsers;
import cql.column_types;
import cql.engine;
import cql.engine.types;
import cql.engine.column_value;
import cql.engine.statements;
import cql.engine.evaluator;
import cql.engine.io;
import cql.native.wire;
import cql.log;
import cql.lz4;

import xxhash;
import cql.native.protocol;
import cql.native.auth;

using namespace cql::column_types;

namespace cql::native {
    // ========================================================================
    // write lock
    // ========================================================================
    struct LockWaiter {
        std::coroutine_handle<> handle{};
    };

    static void remove_waiter(WriteLock* l, LockWaiter* w) {
        for (U64 i = 0; i < l->waiters.length; i++) {
            if (l->waiters[i].address() == w->handle.address()) {
                for (U64 j = i + 1; j < l->waiters.length; j++) {
                    l->waiters[j - 1] = l->waiters[j];
                }
                pop_back(l->waiters);
                return;
            }
        }
    }

    coroutine::Task<> lock(WriteLock& l) {
        if (!l.held) {
            l.held = true;
            co_return;
        }
        ZoneScopedNC("conn::write_lock_wait", 0xC04040);
        LockWaiter  w{};
        WriteLock*  lp = &l;
        LockWaiter* wp = &w;
        // @note ownership is handed over by unlock(), so `held` stays true on resume
        co_await coroutine::Awaitable{
            [lp, wp](std::coroutine_handle<> h) {
                wp->handle = h;
                push_back(lp->waiters, h);
            },
            []() {},
            [lp, wp]() {
                remove_waiter(lp, wp);
            }
        };
    }

    void unlock(WriteLock& l) {
        assert_true(l.held, "unlock of a write lock that is not held");
        if (l.waiters.length == 0) {
            l.held = false;
            return;
        }
        std::coroutine_handle<> next = l.waiters[0];
        for (U64 j = 1; j < l.waiters.length; j++) {
            l.waiters[j - 1] = l.waiters[j];
        }
        pop_back(l.waiters);
        next.resume();
    }
}
