module cql.engine.execute.paging;

namespace cql::engine {
    static constexpr U8 PAGING_STATE_VERSION = 1;

    static void put_u64(DynamicArray<U8>& out, U64 v) {
        for (int shift = 56; shift >= 0; shift -= 8) {
            push_back(out, U8(v >> shift));
        }
    }

    static void put_bytes(DynamicArray<U8>& out, const DynamicArray<U8>& bytes) {
        put_u64(out, bytes.length);
        for (U8 b : bytes) {
            push_back(out, b);
        }
    }

    struct StateReader {
        TArrayView<const U8> bytes;
        U64                  at = 0;
        bool                 ok = true;
    };

    static U8 get_u8(StateReader& r) {
        if (r.at >= r.bytes.length) {
            r.ok = false;
            return 0;
        }
        return r.bytes.ptr[r.at++];
    }

    static U64 get_u64(StateReader& r) {
        U64 v = 0;
        for (int i = 0; i < 8; i++) {
            v = (v << 8) | U64(get_u8(r));
        }
        return v;
    }

    static DynamicArray<U8> get_bytes(StateReader& r) {
        U64              n = get_u64(r);
        DynamicArray<U8> out;
        if (!r.ok || n > r.bytes.length - r.at) {
            r.ok = false;
            return out;
        }
        resize(out, n);
        for (U64 i = 0; i < n; i++) {
            out[i] = r.bytes.ptr[r.at++];
        }
        return out;
    }

    DynamicArray<U8> encode_paging_state(const PagingState& state) {
        DynamicArray<U8> out;
        push_back(out, PAGING_STATE_VERSION);
        put_u64(out, state.returned);
        put_u64(out, state.partition_count);
        put_bytes(out, state.counted_partition);
        push_back(out, U8(1));
        const PageCursor& c = state.cursor;
        push_back(out, U8(c.source));
        push_back(out, U8(c.inclusive));
        put_bytes(out, c.partition);
        put_bytes(out, c.clustering);
        put_bytes(out, c.index_key);
        put_u64(out, c.in_position);
        return out;
    }

    Optional<PagingState> decode_paging_state(TArrayView<const U8> bytes) {
        StateReader r{.bytes = bytes};
        if (get_u8(r) != PAGING_STATE_VERSION) {
            return {};
        }
        PagingState state;
        state.returned          = get_u64(r);
        state.partition_count   = get_u64(r);
        state.counted_partition = get_bytes(r);
        if (get_u8(r) != 1) {
            return {};
        }
        PageCursor& c         = state.cursor;
        U8          source    = get_u8(r);
        U8          inclusive = get_u8(r);
        c.partition           = get_bytes(r);
        c.clustering          = get_bytes(r);
        c.index_key           = get_bytes(r);
        c.in_position         = get_u64(r);
        if (!r.ok || r.at != bytes.length || source > U8(PageCursor::Source::Sorted) || inclusive > 1) {
            return {};
        }
        c.source    = PageCursor::Source(source);
        c.inclusive = inclusive == 1;
        return state;
    }
}
