export module plexdb.btree.policy;

import plexdb.base;
import plexdb.os;

export namespace plexdb::btree {
    // ========================================================================
    // key heads
    // ========================================================================
    // The leading bits of a key, in an order that agrees with compare_key: a key with a smaller head
    // is smaller, and equal heads tell nothing. Keys that compare equal have equal heads.
    // A search key that is a prefix of stored keys knows only the bits in `mask`; the others are 0.
    struct KeyHead {
        U64 bits = 0;
        U64 mask = 0;
    };

    // the first bytes as a big-endian number, zeroes past the end
    inline U64 leading_bits(const U8* bytes, U64 length) noexcept {
        U64 bits = 0;
        os::memory_copy(&bits, bytes, min(length, U64(sizeof(bits))));
        return __builtin_bswap64(bits);
    }

    // ========================================================================
    // default varlen comparator
    // ========================================================================
    struct LexicographicComparator {
        Ordering operator()(TArrayView<const U8, U16> a, TArrayView<const U8, U16> b) const noexcept {
            U16 min_len = min(a.length, b.length);
            S32 res     = os::memory_compare(a.ptr, b.ptr, min_len);
            if (res < 0) {
                return Ordering::Less;
            }
            if (res > 0) {
                return Ordering::Greater;
            }
            if (a.length < b.length) {
                return Ordering::Less;
            }
            if (a.length > b.length) {
                return Ordering::Greater;
            }
            return Ordering::Equal;
        }

        KeyHead head(TArrayView<const U8, U16> key) const noexcept {
            return {.bits = leading_bits(key.ptr, key.length), .mask = MAX_U64};
        }
    };

    // ========================================================================
    // concepts
    // ========================================================================
    template<typename P>
    concept KeyPolicy = requires {
        typename P::key_type;
        { P::is_fixed_size } -> ConvertibleTo<bool>;
    } && requires(const P& p, typename P::key_type a, typename P::key_type b, const U8* src, U16 len) {
        { stored_key_size(p, a) } -> SameAs<U16>;
        { read_key(p, src, len) } -> SameAs<typename P::key_type>;
        { compare_key(p, a, b) } -> SameAs<Ordering>;
        { key_head(p, a) } -> SameAs<KeyHead>;
    };

    template<typename P>
    concept ValuePolicy = requires {
        typename P::value_type;
        { P::is_fixed_size } -> ConvertibleTo<bool>;
    } && requires(const P& p, typename P::value_type v, U8* dst) {
        { stored_value_size(p, v) } -> SameAs<U16>;
        { write_value(p, dst, v) };
    };

    template<TriviallyCopyable T>
    struct FixedKeyPolicy {
        static_assert(sizeof(T) <= NumericLimits<U16>::max(), "key stride must fit in U16");

        using key_type                      = T;
        static constexpr bool is_fixed_size = true;
        static constexpr U16  key_stride    = sizeof(T);

        friend U16 stored_key_size(FixedKeyPolicy, T) noexcept {
            return sizeof(T);
        }
        friend T read_key(FixedKeyPolicy, const U8* src, U16 len) noexcept {
            assert_true(len == sizeof(T), "key length mismatch for fixed key policy");
            T k;
            os::memory_copy(&k, src, sizeof(T));
            return k;
        }
        friend Ordering compare_key(FixedKeyPolicy, T a, T b) noexcept {
            return a < b ? Ordering::Less : a > b ? Ordering::Greater
                                                  : Ordering::Equal;
        }
        // a type other than an unsigned integer gives its own with `head_bits`
        friend KeyHead key_head(FixedKeyPolicy, T k) noexcept {
            if constexpr (requires { { head_bits(k) } -> SameAs<U64>; }) {
                return {.bits = head_bits(k), .mask = MAX_U64};
            } else if constexpr (requires { U64{k}; }) {
                return {.bits = U64{k}, .mask = MAX_U64};
            } else {
                return {};
            }
        }
    };

    // @note lengths are 16-bit, so a key has at most 65535 bytes, as does a value
    template<typename Comparator = LexicographicComparator>
    struct VarlenKeyPolicy {
        using key_type                                 = TArrayView<const U8, U16>;
        static constexpr bool            is_fixed_size = false;
        [[no_unique_address]] Comparator comparator{};

        friend U16 stored_key_size(const VarlenKeyPolicy&, TArrayView<const U8, U16> k) {
            return k.length;
        }
        friend TArrayView<const U8, U16> read_key(const VarlenKeyPolicy&, const U8* src, U16 len) noexcept {
            return {const_cast<U8*>(src), len};
        }
        friend Ordering compare_key(const VarlenKeyPolicy& p, TArrayView<const U8, U16> a, TArrayView<const U8, U16> b) noexcept {
            return p.comparator(a, b);
        }
        friend KeyHead key_head(const VarlenKeyPolicy& p, TArrayView<const U8, U16> k) noexcept {
            if constexpr (requires { p.comparator.head(k); }) {
                return p.comparator.head(k);
            } else {
                return {};
            }
        }
    };

    template<U64 stride_byte_count>
    struct FixedValuePolicy {
        static_assert(stride_byte_count > 0 && stride_byte_count <= NumericLimits<U16>::max(), "value stride must be nonzero and fit in U16");

        using value_type                    = TArrayView<const U8, U16>;
        static constexpr bool is_fixed_size = true;
        static constexpr U16  value_stride  = stride_byte_count;

        friend U16 stored_value_size(FixedValuePolicy, TArrayView<const U8, U16> v) {
            assert_true_always(v.length <= stride_byte_count, "value too large for fixed stride");
            return stride_byte_count;
        }
        friend void write_value(FixedValuePolicy, U8* dst, TArrayView<const U8, U16> v) {
            assert_true_always(v.length <= static_cast<U16>(stride_byte_count), "value too large for fixed stride");
            os::memory_copy(dst, v.ptr, v.length);
            os::memory_zero(dst + v.length, stride_byte_count - v.length);
        }
    };

    struct VarlenValuePolicy {
        using value_type                    = TArrayView<const U8, U16>;
        static constexpr bool is_fixed_size = false;

        friend U16 stored_value_size(VarlenValuePolicy, TArrayView<const U8, U16> v) {
            return v.length;
        }
        friend void write_value(VarlenValuePolicy, U8* dst, TArrayView<const U8, U16> v) {
            os::memory_copy(dst, v.ptr, v.length);
        }
    };
}
