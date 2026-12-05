module;
#include <coroutine>

export module plexdb.btree.paged;

import plexdb.base;
import plexdb.os;
import plexdb.coroutine;
import plexdb.pager;

import plexdb.btree.types;
import plexdb.btree.policy;

export namespace plexdb::btree {
    // A paged tree accessed through a transaction handle: one taking a `pager::ReadHandle` only
    // reads, so a mutating operation on it does not compile.
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    struct BTreePaged {
        using kp_type                        = KP;
        using vp_type                        = VP;
        H                        tx          = {};
        U64                      header_page = 0;
        [[no_unique_address]] KP kp{};
        [[no_unique_address]] VP vp{};

        BTreePaged() = default;

        BTreePaged(H in_tx, U64 hp, KP kp, VP vp)
            : tx(in_tx)
            , header_page(hp)
            , kp(kp)
            , vp(vp) {
        }
    };

    template<KeyPolicy KP, ValuePolicy VP>
    coroutine::Task<U64> create_paged(pager::WriteHandle tx, KP, VP);

    template<KeyPolicy KP, ValuePolicy VP>
    coroutine::Task<U64> create_paged(pager::WriteHandle tx, KP, VP) {
        Header header{
            .depth  = 0,
            .size   = 0,
            .root   = {},
            .leaves = {}
        };

        // @todo avoid extra page for header
        U64 header_page = co_await pager::new_page(tx);
        header.root     = co_await pager::new_page(tx);
        header.leaves   = header.root;
        U8* page_data   = co_await pager::rwpage(tx, header_page);
        os::memory_copy(page_data, &header, sizeof(Header));

        co_return header_page;
    }
}
