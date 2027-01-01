module;
#include <coroutine>

export module plexdb.btree.paged.detail;

import plexdb.base;
import plexdb.os;
import plexdb.coroutine;
import plexdb.pager;

import plexdb.btree.types;
import plexdb.btree.policy;
import plexdb.btree.paged;

export namespace plexdb::btree {
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    KP key_policy(const BTreePaged<KP, VP, H>& b) noexcept {
        return b.kp;
    }
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    VP value_policy(const BTreePaged<KP, VP, H>& b) noexcept {
        return b.vp;
    }
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    U32 node_size(const BTreePaged<KP, VP, H>& b) noexcept {
        return static_cast<U32>(pager::page_size(*b.tx.pager));
    }
    // whether a node stays as it was read for as long as the tree can be
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    bool has_immutable_nodes(const BTreePaged<KP, VP, H>& b) noexcept {
        return pager::is_snapshot(b.tx);
    }
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    coroutine::Task<const Header*> read_header(BTreePaged<KP, VP, H>& b) {
        return coroutine::map_result(pager::rpage(b.tx, b.header_page), [](auto* page) { return reinterpret_cast<const Header*>(page); });
    }
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    coroutine::Task<Header*> update_header(BTreePaged<KP, VP, H>& b) {
        return coroutine::map_result(pager::rwpage(b.tx, b.header_page), [](auto* page) { return reinterpret_cast<Header*>(page); });
    }
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    coroutine::Task<const Node*> read_node(BTreePaged<KP, VP, H>& b, const NodeRef& ref) {
        return coroutine::map_result(pager::rpage(b.tx, ref), [](auto* page) { return reinterpret_cast<const Node*>(page); });
    }
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    coroutine::Task<Node*> update_node(BTreePaged<KP, VP, H>& b, const NodeRef& ref) {
        return coroutine::map_result(pager::rwpage(b.tx, ref), [](auto* page) { return reinterpret_cast<Node*>(page); });
    }
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    coroutine::Task<NodeRef> create_internal(BTreePaged<KP, VP, H>& b) {
        return pager::new_page(b.tx);
    }
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    coroutine::Task<NodeRef> create_leaf(BTreePaged<KP, VP, H>& b) {
        return pager::new_page(b.tx);
    }
    template<KeyPolicy KP, ValuePolicy VP, pager::Handle H>
    coroutine::Task<> delete_node(BTreePaged<KP, VP, H>& b, const NodeRef& ref) {
        return pager::delete_page(b.tx, ref);
    }
}
