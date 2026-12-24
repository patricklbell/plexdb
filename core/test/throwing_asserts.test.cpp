module plexdb.test.throwing_asserts;

import plexdb.base;

using namespace plexdb;

static bool g_thrown = false;

ThrowingAsserts::ThrowingAsserts() {
    g_thrown = false;
    set_assert_handler([](const char* message, const char*, const char*, unsigned) {
        if (!g_thrown) {
            g_thrown = true;
            throw AssertFailed{message};
        }
    });
}

ThrowingAsserts::~ThrowingAsserts() {
    set_assert_handler(previous);
}
