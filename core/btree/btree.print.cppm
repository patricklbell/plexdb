module;
#include <coroutine>

export module plexdb.btree.print;

import plexdb.base;
import plexdb.os;
import plexdb.coroutine;

import plexdb.btree;
import plexdb.btree.algorithm;
import plexdb.btree.node;
import plexdb.btree.slots;
import plexdb.btree.types;
import plexdb.btree.constraint;

using namespace plexdb::btree;

namespace plexdb {
    template<KeyPolicy KP, ValuePolicy VP, typename T>
    AutoString8 node_to_str(const Node* node, U32 ns, KP kp, VP vp, bool is_leaf) {
        AutoString8 res = "["_as;
        for (CountType i = 0; i < node->key_count; i++) {
            with_page(node, ns, kp, vp, is_leaf, [&](auto page) {
                Cell cell = cell_at(page, i);
                if constexpr (KP::is_fixed_size) {
                    res += to_str(read_key(kp, cell.key, cell.key_length));
                } else if (has_overflow_key(page, cell)) {
                    res += "overflow"_as;
                } else {
                    res += to_str(String8{const_cast<U8*>(cell.key), cell.key_length});
                }
                if (is_leaf && !has_overflow_value(page, cell)) {
                    T value;
                    os::memory_copy(&value, cell.value, sizeof(T));
                    res += ": " + to_str(value);
                }
            });

            res += ((i == node->key_count - 1) ? "" : ", ");
        }
        return res + "]";
    }

    template<typename T, BTree BT>
    coroutine::Task<AutoString8> btree_to_str_recursive(BT& t, const Node* node, U64 depth, const String8& prepend, bool end) {
        const Header& h  = *(co_await read_header(t));
        U32           ns = node_size(t);
        auto          kp = key_policy(t);
        auto          vp = value_policy(t);

        AutoString8 res = prepend + String8(end ? " └" : " ├");
        res += node_to_str<decltype(kp), decltype(vp), T>(node, ns, kp, vp, depth == h.depth) + "\n";
        if (depth < h.depth) {
            CountType child_count = static_cast<CountType>(node->key_count + 1);
            for (CountType i = 0; i < child_count; i++) {
                const Node* child = co_await read_node(t, internal_child(node, ns, kp, vp, i));
                res += co_await btree_to_str_recursive<T>(
                    t, child, depth + 1,
                    prepend + (end ? "   " : " | "),
                    i == child_count - 1
                );
            }
        }
        co_return res;
    }

    export template<typename T, BTree BT>
    coroutine::Task<AutoString8> to_str(const Tag<T, BT>& tag) {
        auto& t = *tag.value;

        const Header& h   = *(co_await read_header(t));
        AutoString8   res = ""_as;
        res += "[tree, depth=" + to_str(h.depth) + "]\n";
        res += co_await btree_to_str_recursive<T>(t, co_await read_node(t, h.root), 0, "", true);
        co_return res;
    }
}
