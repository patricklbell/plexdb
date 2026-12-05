module;
#include <coroutine>

module plexdb.pager;

import :internal;

import plexdb.base;
import plexdb.arena;

namespace plexdb::pager {
    U32 open_reader(Readers& readers, U64 snap) {
        if (readers.free_slots.length == 0) {
            auto* fresh = arena::push_array_no_zero<ReaderSlot>(readers.arena, 1);
            *fresh      = ReaderSlot{.slot = U32(readers.slots.length)};
            push_back(readers.slots, fresh);
            push_back(readers.free_slots, fresh->slot);
        }
        U32 slot = readers.free_slots[readers.free_slots.length - 1];
        pop_back(readers.free_slots);

        ReaderSlot& state = *readers.slots[slot];
        state.active      = true;
        state.snap        = snap;
        state.ticket      = ++readers.ticket;
        state.node.value  = &state;
        push_back(readers.active, &state.node);
        return slot;
    }

    ReaderSlot& reader_at(Readers& readers, U32 slot, U32 generation) {
        assert_true(slot < readers.slots.length, "invalid transaction handle");
        ReaderSlot& state = *readers.slots[slot];
        assert_true(state.active && state.generation == generation, "transaction handle used after its transaction ended");
        return state;
    }

    void end_reader(Readers& readers, U32 slot) {
        ReaderSlot& state = *readers.slots[slot];
        assert_true(state.active, "reader ended twice");
        remove(readers.active, &state.node);
        state.active = false;
        state.generation++;
        push_back(readers.free_slots, slot);
    }

    U64 horizon(const Readers& readers, const Watermarks& marks) {
        return readers.active.length > 0 ? readers.active.head->value->snap : marks.durable;
    }

    bool checkpoint_holds(const CheckpointState& checkpoint, U64 idx) {
        return checkpoint.pages != nullptr && find(*checkpoint.pages, idx) != nullptr;
    }

    U64 page_horizon(const CheckpointState& checkpoint, U64 horizon, U64 idx) {
        return checkpoint_holds(checkpoint, idx) ? min(horizon, checkpoint.snap) : horizon;
    }
}
