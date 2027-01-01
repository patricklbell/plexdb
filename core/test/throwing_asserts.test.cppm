export module plexdb.test.throwing_asserts;

import plexdb.base;

using namespace plexdb;

export {
    struct AssertFailed {
        const char* message;
    };

    // The first failed assert throws AssertFailed instead of failing the test.
    // @note later ones are ignored: unwinding destroys jobs that are still running
    struct ThrowingAsserts {
        AssertHandler previous = g_assert_handler;

        ThrowingAsserts();
        ThrowingAsserts(const ThrowingAsserts&)            = delete;
        ThrowingAsserts& operator=(const ThrowingAsserts&) = delete;
        ~ThrowingAsserts();
    };

    // the message of the assert that threw in the current ThrowingAsserts, or nullptr
    // @note a job that nobody joins keeps what it threw to itself
    const char* first_failed_assert();
}
