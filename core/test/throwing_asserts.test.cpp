module;
#include <exception>

module plexdb.test.throwing_asserts;

import plexdb.base;

using namespace plexdb;

static const char* g_thrown = nullptr;

ThrowingAsserts::ThrowingAsserts() {
    g_thrown = nullptr;
    set_assert_handler([](const char* message, const char*, const char*, unsigned) {
        if (!g_thrown && std::uncaught_exceptions() == 0) {
            g_thrown = message;
            throw AssertFailed{message};
        }
    });
}

ThrowingAsserts::~ThrowingAsserts() {
    set_assert_handler(previous);
}

const char* first_failed_assert() {
    return g_thrown;
}
