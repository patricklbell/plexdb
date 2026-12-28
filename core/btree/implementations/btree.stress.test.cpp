#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <algorithm>
#include <map>
#include <vector>

#include <plexdb/test_macros/test_macros.h>

import plexdb.base;
import plexdb.os;
import plexdb.arena;
import plexdb.btree;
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
            BTreeInMemory<VarlenKeyPolicy<>, VarlenValuePolicy<>> t(VarlenKeyPolicy<>{}, VarlenValuePolicy<>{}, node_size);
            std::map<std::vector<U8>, std::vector<U8>>            oracle;
            Rng                                                   rng{0xbf58476d1ce4e5b9ull ^ node_size};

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

// Mostly short keys with a few of the largest size, so replacing a separator often grows it a lot.
PAGER_TEST_CASE("a tree whose keys and values have very different sizes stays intact", "[plexdb.btree.stress]") {
    using Bytes = std::vector<U8>;
    U64 seed    = GENERATE(range(U64(1), U64(41)));
    U32 node    = GENERATE(256, 512, 1024);
    CAPTURE(seed, node);

    constexpr U16 max_value = 16;
    const U16     max_key   = max_varlen_key_bytes(node, max_value);
    Rng           rng{0x9e3779b97f4a7c15ull * seed + node};
    auto          view = [](const Bytes& b) {
        return TArrayView<const U8, U16>{const_cast<U8*>(b.data()), static_cast<U16>(b.size())};
    };
    auto bytes_of = [&](U64 length) {
        Bytes bytes(length);
        for (U8& b : bytes) {
            b = static_cast<U8>(rng.next() >> 32);
        }
        return bytes;
    };

    BTreeInMemory<VarlenKeyPolicy<>, VarlenValuePolicy<>> t(VarlenKeyPolicy<>{}, VarlenValuePolicy<>{}, node);
    std::map<Bytes, Bytes>                                oracle;
    for (int step = 0; step < 3000; step++) {
        // grows, then shrinks, then grows again
        bool grow = (step / 1000) % 2 == 0;
        if (oracle.empty() || rng.below(10) < (grow ? 7u : 3u)) {
            Bytes key   = bytes_of(rng.below(8) == 0 ? max_key : 3 + rng.below(6));
            Bytes value = bytes_of(rng.below(max_value + 1));
            co_await insert(t, view(key), view(value));
            oracle[key] = value;
        } else {
            auto it = oracle.begin();
            std::advance(it, rng.below(oracle.size()));
            REQUIRE(co_await remove(t, view(it->first)));
            oracle.erase(it);
        }
    }

    REQUIRE(co_await size(t) == oracle.size());
    for (const auto& [key, value] : oracle) {
        U8  buf[max_value];
        U16 length = 0;
        REQUIRE(co_await find(t, view(key), buf, sizeof(buf), &length));
        REQUIRE(Bytes(buf, buf + length) == value);
    }
    auto expected = oracle.begin();
    for (auto it = co_await begin<U8>(t); it != end<U8>(t); co_await it.advance()) {
        REQUIRE(expected != oracle.end());
        auto key = it.key();
        REQUIRE(Bytes(key.ptr, key.ptr + key.length) == expected->first);
        ++expected;
    }
    REQUIRE(expected == oracle.end());
}
