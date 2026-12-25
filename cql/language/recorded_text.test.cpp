#include <catch2/catch_test_macros.hpp>

import plexdb.base;

import cql.language.recorded_text;
import cql.parsers;

using namespace plexdb;
using namespace cql;

TEST_CASE("recorded query text leaves out passwords", "[cql][recorded_text]") {
    auto recorded = [](String8 query) {
        parsers::ParseResult parsed = parsers::parse(query);
        return recorded_text(query, parsed.statement ? &*parsed.statement : nullptr);
    };
    CHECK(recorded("CREATE ROLE a WITH PASSWORD = 'secret' AND LOGIN = true;") == "CREATE ROLE a WITH PASSWORD *******");
    CHECK(recorded("ALTER USER a WITH Password 'it''s secret';") == "ALTER USER a WITH Password *******");
    CHECK(recorded("CREATE ROLE \"password'\" WITH LOGIN = true AND PASSWORD = $$secret$$;") == "CREATE ROLE \"password *******");
    CHECK(recorded("CREATE ROLE a WITH HASHED PASSWORD = 'secret'; oops") == "CREATE ROLE a WITH HASHED PASSWORD *******");
    CHECK(recorded("CREATE ROL a WITH PASSWORD = 'secret';") == "CREATE ROL a WITH PASSWORD *******");
    CHECK(recorded("CREATE ROLE password WITH LOGIN = true;") == "CREATE ROLE password WITH LOGIN = true;");
    CHECK(recorded("SELECT password FROM ks.t WHERE k = 'a';") == "SELECT password FROM ks.t WHERE k = 'a';");
}
