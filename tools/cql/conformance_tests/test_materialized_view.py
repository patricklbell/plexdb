# Shim for the one helper upstream's porting.py imports from
# test/cqlpy/test_materialized_view.py. plexdb has no materialized views, so a
# test that creates one fails on CREATE MATERIALIZED VIEW before it waits.

def wait_for_view_built(cql, mv_name, timeout=60):
    return
