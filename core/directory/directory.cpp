module;
#include <coroutine>

module plexdb.directory;

import plexdb.os;
import plexdb.btree;
import plexdb.pager.types;

namespace plexdb::directory {
    using KeyPolicy   = btree::VarlenKeyPolicy<MAX_NAME_LENGTH>;
    using ValuePolicy = btree::FixedValuePolicy<sizeof(U64)>;

    template<pager::Handle H>
    using Tree = btree::BTreePaged<KeyPolicy, ValuePolicy, H>;

    static TArrayView<const U8, U16> key_of(String8 name) {
        assert_true(name.length > 0 && name.length <= MAX_NAME_LENGTH, "directory names are 1 to 255 bytes");
        return {reinterpret_cast<const U8*>(name.data), U16(name.length)};
    }

    template<pager::Handle H>
    static coroutine::Task<U64> tree_page(H tx) {
        U64 page = 0;
        os::memory_copy(&page, co_await pager::rpage(tx, pager::ROOT_PAGE), sizeof(page));
        co_return page;
    }

    coroutine::Task<void> ensure(pager::WriteHandle tx) {
        if (co_await tree_page(tx) != 0) {
            co_return;
        }
        U64 page = co_await btree::create_paged(tx, KeyPolicy{}, ValuePolicy{});
        os::memory_copy(co_await pager::rwpage(tx, pager::ROOT_PAGE), &page, sizeof(page));
    }

    template<pager::Handle H>
    static coroutine::Task<Optional<U64>> find_in(H tx, String8 name) {
        U64 page = co_await tree_page(tx);
        if (page == 0) {
            co_return Optional<U64>{};
        }
        Tree<H> tree{tx, page, KeyPolicy{}, ValuePolicy{}};
        co_return co_await btree::tfind<U64>(tree, key_of(name));
    }

    coroutine::Task<Optional<U64>> find(pager::ReadHandle tx, String8 name) {
        co_return co_await find_in(tx, name);
    }

    coroutine::Task<Optional<U64>> find(pager::WriteHandle tx, String8 name) {
        co_return co_await find_in(tx, name);
    }

    coroutine::Task<void> set(pager::WriteHandle tx, String8 name, U64 value) {
        U64 page = co_await tree_page(tx);
        assert_true(page != 0, "the database has no directory");
        Tree<pager::WriteHandle> tree{tx, page, KeyPolicy{}, ValuePolicy{}};
        co_await btree::tinsert(tree, key_of(name), value);
    }

    coroutine::Task<bool> remove(pager::WriteHandle tx, String8 name) {
        U64 page = co_await tree_page(tx);
        assert_true(page != 0, "the database has no directory");
        Tree<pager::WriteHandle> tree{tx, page, KeyPolicy{}, ValuePolicy{}};
        co_return co_await btree::remove(tree, key_of(name));
    }
}
