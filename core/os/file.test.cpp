#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.os;

using namespace plexdb;

TEST_CASE("a file locked by one open is refused to another until closed", "[plexdb.os.file]") {
    AutoString8 path = AutoString8(fmt("plexdb_lock_test_%llu", (unsigned long long)os::get_process_info()->pid));
    {
        os::File first{os::file_open(path)};
        REQUIRE(os::file_try_lock(first));
        os::File second{os::file_open(path)};
        CHECK(!os::file_try_lock(second));
    }
    {
        os::File again{os::file_open(path)};
        CHECK(os::file_try_lock(again));
    }
    os::file_delete(path);
}

TEST_CASE("syncing the parent directory accepts relative and root paths", "[plexdb.os.file]") {
    os::directory_sync_parent("no_directory_component");
    os::directory_sync_parent("./file");
    os::directory_sync_parent("/file_at_root");
}
