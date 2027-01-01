# Testing storage

`sim_disk` models what files hold and what each failure leaves of them. `sim_io` performs file
operations on such a disk in simulated time. `io_backends` runs one test on every real backend and
on the simulator.

| To test | Write | Example |
| --- | --- | --- |
| one interleaving you can name | `[directed]`: park operations with `SimIo::holds`, finish them with `sim_finish` | `core/pager/pager.test.cpp` |
| that a short workload survives every failure at every point | `[directed]`: loop over `nth_failure` for each event of its history | `core/pager/pager.faults.test.cpp` |
| a situation that many workloads reach | `[random_directed]`: random workloads, failures aimed at the situation, and a check that it came up | `MOMENTS` in the same file |
| combinations nobody listed | `[random]` | the same file |
| an I/O backend | `with_backend` | `core/aio/aio.test.cpp` |

A failing random test prints its seed, its workload and the operations around the failure:

    PLEXDB_TEST_SEED=253 build/core/core_tests "[random]"     # only that seed
    PLEXDB_TEST_SCALE=100 build/core/core_tests "[random]"    # a hundred times as many seeds

A seed fixes the whole run, the clock included.
