module;
#include <coroutine>

module cql.native.request_slots;

namespace cql::native {
    static bool slot_free(const RequestSlots& slots) {
        return slots.taken < max(slots.limit, 1_u64) + slots.stalled;
    }

    // @note the slot is taken for the waiter here, so nobody else can take it before it runs
    static void pass_on_free_slot(RequestSlots& slots) {
        if (slot_free(slots) && !coroutine::empty(slots.waiters)) {
            slots.taken++;
            coroutine::wake_one(slots.waiters);
        }
    }

    RequestSlot::RequestSlot(RequestSlots& slots)
        : slots(&slots) {
    }

    RequestSlot::RequestSlot(RequestSlot&& other) noexcept
        : slots(exchange(other.slots, nullptr)) {
    }

    RequestSlot::~RequestSlot() {
        if (slots != nullptr) {
            slots->taken--;
            pass_on_free_slot(*slots);
        }
    }

    coroutine::Task<RequestSlot> take_slot(RequestSlots& slots) {
        if (slot_free(slots)) {
            slots.taken++;
        } else {
            co_await coroutine::wait(slots.waiters);
        }
        co_return RequestSlot{slots};
    }

    StalledRequest::StalledRequest(RequestSlots& slots)
        : slots(slots) {
        slots.stalled++;
        pass_on_free_slot(slots);
    }

    StalledRequest::~StalledRequest() {
        slots.stalled--;
    }
}
