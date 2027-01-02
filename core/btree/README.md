# B+tree

Keys and values are each fixed-size or varlen, chosen by the key and value policies.

| node     | fixed key, fixed value | fixed key, varlen value | varlen key   |
|----------|------------------------|-------------------------|--------------|
| leaf     | arrays                 | slotted page            | slotted page |
| internal | arrays                 | arrays                  | slotted page |

- **Search keys first:** every node starts with an array to search, and the rest follows it. Arrays
  hold whole keys. A slotted page holds the *head* of each key: its leading 64 bits in an order that
  agrees with the comparator (`key_head`). The search compares whole keys only where heads are equal,
  so keys with a long common prefix gain nothing from them.
- **Slotted page:** the heads and then the slots grow up and the entries grow down, packed without gaps.
  An entry is a key followed by its value. In an internal node the value is the child right of the
  key, and the first child is stored before the page.
- **Separators:** every key in the subtree right of an internal key is at or after it. The key
  itself may not be stored in a leaf.
- **Overflow pages:** an entry of a slotted page takes at most a quarter of a node. A key or value
  over its share, set by `cell_limits`, is stored in pages linked by `Node::next`, and the entry
  holds a reference to the first. Comparing with such a key reads its pages.
- **Insert and remove** record the path from the root, then split or merge upward only where needed.

References:
- https://bobson.ludost.net/books/algo/book6/chap19.htm
- https://planetscale.com/blog/btrees-and-database-indexes
- https://www.cs.emory.edu/~cheung/Courses/554/Syllabus/3-index/B-tree=delete3.html
