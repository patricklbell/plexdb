#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <iterator>
#include <map>
#include <vector>

#include <plexdb/test_macros/test_macros.h>

import plexdb.base;
import plexdb.btree;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.pager;
import plexdb.test.pager_helpers;

import cql.column_types;
import cql.language.codec;
import cql.language.statements;
import cql.language.types;
import cql.engine.schema;
import cql.engine.storage.clustering_compare;
import cql.engine.storage.records;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;
using namespace cql::engine;

namespace {
    using Bytes = std::vector<U8>;
    using Tree  = schema::RecordBTree<pager::WriteHandle>;

    constexpr U64 PAGE_BYTES = 4096;

    struct Rng {
        U64 state;

        U64 below(U64 n) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            return (state >> 16) % n;
        }
    };

    Bytes random_bytes(Rng& rng, U64 length) {
        Bytes bytes(length);
        for (U8& b : bytes) {
            b = U8(rng.below(256));
        }
        return bytes;
    }

    DynamicArray<U8> to_array(const Bytes& bytes) {
        DynamicArray<U8> out;
        for (U8 b : bytes) {
            push_back(out, b);
        }
        return out;
    }

    KeyView view(const DynamicArray<U8>& bytes) {
        return {bytes.ptr, U16(bytes.length)};
    }

    DynamicArray<U8> encode_key(const ColumnValue& value, type::Basic type) {
        DynamicArray<U8> out;
        codec::append_stored(out, value, type::Type{type});
        return out;
    }

    // `specs` must outlive the tree
    coroutine::Task<Tree> create_tree(pager::WriteHandle tx, const DynamicArray<clustering_compare::ClusteringColumnSpec>& specs) {
        U64 page = co_await schema::create_btree(tx);
        co_return Tree{tx, page, schema::ClusteringKeyPolicy{clustering_compare::ClusteringKeyComparator{{specs.ptr, specs.length}}}, btree::VarlenValuePolicy<>{}};
    }

    coroutine::Task<bool> holds(Tree& tree, StoredRecord stored, const Bytes& expected) {
        DynamicArray<U8>     buffer;
        TArrayView<const U8> bytes = co_await load_record(tree.tx, stored, buffer);
        TArrayView<const U8> first = co_await load_record_head(tree.tx, stored);
        CHECK(first.length <= bytes.length);
        CHECK(os::memory_compare(first.ptr, bytes.ptr, first.length) == 0);
        co_return Bytes(bytes.ptr, bytes.ptr + bytes.length) == expected;
    }
}

PAGER_TEST_CASE("records of any size survive being replaced and removed", "[cql.engine.storage.records]") {
    U64 seed = GENERATE(range(U64(1), U64(9)));
    CAPTURE(seed);
    Rng      rng{0x9e3779b97f4a7c15ull * seed};
    os::File db(os::file_tmp());
    os::File wal(os::file_tmp());
    Pager    pager;
    co_await create_test_pager(pager, db, wal, PAGE_BYTES);
    {
        pager::WriteTx                                         tx = co_await pager::begin_write(pager);
        DynamicArray<clustering_compare::ClusteringColumnSpec> specs{
            clustering_compare::ClusteringColumnSpec{.type = type::Type{type::Basic::blob}, .direction = Sort::ASC}
        };
        Tree      tree    = co_await create_tree(tx.handle, specs);
        const U64 max_key = max_record_key_bytes(tx.handle);

        auto encode = [&](const Bytes& key) {
            return encode_key(ColumnValue{Blob{to_array(key)}}, type::Basic::blob);
        };
        auto size = [&]() -> U64 {
            switch (rng.below(4)) {
                case 0:
                    return rng.below(3 * PAGE_BYTES);
                case 1:
                    return PAGE_BYTES / 4 - 40 + rng.below(60); // around the size that no longer fits a leaf
                default:
                    return rng.below(200);
            }
        };

        std::map<Bytes, Bytes> expected;
        for (int step = 0; step < 1500; step++) {
            U64 action = rng.below(10);
            if (expected.empty() || action < 4) {
                U64   key_length = rng.below(8) == 0 ? max_key - codec::LENGTH_PREFIX_BYTES : 1 + rng.below(20);
                Bytes key        = random_bytes(rng, key_length);
                expected[key]    = random_bytes(rng, size());
                co_await put_record(tree, view(encode(key)), to_array(expected[key]));
                continue;
            }
            auto it = expected.begin();
            std::advance(it, rng.below(expected.size()));
            if (action < 8) {
                it->second = random_bytes(rng, size());
                co_await put_record(tree, view(encode(it->first)), to_array(it->second));
            } else {
                REQUIRE(co_await remove_record(tree, view(encode(it->first))));
                CHECK_FALSE(co_await remove_record(tree, view(encode(it->first))));
                expected.erase(it);
            }
        }

        REQUIRE(co_await btree::size(tree) == expected.size());
        for (const auto& [key, record] : expected) {
            StoredRecord stored = co_await find_record(tree, view(encode(key)));
            REQUIRE(stored.length > 0);
            REQUIRE(co_await holds(tree, stored, record));
        }
        U64 visited = 0;
        for (auto it = co_await btree::begin<StoredRecord>(tree); it != btree::end<StoredRecord>(tree); co_await it.advance()) {
            KeyView key = it.key();
            REQUIRE(co_await holds(tree, *it, expected.at(Bytes(key.ptr + codec::LENGTH_PREFIX_BYTES, key.ptr + key.length))));
            visited++;
        }
        CHECK(visited == expected.size());
        co_await pager::commit(move(tx));
    }
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("replacing a record keeps the stored key and frees its blob", "[cql.engine.storage.records]") {
    os::File db(os::file_tmp());
    os::File wal(os::file_tmp());
    Pager    pager;
    co_await create_test_pager(pager, db, wal, PAGE_BYTES);
    {
        pager::WriteTx                                         tx = co_await pager::begin_write(pager);
        DynamicArray<clustering_compare::ClusteringColumnSpec> specs{
            clustering_compare::ClusteringColumnSpec{.type = type::Type{type::Basic::decimal}, .direction = Sort::ASC}
        };
        Tree             tree = co_await create_tree(tx.handle, specs);
        Rng              rng{42};
        DynamicArray<U8> small = to_array(random_bytes(rng, 10));
        DynamicArray<U8> large = to_array(random_bytes(rng, 3 * PAGE_BYTES));

        // 1.0 and 1.00 are one key
        DynamicArray<U8> longer = encode_key(ColumnValue{
                                                 Decimal{.scale = 2, .unscaled = VarInt(100)}
        },
                                             type::Basic::decimal);
        DynamicArray<U8> other  = encode_key(ColumnValue{
                                                Decimal{.scale = 1, .unscaled = VarInt(10)}
        },
                                             type::Basic::decimal);
        co_await put_record(tree, view(longer), small);
        co_await put_record(tree, view(other), large);
        REQUIRE(co_await btree::size(tree) == 1);
        auto    first = co_await btree::begin<StoredRecord>(tree);
        KeyView key   = first.key();
        CHECK(key.length == longer.length);
        CHECK(os::memory_compare(key.ptr, longer.ptr, longer.length) == 0);

        // pages freed by one round are reused by the next
        U64 page_count = 0;
        for (int round = 0; round < 20; round++) {
            co_await put_record(tree, view(other), small);
            co_await put_record(tree, view(other), large);
            U64 page = co_await pager::new_page(tx.handle);
            co_await pager::delete_page(tx.handle, page);
            page_count = round == 0 ? page : page_count;
            CHECK(page == page_count);
        }
        co_await pager::commit(move(tx));
    }
    co_await close_test_pager(pager);
}
