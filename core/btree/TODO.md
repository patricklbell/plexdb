# TODO: B+Tree page utilization

Prefix compression and separator truncation are in the top-level `TODO.md`, with their tradeoffs.

- [ ] Store children beside their keys in varlen internal nodes
- [ ] Keep the header out of a page of its own
- [ ] Overflow pages for huge keys
- [ ] Duplicate-key deduplication
- [ ] Optional page-level compression
- [ ] Configurable split bias, with append-left and append-right for sorted inserts
- [ ] Benchmark fanout and long common-prefix workloads before and after

References:
- [PostgreSQL B-Tree implementation](https://www.postgresql.org/docs/current/btree.html)
- [PostgreSQL prefix truncation design notes](https://wiki.postgresql.org/wiki/NBTree_Prefix_Truncation)
- [InnoDB index page structure](https://dev.mysql.com/doc/en/innodb-physical-structure.html)
- [WiredTiger page size and compression](https://source.wiredtiger.com/develop/tune_page_size_and_comp.html)
