# Testing storage

`sim_disk` models what files hold and what each failure leaves of them. `sim_io` performs file
operations on such a disk in simulated time. `io_backends` runs one test on every real backend and
on the simulator. `os_faults` makes the real system fail.

The simulator replaces two things:

- **The I/O backend**, which production also chooses at startup. It is an `aio::FileIOContext` like
  the real ones, and does not compile without every operation.
- **System calls that never vary in production**: clocks, sleeps, random bytes, and a file's size and
  resizing. Callers use `os::` directly. Builds with tests compile a check for `os::Shims` into the
  few functions of `core/os` that everything else goes through, other builds do not. `SimStorage`
  installs them for its thread, `SimShims` does so for a bare `SimIo`.

What keeps it honest:

- **Nothing falls through to the real system.** A file call on a simulated handle without a shim
  stops the test. Opening, deleting and other calls by path are the exception: they are real.
- **Other threads are not simulated**, such as `aio::Worker`.
- **Errors** go through `os::check_io`, as in every backend: anything but a complete result stops the
  process when the operation completes, even if nobody waits for it any more. `SimIo::results` can
  return any result.
- **What a disk keeps after a failure** is a model no compiler can check against a real one. When
  an assumption in `sim_disk` changes, or `os::file_*` promises something else, change the other.

| To test | Write | Example |
| --- | --- | --- |
| one interleaving you can name | `[directed]`: park operations with `SimIo::holds`, finish them with `sim_finish` | `core/pager/pager.test.cpp` |
| that a short workload survives every failure at every point | `[directed]`: loop over `nth_failure` for each event of its history | `core/pager/pager.faults.test.cpp` |
| a situation that many workloads reach | `[random_directed]`: random workloads, failures aimed at the situation, and a check that it came up | `MOMENTS` in the same file |
| combinations nobody listed | `[random]` | the same file |
| an I/O backend | `with_backend` | `core/aio/aio.test.cpp` |
| that something stops the process | `in_child_process`: nothing it leaves running outlives the child | `core/aio/aio.faults.test.cpp` |

A failing random test prints its seed, its workload and the operations around the failure:

    PLEXDB_TEST_SEED=253 build/core/core_tests "[random]"     # only that seed
    PLEXDB_TEST_SCALE=100 build/core/core_tests "[random]"    # a hundred times as many seeds

A seed fixes the whole run, clocks and random bytes included.
