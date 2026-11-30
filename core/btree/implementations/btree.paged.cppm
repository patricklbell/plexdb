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
    template<KeyPolicy KP, ValuePolicy VP>
    struct BTreePaged {
        using kp_type                        = KP;
        using vp_type                        = VP;
        pager::Tx                tx          = {};
        U64                      header_page = 0;
        [[no_unique_address]] KP kp{};
        [[no_unique_address]] VP vp{};

        BTreePaged() = default;

        BTreePaged(pager::Tx in_tx, U64 hp, KP kp, VP vp)
            : tx(in_tx)
            , header_page(hp)
            , kp(kp)
            , vp(vp) {
        }

        // accessed through whichever write transaction is active
        BTreePaged(Pager* p, U64 hp, KP kp, VP vp)
            : BTreePaged(pager::writer(*p), hp, kp, vp) {
        }
    };

    // the same tree accessed through `tx`, for trees that outlive transactions
    template<KeyPolicy KP, ValuePolicy VP>
    BTreePaged<KP, VP> bind(const BTreePaged<KP, VP>& tree, pager::Tx tx) {
        return BTreePaged<KP, VP>{tx, tree.header_page, tree.kp, tree.vp};
    }

    template<KeyPolicy KP, ValuePolicy VP>
    coroutine::Task<U64> create_paged(pager::Tx tx, KP, VP);

    template<KeyPolicy KP, ValuePolicy VP>
    coroutine::Task<U64> create_paged(Pager& pager, KP kp, VP vp) {
        co_return co_await create_paged(pager::writer(pager), kp, vp);
    }

    template<KeyPolicy KP, ValuePolicy VP>
    coroutine::Task<U64> create_paged(pager::Tx tx, KP, VP) {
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
