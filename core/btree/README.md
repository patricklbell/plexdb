implements a b+tree
references:
- https://bobson.ludost.net/books/algo/book6/chap19.htm
- https://planetscale.com/blog/btrees-and-database-indexes
- https://www.cs.emory.edu/~cheung/Courses/554/Syllabus/3-index/B-tree=delete3.html
internal keys separate subtrees: every key in the subtree at the next index is at or after it, but the key itself may have been removed

a key or value that would take more than a quarter of a node goes to overflow pages, linked by `Node::next`
