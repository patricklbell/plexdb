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

    // @profile bounded, as it runs for every page of every commit: few readers are much older than
    // the rest, and past them the answer is yes
    bool has_snapshot_within(const Readers& readers, U64 from, U64 to) {
        constexpr U64 MAX_INSPECTED = 8;

        const Deque<ReaderSlot*>::Node* node = readers.active.head;
        for (U64 i = 0; i < MAX_INSPECTED && node != nullptr && node->value->snap < from; i++) {
            node = node->next;
        }
        return node != nullptr && node->value->snap < to;
    }
}
