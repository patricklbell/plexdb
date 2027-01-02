export module plexdb.btree.types;

import plexdb.base;
import plexdb.coroutine;

export namespace plexdb::btree {
    using CountType = U16;
    using NodeRef   = U64;
    using SizeType  = U16;

    // @padding
    struct Node {
        CountType key_count;
        NodeRef   prev, next;
    };
    static_assert(sizeof(Node) % alignof(NodeRef) == 0, "key/child regions immediately follow Node and must stay NodeRef-aligned");

    struct Header {
        U64     depth;
        U64     size;
        NodeRef root;
        NodeRef leaves;
    };

    struct PathItem {
        NodeRef   node;
        CountType child_idx;
    };

    // the internal nodes from the root down to a node, and the child taken in each
    struct Path {
        static constexpr U64 MAX_DEPTH = 64;

        PathItem items[MAX_DEPTH];
        U64      length = 0;
    };

    struct Position {
        NodeRef   leaf;
        CountType idx;
        bool      found;
    };

    // Where an entry is in a tree, or where it would be added.
    // @note valid until the tree is next written
    struct Place {
        Path     path; // to the leaf
        Position at;
    };

    enum class SearchStrategy {
        RequireEquality,
        FirstGreater,
        FirstGreaterEqual,
        LastLess,
        LastLessEqual,
    };
}
