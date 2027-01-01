module;
#include <coroutine>

export module cql.native.request_slots;

import plexdb.base;
import plexdb.coroutine;

using namespace plexdb;

export namespace cql::native {
    // Limits the requests of all connections that run at once, first come first served.
    // @profile every running request keeps its own memory in use: with more than the CPU caches
    // hold, each takes several times longer
    struct RequestSlots {
        U64                  limit   = 1024;
        U64                  taken   = 0;
        U64                  stalled = 0; // requests that wait for their client to read
        coroutine::WaitQueue waiters{};
    };

    // gives the slot back when destroyed
    struct RequestSlot {
        RequestSlots* slots = nullptr;

        explicit RequestSlot(RequestSlots& slots);
        RequestSlot(RequestSlot&& other) noexcept;
        RequestSlot(const RequestSlot&)            = delete;
        RequestSlot& operator=(const RequestSlot&) = delete;
        RequestSlot& operator=(RequestSlot&&)      = delete;
        ~RequestSlot();
    };

    coroutine::Task<RequestSlot> take_slot(RequestSlots& slots);

    // Lends out a slot while it exists: clients that stop reading must not keep the others waiting.
    struct StalledRequest {
        RequestSlots& slots;

        explicit StalledRequest(RequestSlots& slots);
        StalledRequest(const StalledRequest&)            = delete;
        StalledRequest& operator=(const StalledRequest&) = delete;
        ~StalledRequest();
    };
}
