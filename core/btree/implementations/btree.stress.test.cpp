#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <algorithm>
#include <deque>
#include <map>
#include <vector>

#include <plexdb/test_macros/test_macros.h>

import plexdb.base;
import plexdb.os;
import plexdb.arena;
import plexdb.btree;
import plexdb.btree.algorithm;
import plexdb.btree.constraint;
import plexdb.btree.node;
import plexdb.btree.slots;
import plexdb.btree.types;
import plexdb.pager;
import plexdb.test.pager_helpers;

using namespace plexdb;
using namespace plexdb::btree;

namespace {
    struct Rng {
        U64 state;

        explicit Rng(U64 seed)
            : state(seed) {
        }

        U64 next() {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            return state;
        }

        U64 below(U64 n) {
            return next() % n;
        }
    };

    enum class Op {
        Insert,
        Remove,
        Find
    };

    Op pick_op(Rng& rng, bool oracle_empty) {
        if (oracle_empty) {
            return Op::Insert;
        }
        U64 r = rng.below(10);
        if (r < 5) {
            return Op::Insert;
        }
        if (r < 8) {
            return Op::Find;
        }
        return Op::Remove;
    }
}

PAGER_TEST_CASE("btree stress", "[plexdb.btree.stress]") {
    SECTION("in-memory fixed U64 key/value: randomized insert/remove/find matches oracle") {
        U32 node_sizes[] = {80, 96, 112, 128, 144, 200, 256};
        for (U32 node_size : node_sizes) {
            CAPTURE(node_size);
            BTreeInMemory      t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(U64)>{}, node_size);
            std::map<U64, U64> oracle;
            Rng                rng{0x9e3779b97f4a7c15ull ^ node_size};

            constexpr int key_space = 400;
            constexpr int steps     = 3000;
            for (int step = 0; step < steps; step++) {
                Op  op = pick_op(rng, oracle.empty());
                U64 k  = rng.below(key_space);

                if (op == Op::Insert) {
                    U64 v = rng.next();
                    co_await tinsert(t, k, v);
                    oracle[k] = v;
                } else if (op == Op::Remove) {
                    auto it = oracle.begin();
                    std::advance(it, rng.below(static_cast<U64>(oracle.size())));
                    U64 rk = it->first;
                    oracle.erase(it);
                    bool removed = co_await remove(t, rk);
                    REQUIRE(removed);
                } else {
                    auto found    = co_await tfind<U64>(t, k);
                    auto oit      = oracle.find(k);
                    bool expected = oit != oracle.end();
                    CAPTURE(step, k);
                    REQUIRE(found.has_value() == expected);
                    if (expected) {
                        REQUIRE(*found == oit->second);
                    }
                }
            }

            REQUIRE(co_await size(t) == static_cast<U64>(oracle.size()));
            for (auto& [k, v] : oracle) {
                auto found = co_await tfind<U64>(t, k);
                CAPTURE(k);
                REQUIRE(found.has_value());
                REQUIRE(*found == v);
            }

            auto it        = co_await begin<U64>(t);
            auto end_      = end<U64>(t);
            auto oracle_it = oracle.begin();
            while (it != end_) {
                REQUIRE(oracle_it != oracle.end());
                REQUIRE(it.key() == oracle_it->first);
                REQUIRE(*it == oracle_it->second);
                ++oracle_it;
                co_await it.advance();
            }
            REQUIRE(oracle_it == oracle.end());
        }
    }

    SECTION("in-memory varlen key/value: randomized insert/remove/find matches oracle") {
        // Node sizes chosen so a full node can always split into two non-empty
        // halves (and, for internal nodes, still extract a separator) even at
        // max key/value length; smaller sizes can produce a full node with only
        // 1-2 entries, which no split point can satisfy (an entry too large for
        // its node), which this test does not exercise.
        U32 node_sizes[] = {160, 200, 256, 320};
        for (U32 node_size : node_sizes) {
            CAPTURE(node_size);
            BTreeInMemory<VarlenKeyPolicy<>, VarlenValuePolicy> t(VarlenKeyPolicy<>{}, VarlenValuePolicy{}, node_size);
            std::map<std::vector<U8>, std::vector<U8>>          oracle;
            Rng                                                 rng{0xbf58476d1ce4e5b9ull ^ node_size};

            auto random_bytes = [&](U64 max_len) {
                std::vector<U8> bytes(1 + rng.below(max_len));
                for (auto& b : bytes) {
                    b = static_cast<U8>(rng.next());
                }
                return bytes;
            };

            constexpr int steps = 2000;
            for (int step = 0; step < steps; step++) {
                Op op = pick_op(rng, oracle.empty());

                if (op == Op::Insert) {
                    std::vector<U8> key   = random_bytes(8);
                    std::vector<U8> value = random_bytes(16);
                    co_await insert(t, {key.data(), static_cast<U16>(key.size())}, {value.data(), static_cast<U16>(value.size())});
                    oracle[key] = value;
                } else if (op == Op::Remove) {
                    auto it = oracle.begin();
                    std::advance(it, rng.below(static_cast<U64>(oracle.size())));
                    std::vector<U8> rk = it->first;
                    oracle.erase(it);
                    bool removed = co_await remove(t, {rk.data(), static_cast<U16>(rk.size())});
                    REQUIRE(removed);
                } else {
                    std::vector<U8> key = random_bytes(8);
                    U8              buf[32];
                    U16             sz       = 0;
                    bool            found    = co_await find(t, {key.data(), static_cast<U16>(key.size())}, buf, sizeof(buf), &sz);
                    auto            oit      = oracle.find(key);
                    bool            expected = oit != oracle.end();
                    CAPTURE(step);
                    REQUIRE(found == expected);
                    if (expected) {
                        REQUIRE(sz == oit->second.size());
                        REQUIRE(std::equal(buf, buf + sz, oit->second.data()));
                    }
                }
            }

            REQUIRE(co_await size(t) == static_cast<U64>(oracle.size()));
            for (auto& [k, v] : oracle) {
                U8   buf[32];
                U16  sz    = 0;
                bool found = co_await find(t, {k.data(), static_cast<U16>(k.size())}, buf, sizeof(buf), &sz);
                REQUIRE(found);
                REQUIRE(sz == v.size());
                REQUIRE(std::equal(buf, buf + sz, v.data()));
            }
        }
    }

    SECTION("paged fixed U64 key/value: randomized insert/remove within one transaction matches oracle") {
        U32 page_sizes[] = {128, 200, 256};
        for (U32 page_size : page_sizes) {
            CAPTURE(page_size);
            os::File pfile(os::file_tmp());
            os::File pfile_wal(os::file_tmp());
            Pager    pager;
            co_await create_test_pager(pager, pfile, pfile_wal, static_cast<U64>(page_size));
            pager::WriteTx tx          = co_await pager::begin_write(pager);
            U64            header_page = co_await btree::create_paged(tx.handle, FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(U64)>{});
            BTreePaged     t(tx.handle, header_page, FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(U64)>{});

            std::map<U64, U64> oracle;
            Rng                rng{0x2545f4914f6cdd1dull ^ page_size};

            constexpr int key_space = 250;
            constexpr int steps     = 1500;
            for (int step = 0; step < steps; step++) {
                Op  op = pick_op(rng, oracle.empty());
                U64 k  = rng.below(key_space);

                if (op == Op::Insert) {
                    U64 v = rng.next();
                    co_await tinsert(t, k, v);
                    oracle[k] = v;
                } else if (op == Op::Remove) {
                    auto it = oracle.begin();
                    std::advance(it, rng.below(static_cast<U64>(oracle.size())));
                    U64 rk = it->first;
                    oracle.erase(it);
                    bool removed = co_await remove(t, rk);
                    REQUIRE(removed);
                } else {
                    auto found    = co_await tfind<U64>(t, k);
                    auto oit      = oracle.find(k);
                    bool expected = oit != oracle.end();
                    CAPTURE(step, k);
                    REQUIRE(found.has_value() == expected);
                    if (expected) {
                        REQUIRE(*found == oit->second);
                    }
                }
            }

            REQUIRE(co_await size(t) == static_cast<U64>(oracle.size()));
            for (auto& [k, v] : oracle) {
                auto found = co_await tfind<U64>(t, k);
                CAPTURE(k);
                REQUIRE(found.has_value());
                REQUIRE(*found == v);
            }

            co_await pager::commit(move(tx));
            co_await close_test_pager(pager);
        }
    }
}

// ============================================================================
// entries of any size
// ============================================================================
namespace {
    using Bytes = std::vector<U8>;

    TArrayView<const U8, U16> view(const Bytes& bytes) {
        return {const_cast<U8*>(bytes.data()), static_cast<U16>(bytes.size())};
    }

    Bytes bytes_of(TArrayView<const U8, U16> view) {
        return Bytes(view.ptr, view.ptr + view.length);
    }
    Bytes bytes_of(U64 key) {
        return Bytes(reinterpret_cast<U8*>(&key), reinterpret_cast<U8*>(&key) + sizeof(key));
    }

    // Checks the order of every key against the separators around it, the links between siblings
    // and the fill of the nodes, and returns the count of entries.
    template<BTree BT>
    coroutine::Task<U64> checked_size(BT& t) {
        using Key    = BTreeKeyType<BT>;
        auto   kp    = key_policy(t);
        auto   vp    = value_policy(t);
        U32    ns    = node_size(t);
        Header h     = *(co_await read_header(t));
        U64    count = 0;

        struct Subtree {
            NodeRef      ref;
            const Bytes* low;
            const Bytes* high;
        };
        std::deque<Bytes>    separators;
        std::vector<Subtree> level = {
            {h.root, nullptr, nullptr}
        };
        auto key = [&](const Bytes& b) -> Key {
            return read_key(kp, b.data(), U16(b.size()));
        };
        for (U64 depth = 0; depth <= h.depth; depth++) {
            bool                 is_leaf = depth == h.depth;
            std::vector<Subtree> below;
            for (size_t i = 0; i < level.size(); i++) {
                const Node* node = co_await read_node(t, level[i].ref);
                CHECK(node->prev == (i > 0 ? level[i - 1].ref : 0));
                CHECK(node->next == (i + 1 < level.size() ? level[i + 1].ref : 0));
                REQUIRE((node->key_count > 0 || h.depth == 0));

                const Bytes* low = level[i].low;
                for (CountType j = 0; j < node->key_count; j++) {
                    Cell cell;
                    bool is_overflow = false;
                    bool is_slotted  = false;
                    with_page(node, ns, kp, vp, is_leaf, [&](auto page) {
                        CHECK(used_bytes(page) <= capacity_bytes(page));
                        cell        = cell_at(page, j);
                        is_overflow = has_overflow_key(page, cell);
                        is_slotted  = SameAs<decltype(page), SlottedPage>;
                    });
                    Bytes& stored = separators.emplace_back(cell.key_length);
                    if (is_overflow) {
                        co_await read_overflow(t, os::memory_cast<NodeRef>(cell.key), stored.data(), cell.key_length);
                    } else {
                        os::memory_copy(stored.data(), cell.key, cell.key_length);
                    }
                    if (is_slotted) {
                        REQUIRE(cell.head == key_head(kp, key(stored)).bits);
                    }
                    if (low != nullptr) {
                        // the first key of a leaf can equal the separator left of it
                        Ordering o = compare_key(kp, key(*low), key(stored));
                        REQUIRE((o == Ordering::Less || (is_leaf && j == 0 && o == Ordering::Equal)));
                    }
                    if (level[i].high != nullptr) {
                        REQUIRE(compare_key(kp, key(stored), key(*level[i].high)) == Ordering::Less);
                    }
                    if (!is_leaf) {
                        below.push_back({internal_child(node, ns, kp, vp, j), low, &stored});
                    }
                    low = &stored;
                }
                if (is_leaf) {
                    count += node->key_count;
                } else {
                    below.push_back({internal_child(node, ns, kp, vp, node->key_count), low, level[i].high});
                }
            }
            level = std::move(below);
        }
        co_return count;
    }

    // compares a tree with a map through random writes, then through every way to read it
    template<BTree BT>
    coroutine::Task<void> compare_with_map(BT& t, Rng& rng, auto random_key, auto random_value, auto key_bytes) {
        using Key   = decltype(random_key());
        auto as_key = [](const Key& key) -> BTreeKeyType<BT> {
            if constexpr (SameAs<Key, Bytes>) {
                return view(key);
            } else {
                return key;
            }
        };

        std::map<Key, Bytes> oracle;
        constexpr int        steps = 1500;
        for (int step = 0; step < steps; step++) {
            // grows, then shrinks, then grows again
            bool grow = (step * 3 / steps) % 2 == 0;
            if (oracle.empty() || rng.below(10) < (grow ? 7u : 2u)) {
                // overwrites a stored entry now and then
                Key key = random_key();
                if (!oracle.empty() && rng.below(4) == 0) {
                    key = std::next(oracle.begin(), rng.below(oracle.size()))->first;
                }
                Bytes value = random_value();
                if (rng.below(2) == 0) {
                    co_await insert(t, as_key(key), view(value));
                } else {
                    Place         place;
                    UniquePtr<U8> overflow;
                    co_await locate(t, as_key(key), place);
                    auto stored = co_await view_at(t, place, overflow);
                    REQUIRE(stored.has_value() == oracle.contains(key));
                    REQUIRE((!stored || bytes_of(*stored) == oracle[key]));
                    co_await insert_at(t, place, as_key(key), view(value));
                }
                oracle[key] = value;
            } else {
                auto it = std::next(oracle.begin(), rng.below(oracle.size()));
                REQUIRE(co_await remove(t, as_key(it->first)));
                oracle.erase(it);
            }
            if (step % 100 == 0) {
                REQUIRE(co_await checked_size(t) == oracle.size());
            }
        }
        REQUIRE(co_await size(t) == oracle.size());
        REQUIRE(co_await checked_size(t) == oracle.size());

        for (auto& [key, value] : oracle) {
            Bytes out(value.size() + 1);
            U16   length = 0;
            REQUIRE(co_await find(t, as_key(key), out.data(), U16(out.size()), &length));
            out.resize(length);
            REQUIRE(out == value);
            for (U8& b : value) {
                b ^= 1;
            }
            REQUIRE(co_await update(t, as_key(key), view(value)));
        }

        auto expected = oracle.begin();
        for (auto it = co_await begin<U8>(t); it != end<U8>(t); co_await it.advance(), ++expected) {
            REQUIRE(expected != oracle.end());
            REQUIRE(bytes_of(it.key()) == key_bytes(expected->first));
            REQUIRE(bytes_of(it.value()) == expected->second);
        }
        REQUIRE(expected == oracle.end());
        auto reversed = oracle.rbegin();
        for (auto it = co_await rbegin<U8>(t); it != rend<U8>(t); co_await it.advance(), ++reversed) {
            REQUIRE(reversed != oracle.rend());
            REQUIRE(bytes_of(it.key()) == key_bytes(reversed->first));
        }
        REQUIRE(reversed == oracle.rend());

        auto check_at = [&](const auto& it, auto expected) {
            REQUIRE((it == end<U8>(t)) == (expected == oracle.end()));
            if (expected != oracle.end()) {
                REQUIRE(bytes_of(it.key()) == key_bytes(expected->first));
            }
        };
        for (int i = 0; i < 200 && !oracle.empty(); i++) {
            Key  key    = i % 2 == 0 ? random_key() : std::next(oracle.begin(), rng.below(oracle.size()))->first;
            auto lower  = oracle.lower_bound(key);
            auto upper  = oracle.upper_bound(key);
            auto before = [&](auto it) {
                return it == oracle.begin() ? oracle.end() : std::prev(it);
            };
            check_at(co_await find_it<U8, SearchStrategy::RequireEquality>(t, as_key(key)), oracle.find(key));
            check_at(co_await find_it<U8, SearchStrategy::FirstGreaterEqual>(t, as_key(key)), lower);
            check_at(co_await find_it<U8, SearchStrategy::FirstGreater>(t, as_key(key)), upper);
            check_at(co_await find_it<U8, SearchStrategy::LastLess>(t, as_key(key)), before(lower));
            check_at(co_await find_it<U8, SearchStrategy::LastLessEqual>(t, as_key(key)), before(upper));
        }

        if (rng.below(2) == 0) {
            co_await truncate(t);
            REQUIRE(co_await checked_size(t) == 0);
        }
    }
}

PAGER_TEST_CASE("trees with entries of any size match a map", "[plexdb.btree.stress]") {
    U64 seed = GENERATE(range(U64(1), U64(16)));
    U32 node = GENERATE(160, 256, 512, 1024);
    CAPTURE(seed, node);
    Rng rng{0x9e3779b97f4a7c15ull * seed + node};

    // mostly short, and otherwise near the longest stored in a node or up to a few pages long
    auto random_bytes = [&](U16 limit) {
        U64 length = 1 + rng.below(8);
        if (rng.below(6) == 0) {
            length = max(U64(limit), 4_u64) - 3 + rng.below(6);
        } else if (rng.below(12) == 0) {
            length = 1 + rng.below(3 * node);
        }
        // few distinct leading bytes, so that keys share long prefixes
        Bytes bytes(length, U8(rng.below(3)));
        for (size_t i = length > 4 ? length - 4 : 0; i < length; i++) {
            bytes[i] = U8(rng.next() >> 32);
        }
        return bytes;
    };
    auto same_bytes = [](const Bytes& key) {
        return key;
    };
    auto fixed_bytes = [](U64 key) {
        return bytes_of(key);
    };

    SECTION("varlen keys, varlen values") {
        BTreeInMemory t(VarlenKeyPolicy<>{}, VarlenValuePolicy{}, node);
        CellLimits    limits = cell_limits(node, t.kp, t.vp);
        co_await compare_with_map(t, rng, [&] { return random_bytes(limits.key); }, [&] { return random_bytes(limits.value); }, same_bytes);
    }
    SECTION("varlen keys, fixed values") {
        BTreeInMemory t(VarlenKeyPolicy<>{}, FixedValuePolicy<8>{}, node);
        CellLimits    limits = cell_limits(node, t.kp, t.vp);
        co_await compare_with_map(t, rng, [&] { return random_bytes(limits.key); }, [&] { return bytes_of(rng.next()); }, same_bytes);
    }
    SECTION("fixed keys, varlen values") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, VarlenValuePolicy{}, node);
        CellLimits    limits = cell_limits(node, t.kp, t.vp);
        co_await compare_with_map(t, rng, [&] { return rng.below(2000); }, [&] { return random_bytes(limits.value); }, fixed_bytes);
    }
    SECTION("fixed keys, fixed values") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<8>{}, node);
        co_await compare_with_map(t, rng, [&] { return rng.below(2000); }, [&] { return bytes_of(rng.next()); }, fixed_bytes);
    }
}
