#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/benchmark/catch_benchmark.hpp>
#include <algorithm>
#include <array>
#include <cstring>
#include <vector>
#include <numeric>

#include <plexdb/test_macros/test_macros.h>

import plexdb.base;
import plexdb.os;
import plexdb.arena;
import plexdb.btree;
import plexdb.coroutine;
import plexdb.btree.print;
import plexdb.btree.types;
import plexdb.test.throwing_asserts;

using namespace plexdb;
using namespace plexdb::btree;

PAGER_TEST_CASE("insert", "[plexdb.btree.in-memory]") {
    SECTION("(internal=3,leaf=4) consecutive insertion") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 80u);

        for (int key = 0; key < 32; key++) {
            int value = 10 * key;
            co_await tinsert(t, key, value);

            for (int i = 0; i <= key; i++) {
                REQUIRE(*co_await tfind<int>(t, i) == 10 * i);
            }
        }
    }

    SECTION("(internal=7,leaf=5) consecutive insertion") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 144u);

        for (int key = 0; key < 32; key++) {
            int value = 10 * key;
            co_await tinsert(t, key, value);

            for (int i = 0; i <= key; i++) {
                REQUIRE(*co_await tfind<int>(t, i) == 10 * i);
            }
        }
    }

    SECTION("consecutive insertion with combinations of tree settings") {
        for (int max_leaf = 3; max_leaf <= 5; max_leaf++) {
            for (int max_internal = 3; max_internal <= 5; max_internal++) {
                U32           nb = static_cast<U32>(std::max(
                    sizeof(Node) + max_internal * sizeof(U64) + (max_internal + 1) * sizeof(NodeRef),
                    sizeof(Node) + max_leaf * (sizeof(U64) + sizeof(int))
                ));
                BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, nb);

                for (int key = 0; key < max_leaf * max_internal + 1; key++) {
                    int value = 10 * key;
                    co_await tinsert(t, key, value);

                    for (int i = 0; i <= key; i++) {
                        REQUIRE(*co_await tfind<int>(t, i) == 10 * i);
                    }
                }
            }
        }
    }

    SECTION("(internal=5,leaf=3) duplicate key insertion overwrites value") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 112u);

        for (int key = 0; key < 5; key++) {
            int value = 10 * key;
            co_await tinsert(t, key, value);
        }

        for (int key = 0; key < 5; key++) {
            int new_value = 100 * key;
            co_await tinsert(t, key, new_value);
        }

        for (int key = 0; key < 5; key++) {
            REQUIRE(*co_await tfind<int>(t, key) == 100 * key);
        }
    }

    SECTION("(internal=4,leaf=4) reverse insertion order") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 96u);

        for (int key = 31; key >= 0; key--) {
            int value = 10 * key;
            co_await tinsert(t, key, value);
        }

        // INFO(co_await to_str(create_tag<int>(&t)));

        for (int key = 0; key < 32; key++) {
            REQUIRE(*co_await tfind<int>(t, key) == 10 * key);
        }
    }

    SECTION("(internal=3,leaf=3) different value sizes and inhomogeneous inserts") {
        struct {
            int             key;
            std::vector<U8> value;
        } entries[] = {
            {0,    {1, 2, 3, 4}},
            {1,             {9}},
            {2, {5, 6, 7, 8, 9}},
            {3,             {0}},
            {4,        {42, 43}},
        };

        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<9>{}, 80u);

        U64 max_value_length = 0;
        for (auto& e : entries) {
            co_await insert(t, e.key, {e.value.data(), (U16)e.value.size()});
            max_value_length = max(max_value_length, e.value.size());
        }

        std::vector<U8> tmp;
        tmp.reserve(max_value_length);

        for (auto& e : entries) {
            tmp.resize(e.value.size());
            REQUIRE(co_await find(t, e.key, tmp.data(), (U16)tmp.size()));
            REQUIRE(tmp == e.value);
        }

        for (auto& e : entries) {
            co_await remove(t, e.key);
            for (auto& f : entries) {
                if (f.key != e.key && f.key > e.key) {
                    tmp.resize(f.value.size());
                    REQUIRE(co_await find(t, f.key, tmp.data(), (U16)tmp.size()));
                    REQUIRE(tmp == f.value);
                }
            }
        }
    }

    SECTION("varlen key and value basic insert, find, and remove") {
        BTreeInMemory<VarlenKeyPolicy<>, VarlenValuePolicy> t(
            VarlenKeyPolicy<>{}, VarlenValuePolicy{}, 256u
        );

        auto k = [](const char* s) {
            return TArrayView<const U8, U16>{reinterpret_cast<const U8*>(s), static_cast<U16>(strlen(s))};
        };

        co_await insert(t, k("apple"), k("fruit"));
        co_await insert(t, k("banana"), k("yellow fruit"));
        co_await insert(t, k("cherry"), k("red fruit"));

        U8  buf[64];
        U16 sz;
        REQUIRE(co_await find(t, k("apple"), buf, sizeof(buf), &sz));
        REQUIRE(std::equal(buf, buf + sz, reinterpret_cast<const U8*>("fruit")));

        REQUIRE(co_await find(t, k("banana"), buf, sizeof(buf), &sz));
        REQUIRE(std::equal(buf, buf + sz, reinterpret_cast<const U8*>("yellow fruit")));

        REQUIRE(!co_await find(t, k("grape"), buf, sizeof(buf)));

        co_await remove(t, k("banana"));
        REQUIRE(!co_await find(t, k("banana"), buf, sizeof(buf)));
        REQUIRE(co_await find(t, k("apple"), buf, sizeof(buf), &sz));
        REQUIRE(std::equal(buf, buf + sz, reinterpret_cast<const U8*>("fruit")));
    }
}

TEST_CASE("benchmark: insert", "[plexdb.btree.in-memory][!benchmark]") {
    BENCHMARK_ADVANCED("(internal=5,leaf=7) key with same value")(Catch::Benchmark::Chronometer meter) {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 112u);

        meter.measure([&t](int i) {
            run_test_task(tinsert(t, i, i));
        });
    };
}

PAGER_TEST_CASE("remove", "[plexdb.btree.in-memory]") {
    SECTION("(internal=3,leaf=4) consecutive deletion in order") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 80u);

        for (int key = 0; key < 32; key++) {
            int value = 10 * key;
            co_await tinsert(t, key, value);
            // INFO(co_await to_str(create_tag<int>(&t)));
        }

        for (int key = 0; key < 32; key++) {
            co_await remove(t, key);
            // INFO(co_await to_str(create_tag<int>(&t)));
            for (int i = key + 1; i < 32; i++) {
                REQUIRE(*co_await tfind<int>(t, i) == 10 * i);
            }
        }
    }

    SECTION("(internal=4,leaf=3) reverse deletion order") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 96u);

        for (int key = 0; key < 16; key++) {
            int value = 10 * key;
            co_await tinsert(t, key, value);
            // INFO(co_await to_str(create_tag<int>(&t)));
        }

        for (int key = 15; key >= 0; key--) {
            co_await remove(t, key);
            // INFO(co_await to_str(create_tag<int>(&t)));
            for (int i = 0; i < key; i++) {
                REQUIRE(*co_await tfind<int>(t, i) == 10 * i);
            }
        }
    }

    SECTION("consecutive deletion in order with combinations of tree settings") {
        for (int max_leaf = 3; max_leaf <= 5; max_leaf++) {
            for (int max_internal = 3; max_internal <= 5; max_internal++) {
                U32           nb = static_cast<U32>(std::max(
                    sizeof(Node) + max_internal * sizeof(U64) + (max_internal + 1) * sizeof(NodeRef),
                    sizeof(Node) + max_leaf * (sizeof(U64) + sizeof(int))
                ));
                BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, nb);

                for (int key = 0; key < max_leaf * max_internal * max_internal; key++) {
                    int value = 10 * key;
                    co_await tinsert(t, key, value);
                    // INFO(co_await to_str(create_tag<int>(&t)));
                }

                for (int key = 0; key < max_leaf * max_internal * max_internal; key++) {
                    co_await remove(t, key);
                    // INFO(co_await to_str(create_tag<int>(&t)));
                    for (int i = key + 1; i < max_leaf * max_internal * max_internal; i++) {
                        REQUIRE(*co_await tfind<int>(t, i) == 10 * i);
                    }
                }
            }
        }
    }

    SECTION("(internal=3,leaf=3) consecutive insertion, deletion permutations") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 80u);

        int kept = 3;
        for (int key = 0; key < kept; key++) {
            int value = 10 * key;
            co_await tinsert(t, key, value);
            // INFO(co_await to_str(create_tag<int>(&t)));
        }

        for (int max_key = kept; max_key <= 9; max_key++) {
            std::vector<int> elements(max_key - (kept - 1));
            std::iota(elements.begin(), elements.end(), kept);

            do {
                // insert in consecutive order
                for (int key = kept; key <= max_key; key++) {
                    int value = 10 * key;
                    co_await tinsert(t, key, value);
                    // INFO(co_await to_str(create_tag<int>(&t)));
                }

                // remove in permutation order
                for (size_t i = 0; i < elements.size(); i++) {
                    co_await remove(t, elements[i]);
                    // INFO(co_await to_str(create_tag<int>(&t)));
                    for (size_t j = i + 1; j < elements.size(); j++) {
                        REQUIRE(*co_await tfind<int>(t, elements[j]) == 10 * elements[j]);
                    }
                }

                CAPTURE(max_key);
                REQUIRE(t.header.size == static_cast<U64>(kept));
            } while (std::next_permutation(elements.begin(), elements.end()));
        }
    }

    SECTION("(internal=4, leaf=4) reinsertion after complete deletion") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 96u);

        for (int key = 0; key < 8; key++) {
            int value = 10 * key;
            co_await tinsert(t, key, value);
            INFO(co_await to_str(create_tag<int>(&t)));
        }

        for (int key = 0; key < 8; key++) {
            co_await remove(t, key);
            // INFO(co_await to_str(create_tag<int>(&t)));
        }

        for (int key = 0; key < 8; key++) {
            int value = 100 * key;
            co_await tinsert(t, key, value);
            // INFO(co_await to_str(create_tag<int>(&t)));
        }

        for (int key = 0; key < 8; key++) {
            REQUIRE(*co_await tfind<int>(t, key) == 100 * key);
        }
    }
}

PAGER_TEST_CASE("iterate", "[plexdb.btree.in-memory]") {
    SECTION("forward iteration visits all keys in order") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 80u);

        for (int key = 0; key < 32; key++) {
            co_await tinsert(t, key, 10 * key);
        }

        auto it           = co_await begin<int>(t);
        auto end_         = end<int>(t);
        int  expected_key = 0;
        while (it != end_) {
            REQUIRE(it.key() == static_cast<U64>(expected_key));
            REQUIRE(*it == 10 * expected_key);
            expected_key++;
            co_await it.advance();
        }
        REQUIRE(expected_key == 32);
    }

    SECTION("iteration over empty tree returns end immediately") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 80u);

        auto it   = co_await begin<int>(t);
        auto end_ = end<int>(t);
        REQUIRE(it == end_);
    }

    SECTION("iteration after removals skips removed keys") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 80u);

        for (int key = 0; key < 16; key++) {
            co_await tinsert(t, key, 10 * key);
        }
        for (int key = 0; key < 16; key += 2) {
            co_await remove(t, key);
        }

        auto it           = co_await begin<int>(t);
        auto end_         = end<int>(t);
        int  expected_key = 1;
        while (it != end_) {
            REQUIRE(it.key() == static_cast<U64>(expected_key));
            REQUIRE(*it == 10 * expected_key);
            expected_key += 2;
            co_await it.advance();
        }
        REQUIRE(expected_key == 17);
    }
}

PAGER_TEST_CASE("truncate", "[plexdb.btree.in-memory]") {
    SECTION("(internal=3,leaf=4) insert then truncate then insert again") {
        BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 80u);

        for (int key = 0; key < 32; key++) {
            int value = 10 * key;
            co_await tinsert(t, key, value);
        }
        REQUIRE(co_await size(t) == 32);

        co_await truncate(t);
        REQUIRE(co_await size(t) == 0);

        for (int key = 0; key < 64; key++) {
            int value = 10 * key;
            co_await tinsert(t, key, value);
        }
        REQUIRE(co_await size(t) == 64);
    }
}

namespace {
    // @note ranks a key equal to every key it is a prefix of, like a clustering key prefix
    struct PrefixComparator {
        Ordering operator()(TArrayView<const U8, U16> a, TArrayView<const U8, U16> b) const noexcept {
            U16 min_len = min(a.length, b.length);
            S32 res     = os::memory_compare(a.ptr, b.ptr, min_len);
            return res < 0 ? Ordering::Less : res > 0 ? Ordering::Greater
                                                      : Ordering::Equal;
        }
    };
}

PAGER_TEST_CASE("search by a key many keys compare equal to", "[plexdb.btree.in-memory]") {
    using Keys = VarlenKeyPolicy<PrefixComparator>;
    BTreeInMemory<Keys, FixedValuePolicy<sizeof(int)>> t(Keys{}, FixedValuePolicy<sizeof(int)>{}, 192u);

    std::vector<std::array<U8, 3>> keys;
    for (U8 group : {'a', 'b', 'c'}) {
        for (U8 i = 0; i < 40; i++) {
            keys.push_back({group, static_cast<U8>('0' + i / 10), static_cast<U8>('0' + i % 10)});
        }
    }
    int value = 0;
    for (const auto& key : keys) {
        co_await tinsert(t, TArrayView<const U8, U16>{key.data(), 3}, value++);
    }

    U8   prefix_b = 'b';
    auto prefix   = TArrayView<const U8, U16>{&prefix_b, 1};

    auto first = co_await find_it<int, SearchStrategy::FirstGreaterEqual>(t, prefix);
    REQUIRE(first != end<int>(t));
    CHECK(*first == 40);
    int count = 0;
    while (first != end<int>(t) && PrefixComparator{}(first.key(), prefix) == Ordering::Equal) {
        count++;
        co_await first.advance();
    }
    CHECK(count == 40);

    auto before = co_await find_it<int, SearchStrategy::LastLess>(t, prefix);
    REQUIRE(before != end<int>(t));
    CHECK(*before == 39);
}

namespace plexdb::btree {
    // counts the nodes that are read
    struct CountingTree : BTreeInMemory<FixedKeyPolicy<U64>, FixedValuePolicy<sizeof(int)>> {
        using BTreeInMemory::BTreeInMemory;
        std::vector<NodeRef> read;
    };

    static coroutine::Task<const Node*> read_node(CountingTree& t, const NodeRef& ref) {
        t.read.push_back(ref);
        return coroutine::finished_task(reinterpret_cast<const Node*>(ref));
    }
}

PAGER_TEST_CASE("a seek to a stored fixed-size key reads one node per level", "[plexdb.btree.in-memory]") {
    CountingTree t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(int)>{}, 128u);
    for (U64 key = 0; key < 500; key++) {
        co_await tinsert(t, key, int(key));
    }
    for (U64 key = 0; key < 500; key++) {
        t.read.clear();
        auto it = co_await find_it<int, SearchStrategy::FirstGreaterEqual>(t, key);
        REQUIRE(it != end<int>(t));
        CHECK(it.key() == key);
        std::ranges::sort(t.read);
        auto repeated = std::ranges::unique(t.read);
        CHECK(U64(repeated.begin() - t.read.begin()) == t.header.depth + 1);
    }
}

// ============================================================================
// entries that do not fit
// ============================================================================
static TArrayView<const U8, U16> view(const std::vector<U8>& bytes) {
    return {const_cast<U8*>(bytes.data()), static_cast<U16>(bytes.size())};
}

// whether the operation fails an assert
static coroutine::Task<bool> asserts(auto operation) {
    ThrowingAsserts throwing{};
    try {
        co_await operation();
    } catch (const AssertFailed&) {
        co_return true;
    }
    co_return false;
}

PAGER_TEST_CASE("nodes too small to hold four entries assert", "[plexdb.btree.in-memory][size]") {
    BTreeInMemory   t(VarlenKeyPolicy<>{}, FixedValuePolicy<8>{}, 96u);
    std::vector<U8> bytes(8, 1);
    REQUIRE(co_await asserts([&] { return insert(t, view(bytes), view(bytes)); }));
    REQUIRE(co_await size(t) == 0);
}

PAGER_TEST_CASE("a key and value of the longest length are stored whole", "[plexdb.btree.in-memory][size]") {
    BTreeInMemory   t(VarlenKeyPolicy<>{}, VarlenValuePolicy{}, 4096u);
    std::vector<U8> key(NumericLimits<U16>::max(), 1);
    std::vector<U8> value(NumericLimits<U16>::max(), 2);
    co_await insert(t, view(key), view(value));

    std::vector<U8> out(value.size());
    REQUIRE(co_await find(t, view(key), out.data(), U16(out.size())));
    REQUIRE(out == value);
    key.back() = 2;
    REQUIRE(!co_await find(t, view(key), out.data(), U16(out.size())));
}

PAGER_TEST_CASE("overwriting a value keeps the entries beside it", "[plexdb.btree.in-memory][size]") {
    std::vector<U8> keys[]   = {{1}, {2}, {3}};
    std::vector<U8> original = {1, 2, 3, 4};

    SECTION("varlen values") {
        BTreeInMemory t(VarlenKeyPolicy<>{}, VarlenValuePolicy{}, 256u);
        for (const auto& key : keys) {
            co_await insert(t, view(key), view(original));
        }

        auto is_stored = [&](const std::vector<U8>& key, const std::vector<U8>& expected) -> coroutine::Task<bool> {
            std::vector<U8> value(64);
            U16             length = 0;
            CHECK(co_await find(t, view(key), value.data(), 64, &length));
            value.resize(length);
            co_return value == expected;
        };

        SECTION("update asserts when the length changes") {
            std::vector<U8> other(GENERATE(3, 5), 9);
            REQUIRE(co_await asserts([&] { return update(t, view(keys[1]), view(other)); }));
            REQUIRE(co_await is_stored(keys[1], original));
        }

        SECTION("update replaces a value of the same length") {
            std::vector<U8> other(4, 9);
            REQUIRE(co_await update(t, view(keys[1]), view(other)));
            REQUIRE(co_await is_stored(keys[1], other));
        }

        SECTION("insert replaces a value of any length") {
            std::vector<U8> other(GENERATE(0, 3, 5, 40, 60), 9);
            co_await insert(t, view(keys[1]), view(other));
            REQUIRE(co_await size(t) == 3);
            REQUIRE(co_await is_stored(keys[1], other));
        }

        REQUIRE(co_await is_stored(keys[0], original));
        REQUIRE(co_await is_stored(keys[2], original));
    }

    SECTION("fixed values are padded with zeros") {
        BTreeInMemory   t(VarlenKeyPolicy<>{}, FixedValuePolicy<8>{}, 256u);
        std::vector<U8> short_value = {5};
        for (const auto& key : keys) {
            co_await insert(t, view(key), view(short_value));
        }

        bool use_update = GENERATE(false, true);
        CAPTURE(use_update);
        if (use_update) {
            REQUIRE(co_await update(t, view(keys[1]), view(original)));
        } else {
            co_await insert(t, view(keys[1]), view(original));
        }

        REQUIRE(*co_await tfind<U64>(t, view(keys[0])) == 5);
        REQUIRE(*co_await tfind<U64>(t, view(keys[1])) == 0x04030201);
        REQUIRE(*co_await tfind<U64>(t, view(keys[2])) == 5);

        std::vector<U8> too_long(9, 1);
        REQUIRE(co_await asserts([&] { return insert(t, view(keys[1]), view(too_long)); }));
        REQUIRE(co_await asserts([&] { return update(t, view(keys[1]), view(too_long)); }));
    }
}

PAGER_TEST_CASE("reading a value as a type of another size asserts", "[plexdb.btree.in-memory][size]") {
    BTreeInMemory t(FixedKeyPolicy<U64>{}, FixedValuePolicy<sizeof(U32)>{}, 96u);
    co_await tinsert(t, 1, U32(7));
    REQUIRE(*co_await tfind<U32>(t, 1) == 7);
    REQUIRE(co_await asserts([&] { return tfind<U64>(t, 1); }));
}

namespace {
    // orders by length alone, so keys with different bytes can compare equal
    struct ByLength {
        Ordering operator()(TArrayView<const U8, U16> a, TArrayView<const U8, U16> b) const noexcept {
            return Ordering(S8(a.length > b.length) - S8(a.length < b.length));
        }
    };
}

PAGER_TEST_CASE("a replaced value keeps the key that was stored", "[plexdb.btree.in-memory]") {
    // in the leaf, and in overflow pages
    U16 key_length   = GENERATE(U16(5), U16(300));
    U16 value_length = GENERATE(U16(8), U16(3), U16(300));
    CAPTURE(key_length, value_length);
    BTreeInMemory             t(VarlenKeyPolicy<ByLength>{}, VarlenValuePolicy{}, 512u);
    std::vector<U8>           first(key_length, 'a');
    std::vector<U8>           second(key_length, 'b');
    std::vector<U8>           value(value_length, 'v');
    TArrayView<const U8, U16> old_value{first.data(), 5};

    co_await insert(t, {first.data(), key_length}, old_value);
    co_await insert(t, {second.data(), key_length}, {value.data(), value_length});
    REQUIRE(co_await size(t) == 1);
    auto it = co_await begin<TArrayView<const U8, U16>>(t);
    REQUIRE(it.key().length == key_length);
    CHECK(os::memory_compare(it.key().ptr, first.data(), key_length) == 0);
    REQUIRE((*it).length == value_length);
    CHECK(os::memory_compare((*it).ptr, value.data(), value_length) == 0);
    REQUIRE(co_await remove(t, {second.data(), key_length}));
}
