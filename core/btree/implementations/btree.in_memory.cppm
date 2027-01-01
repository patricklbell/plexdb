module;
#include <coroutine>

export module plexdb.btree.in_memory;

import plexdb.base;
import plexdb.os;
import plexdb.coroutine;

import plexdb.btree.types;
import plexdb.btree.policy;
import plexdb.btree.node;
import plexdb.btree.slots;

namespace plexdb::btree {
    export template<KeyPolicy KP, ValuePolicy VP>
    struct BTreeInMemory;

    template<KeyPolicy KP, ValuePolicy VP>
    void deallocate_tree(BTreeInMemory<KP, VP>& btree, Node* node, CountType depth);

    template<KeyPolicy KP, ValuePolicy VP>
    struct BTreeInMemory {
        using kp_type = KP;
        using vp_type = VP;
        Header                   header{};
        SizeType                 node_bytes = 0;
        [[no_unique_address]] KP kp{};
        [[no_unique_address]] VP vp{};

        BTreeInMemory(KP kp, VP vp, SizeType nb)
            : node_bytes(nb)
            , kp(kp)
            , vp(vp) {
            this->header = {
                .depth  = 0,
                .size   = 0,
                .root   = {},
                .leaves = {}
            };

            Node* root          = reinterpret_cast<Node*>(os::allocate(nb));
            root->key_count     = 0;
            root->prev          = 0;
            root->next          = 0;
            this->header.root   = reinterpret_cast<U64>(root);
            this->header.leaves = this->header.root;
        }

        ~BTreeInMemory() {
            deallocate_tree(*this, reinterpret_cast<Node*>(this->header.root), 0);
        }
    };

    inline void deallocate_overflow(NodeRef ref, U32 node_bytes) {
        while (ref != 0) {
            NodeRef next = reinterpret_cast<const Node*>(ref)->next;
            os::deallocate(reinterpret_cast<void*>(ref), node_bytes);
            ref = next;
        }
    }

    template<KeyPolicy KP, ValuePolicy VP>
    void deallocate_tree(BTreeInMemory<KP, VP>& btree, Node* node, CountType depth) {
        bool is_leaf = depth == btree.header.depth;
        with_page(node, btree.node_bytes, btree.kp, btree.vp, is_leaf, [&](auto page) {
            for (CountType i = 0; i < page.count; i++) {
                Cell cell = cell_at(page, i);
                if (has_overflow_key(page, cell)) {
                    deallocate_overflow(os::memory_cast<NodeRef>(cell.key), btree.node_bytes);
                }
                if (has_overflow_value(page, cell)) {
                    deallocate_overflow(os::memory_cast<NodeRef>(cell.value), btree.node_bytes);
                }
            }
        });
        for (CountType i = 0; !is_leaf && i <= node->key_count; i++) {
            NodeRef child = internal_child(node, btree.node_bytes, btree.kp, btree.vp, i);
            deallocate_tree(btree, reinterpret_cast<Node*>(child), static_cast<CountType>(depth + 1));
        }
        os::deallocate(node, btree.node_bytes);
    }
}
