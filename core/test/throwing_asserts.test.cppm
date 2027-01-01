export module plexdb.test.throwing_asserts;

import plexdb.base;

using namespace plexdb;

export {
    struct AssertFailed {
        const char* message;
    };

    // The first failed assert throws AssertFailed instead of failing the test.
    // @note later ones are ignored: unwinding destroys job sets that are still running
    struct ThrowingAsserts {
        AssertHandler previous = g_assert_handler;

        ThrowingAsserts();
        ThrowingAsserts(const ThrowingAsserts&)            = delete;
        ThrowingAsserts& operator=(const ThrowingAsserts&) = delete;
        ~ThrowingAsserts();
    };

    // message of the assert thrown in the current ThrowingAsserts, or nullptr
    // @note not set by jobs that are never joined
    const char* first_failed_assert();
}
