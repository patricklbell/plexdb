#include <coroutine>
import plexdb.coroutine;
import plexdb.test.pager_helpers;

#define PLEXDB_PAGER_TEST_CAT2(a, b) a##b
#define PLEXDB_PAGER_TEST_CAT(a, b)  PLEXDB_PAGER_TEST_CAT2(a, b)

// Wraps a Catch2 test as a coroutine run by run_test_task. Allows co_await inside test
// bodies while keeping SECTION/GENERATE support (run is synchronous, so Catch2's
// section-tracking re-invocations work identically to regular functions).
#define PAGER_TEST_CASE(name, tags)                                              \
    static coroutine::Task<void> PLEXDB_PAGER_TEST_CAT(pager_test_, __LINE__)(); \
    TEST_CASE(name, tags) {                                                      \
        run_test_task(PLEXDB_PAGER_TEST_CAT(pager_test_, __LINE__)());           \
    }                                                                            \
    static coroutine::Task<void> PLEXDB_PAGER_TEST_CAT(pager_test_, __LINE__)()

// As PAGER_TEST_CASE, for bodies that never wait on io: run asserts if one does.
#define IO_TEST_CASE(name, tags)                                              \
    static coroutine::Task<void> PLEXDB_PAGER_TEST_CAT(io_test_, __LINE__)(); \
    TEST_CASE(name, tags) {                                                   \
        coroutine::run(PLEXDB_PAGER_TEST_CAT(io_test_, __LINE__)());          \
    }                                                                         \
    static coroutine::Task<void> PLEXDB_PAGER_TEST_CAT(io_test_, __LINE__)()
