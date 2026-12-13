#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.shared;

using namespace plexdb;

namespace {
    struct Counted {
        U64* destroyed = nullptr;
        U64  value     = 0;
        ~Counted() {
            if (destroyed != nullptr) {
                (*destroyed)++;
            }
        }
    };
}

TEST_CASE("the last copy destroys a shared value", "[plexdb.dynamic.shared]") {
    U64 destroyed = 0;
    {
        Shared<Counted> a = make_shared<Counted>(&destroyed, 7_u64);
        {
            Shared<Counted> b = a;
            Shared<Counted> c;
            c = b;
            REQUIRE(c->value == 7);
            REQUIRE(&*c == &*a);
        }
        REQUIRE(destroyed == 0);
        Shared<Counted> moved = move(a);
        REQUIRE_FALSE(a);
        REQUIRE(moved);
    }
    REQUIRE(destroyed == 1);
}
