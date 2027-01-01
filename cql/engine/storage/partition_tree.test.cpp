#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <map>
#include <string>

#include <plexdb/test_macros/test_macros.h>

import plexdb.base;
import plexdb.btree;
import plexdb.btree.types;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.pager;
import plexdb.test.pager_helpers;

import cql.column_types;
import cql.engine.schema;
import cql.engine.storage.clustering_compare;
import cql.engine.storage.key;
import cql.engine.storage.partition_tree;
import cql.language.types;
import cql.language.statements;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;
namespace partition_tree = cql::engine::partition_tree;
using btree::SearchStrategy;

namespace {
    // a partition key with a chosen token, as colliding keys have
    DynamicArray<U8> key_of(S64 token, const std::string& text) {
        DynamicArray<U8> key = key::encode_token_prefix(token);
        U64              at  = key.length;
        AutoString8      value{String8(reinterpret_cast<const char*>(text.data()), text.size())};
        DynamicArray<U8> component = key::encode_index_prefix_from_cv(ColumnValue{value}, type::Basic::text);
        resize(key, at + component.length);
        os::memory_copy(key.ptr + at, component.ptr, component.length);
        return key;
    }
}

PAGER_TEST_CASE("partitions sharing tokens match a map", "[cql.partition_tree]") {
    U64 seed = GENERATE(range(U64(1), U64(9)));
    CAPTURE(seed);
    U64  state = seed * 0x9e3779b97f4a7c15;
    auto below = [&](U64 n) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state % n;
    };

    schema::Table tbl{};
    push_back(tbl.partition_key_specs, clustering_compare::ClusteringColumnSpec{.type = {type::Basic::bigint}, .direction = Sort::ASC});
    push_back(tbl.partition_key_specs, clustering_compare::ClusteringColumnSpec{.type = {type::Basic::text}, .direction = Sort::ASC});

    os::File pfile(os::file_tmp());
    os::File pfile_wal{os::file_tmp()};
    Pager    pager;
    co_await create_test_pager(pager, pfile, pfile_wal, 4096_u64);
    pager::WriteTx                           tx   = co_await pager::begin_write(pager);
    U64                                      page = co_await btree::create_paged(tx.handle, btree::FixedKeyPolicy<schema::PartitionKey>{}, btree::VarlenValuePolicy<>{});
    partition_tree::Tree<pager::WriteHandle> tree{tx.handle, page, btree::FixedKeyPolicy<schema::PartitionKey>{}, btree::VarlenValuePolicy<>{}};

    using Key = std::pair<S64, std::string>;
    std::map<Key, U64> oracle;
    auto               random_key = [&] {
        S64 token  = S64(below(5)) - 2;
        U64 length = below(10) == 0 ? 900 + below(6000) : 1 + below(3);
        return Key{token, std::string(length - 1, 'k') + char('a' + below(8))};
    };
    for (int step = 0; step < 1500; step++) {
        Key              key   = random_key();
        DynamicArray<U8> bytes = key_of(key.first, key.second);
        if (below(3) != 0) {
            co_await partition_tree::put(tree, tbl, bytes, U64(step));
            oracle[key] = U64(step);
        } else {
            bool removed = co_await partition_tree::remove<U64>(tree, tbl, bytes);
            REQUIRE(removed == (oracle.erase(key) == 1));
        }
    }
    REQUIRE(co_await btree::size(tree) == oracle.size());

    auto it = co_await btree::begin<U64>(tree);
    for (const auto& [key, value] : oracle) {
        REQUIRE(it != btree::end<U64>(tree));
        REQUIRE(partition_tree::key_of(it) == key_of(key.first, key.second));
        REQUIRE(partition_tree::entry_of(it) == value);
        co_await it.advance();
    }
    REQUIRE(it == btree::end<U64>(tree));

    auto check_at = [&](const auto& it, auto expected) {
        REQUIRE((it == btree::end<U64>(tree)) == (expected == oracle.end()));
        if (expected != oracle.end()) {
            REQUIRE(partition_tree::key_of(it) == key_of(expected->first.first, expected->first.second));
        }
    };
    for (int i = 0; i < 300; i++) {
        Key              key   = random_key();
        DynamicArray<U8> bytes = key_of(key.first, key.second);
        auto             found = co_await partition_tree::find<U64>(tree, tbl, bytes);
        REQUIRE(found.has_value() == oracle.contains(key));
        if (found) {
            REQUIRE(*found == oracle.at(key));
        }
        check_at(co_await partition_tree::seek<U64, SearchStrategy::RequireEquality>(tree, tbl, bytes), oracle.find(key));
        check_at(co_await partition_tree::seek<U64, SearchStrategy::FirstGreaterEqual>(tree, tbl, bytes), oracle.lower_bound(key));
        check_at(co_await partition_tree::seek<U64, SearchStrategy::FirstGreater>(tree, tbl, bytes), oracle.upper_bound(key));
    }
    // a token without columns is before every key with that token
    check_at(co_await partition_tree::seek<U64, SearchStrategy::FirstGreaterEqual>(tree, tbl, key::encode_token_prefix(1)), oracle.lower_bound({1, ""}));

    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}
