#include <coroutine>

#include <catch2/catch_test_macros.hpp>

import plexdb.aio;
import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.engine;
import cql.test.engine_helpers;
import plexdb.test.pager_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

namespace {
    bool authenticate(Database& d, String8 role, String8 password) {
        return aio::run(g_test_poll, engine::authenticate(d.database, role, password), g_test_sync_consumer, d.worker.consumer);
    }

    // a superuser `admin`, a keyspace `ks` with table `t`, and a login role `alice` with no
    // permissions
    void setup(Database& d) {
        run_test_task(engine::create_superuser_if_missing(d.database, "admin", "secret"));
        create_keyspace(d);
        exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
        exec(d, "CREATE ROLE alice WITH LOGIN = true AND PASSWORD = 'pw';", "admin");
    }
}

TEST_CASE("a role logs in only with its password and LOGIN", "[cql.engine][auth]") {
    Database d;
    setup(d);
    CHECK(authenticate(d, "admin", "secret"));
    CHECK_FALSE(authenticate(d, "admin", "Secret"));
    CHECK(authenticate(d, "alice", "pw"));
    CHECK_FALSE(authenticate(d, "nobody", "pw"));

    run_test_task(engine::create_superuser_if_missing(d.database, "admin", "other"));
    CHECK(authenticate(d, "admin", "secret"));

    exec(d, "ALTER ROLE alice WITH PASSWORD = 'new';", "admin");
    CHECK_FALSE(authenticate(d, "alice", "pw"));
    CHECK(authenticate(d, "alice", "new"));
    exec(d, "ALTER ROLE alice WITH LOGIN = false;", "admin");
    CHECK_FALSE(authenticate(d, "alice", "new"));

    exec(d, "CREATE USER bob WITH PASSWORD 'b';", "admin");
    CHECK(authenticate(d, "bob", "b"));
    CHECK(select_text(d, "LIST USERS;", "admin") == "admin, 1, ALL | bob, 0, ALL");
    CHECK(failure_of(d, "CREATE USER carol WITH HASHED PASSWORD 'not a hash';", "admin").message == "Invalid hashed password value");
}

TEST_CASE("statements need permission on their table or one of its parents", "[cql.engine][auth]") {
    Database d;
    setup(d);
    CHECK(failure_of(d, "SELECT * FROM ks.t;", "alice").message == "User alice has no SELECT permission on <table ks.t> or any of its parents");
    CHECK(select_text(d, "SELECT key FROM system.local;", "alice").length > 0);

    exec(d, "GRANT SELECT ON KEYSPACE ks TO alice;", "admin");
    exec(d, "SELECT * FROM ks.t;", "alice");
    CHECK(failure_of(d, "INSERT INTO ks.t (k, v) VALUES (1, 1);", "alice").message == "User alice has no MODIFY permission on <table ks.t> or any of its parents");

    exec(d, "GRANT MODIFY ON ks.t TO alice;", "admin");
    exec(d, "BEGIN BATCH INSERT INTO ks.t (k, v) VALUES (1, 1); UPDATE ks.t SET v = 2 WHERE k = 1 IF v = 1; APPLY BATCH;", "alice");
    exec(d, "REVOKE SELECT ON KEYSPACE ks FROM alice;", "admin");
    CHECK(failure_of(d, "UPDATE ks.t SET v = 3 WHERE k = 1 IF v = 2;", "alice").message == "User alice has no SELECT permission on <table ks.t> or any of its parents");
    exec(d, "UPDATE ks.t SET v = 3 WHERE k = 1;", "alice");
    CHECK(failure_of(d, "DROP TABLE ks.t;", "alice").kind == engine::FailureKind::Unauthorized);
    CHECK(failure_of(d, "CREATE KEYSPACE other WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};", "alice").kind == engine::FailureKind::Unauthorized);
    CHECK(failure_of(d, "SELECT * FROM system_auth.roles;", "alice").kind == engine::FailureKind::Unauthorized);
    exec(d, "SELECT * FROM system_auth.roles;", "admin");
}

TEST_CASE("a role holds the permissions of the roles granted to it", "[cql.engine][auth]") {
    Database d;
    setup(d);
    exec(d, "CREATE ROLE readers;", "admin");
    exec(d, "CREATE ROLE staff;", "admin");
    exec(d, "GRANT SELECT ON ks.t TO readers;", "admin");
    exec(d, "GRANT readers TO staff;", "admin");
    exec(d, "GRANT staff TO alice;", "admin");
    exec(d, "SELECT * FROM ks.t;", "alice");
    CHECK(select_text(d, "LIST ROLES OF alice;", "admin") == "alice, 0, 1, {}, ALL | readers, 0, 0, {}, ALL | staff, 0, 0, {}, ALL");
    CHECK(select_text(d, "LIST ROLES OF alice NORECURSIVE;", "admin") == "alice, 0, 1, {}, ALL | staff, 0, 0, {}, ALL");
    CHECK(select_text(d, "LIST ALL PERMISSIONS OF alice;", "admin") == "readers, readers, <table ks.t>, SELECT");

    CHECK(failure_of(d, "GRANT alice TO readers;", "admin").message == "alice is a member of readers");
    CHECK(failure_of(d, "GRANT staff TO alice;", "admin").message == "alice is a member of staff");
    CHECK(failure_of(d, "REVOKE readers FROM alice;", "admin").message == "alice is not a member of readers");

    exec(d, "REVOKE staff FROM alice;", "admin");
    CHECK(failure_of(d, "SELECT * FROM ks.t;", "alice").kind == engine::FailureKind::Unauthorized);

    exec(d, "CREATE ROLE admins WITH SUPERUSER = true;", "admin");
    exec(d, "GRANT admins TO alice;", "admin");
    exec(d, "DROP TABLE ks.t;", "alice");
}

TEST_CASE("permissions follow every change to roles, and a restart", "[cql.engine][auth]") {
    Database d;
    setup(d);
    auto may_read = [&d] {
        return !type_matches_tag<engine::Failure>(run(d, "SELECT * FROM ks.t;", discard_rows(), "alice"));
    };
    exec(d, "CREATE ROLE readers;", "admin");
    exec(d, "CREATE ROLE staff;", "admin");
    exec(d, "GRANT readers TO staff;", "admin");
    exec(d, "GRANT staff TO alice;", "admin");
    CHECK_FALSE(may_read());
    exec(d, "GRANT SELECT ON KEYSPACE ks TO readers;", "admin");
    CHECK(may_read());

    SECTION("restart") {
        reopen(d);
        CHECK(may_read());
    }
    SECTION("a failed statement") {
        failure_of(d, "GRANT EXECUTE ON ks.t TO readers;", "admin");
        CHECK(may_read());
    }
    SECTION("revoked from the role that held it") {
        exec(d, "REVOKE SELECT ON KEYSPACE ks FROM readers;", "admin");
        CHECK_FALSE(may_read());
    }
    SECTION("the role in between is revoked") {
        exec(d, "REVOKE readers FROM staff;", "admin");
        CHECK_FALSE(may_read());
    }
    SECTION("the role in between is dropped, and one of its name created") {
        exec(d, "DROP ROLE staff;", "admin");
        CHECK_FALSE(may_read());
        exec(d, "CREATE ROLE staff;", "admin");
        CHECK_FALSE(may_read());
    }
    SECTION("the keyspace is dropped and created again") {
        exec(d, "DROP KEYSPACE ks;");
        create_keyspace(d);
        exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
        CHECK_FALSE(may_read());
    }
    SECTION("the user itself is dropped") {
        exec(d, "DROP ROLE alice;", "admin");
        CHECK_FALSE(may_read());
    }
    SECTION("superuser status") {
        exec(d, "ALTER ROLE staff WITH SUPERUSER = true;", "admin");
        exec(d, "INSERT INTO ks.t (k) VALUES (1);", "alice");
        exec(d, "ALTER ROLE staff WITH SUPERUSER = false;", "admin");
        CHECK(failure_of(d, "INSERT INTO ks.t (k) VALUES (1);", "alice").kind == engine::FailureKind::Unauthorized);
    }
}

TEST_CASE("the creator of a resource holds its permissions until it is dropped", "[cql.engine][auth]") {
    Database d;
    setup(d);
    exec(d, "GRANT CREATE ON KEYSPACE ks TO alice;", "admin");
    exec(d, "GRANT CREATE ON ALL ROLES TO alice;", "admin");
    exec(d, "CREATE TABLE ks.mine (k int PRIMARY KEY);", "alice");
    exec(d, "INSERT INTO ks.mine (k) VALUES (1);", "alice");
    exec(d, "CREATE ROLE helper;", "alice");
    CHECK(select_text(d, "LIST ALL PERMISSIONS OF alice;", "alice") == "alice, alice, <keyspace ks>, CREATE | alice, alice, <table ks.mine>, ALTER | alice, alice, <table ks.mine>, DROP | alice, alice, <table ks.mine>, SELECT | alice, alice, <table ks.mine>, MODIFY | alice, alice, <table ks.mine>, AUTHORIZE | alice, alice, <table ks.mine>, UNMASK | alice, alice, <table ks.mine>, SELECT_MASKED | alice, alice, <all roles>, CREATE | alice, alice, <role helper>, ALTER | alice, alice, <role helper>, DROP | alice, alice, <role helper>, AUTHORIZE | alice, alice, <role helper>, DESCRIBE");

    exec(d, "DROP TABLE ks.mine;", "alice");
    exec(d, "DROP ROLE helper;", "alice");
    CHECK(select_text(d, "LIST ALL PERMISSIONS OF alice;", "alice") == "alice, alice, <keyspace ks>, CREATE | alice, alice, <all roles>, CREATE");
    exec(d, "CREATE TABLE ks.mine (k int PRIMARY KEY);");
    CHECK(failure_of(d, "INSERT INTO ks.mine (k) VALUES (1);", "alice").kind == engine::FailureKind::Unauthorized);
}

TEST_CASE("granting needs AUTHORIZE and the permission granted", "[cql.engine][auth]") {
    Database d;
    setup(d);
    exec(d, "CREATE ROLE bob WITH LOGIN = true AND PASSWORD = 'b';", "admin");
    exec(d, "GRANT AUTHORIZE ON ks.t TO alice;", "admin");
    CHECK(failure_of(d, "GRANT SELECT ON ks.t TO bob;", "alice").message == "User alice has no SELECT permission on <table ks.t> or any of its parents");
    exec(d, "GRANT SELECT ON ks.t TO alice;", "admin");
    exec(d, "GRANT SELECT ON ks.t TO bob;", "alice");
    exec(d, "SELECT * FROM ks.t;", "bob");

    CHECK(failure_of(d, "GRANT EXECUTE ON ks.t TO bob;", "admin").message == "Resource type DataResource does not support any of the requested permissions");
    CHECK(failure_of(d, "GRANT SELECT ON ks.missing TO bob;", "admin").message == "<table ks.missing> doesn't exist");
    CHECK(failure_of(d, "GRANT SELECT ON ks.t TO nobody;", "admin").message == "Role nobody doesn't exist");
    exec(d, "REVOKE ALL ON ks.t FROM bob;", "admin");
    CHECK(select_text(d, "LIST ALL PERMISSIONS OF bob;", "admin") == "");
}

TEST_CASE("role statements and listings check the caller's roles", "[cql.engine][auth]") {
    Database d;
    setup(d);
    exec(d, "CREATE ROLE other;", "admin");
    CHECK(failure_of(d, "CREATE ROLE nope;", "alice").message == "User alice does not have sufficient privileges to perform the requested operation");
    CHECK(failure_of(d, "DROP ROLE other;", "alice").message == "User alice does not have sufficient privileges to perform the requested operation");
    exec(d, "ALTER ROLE alice WITH PASSWORD = 'mine';", "alice");
    CHECK(failure_of(d, "ALTER ROLE alice WITH LOGIN = false;", "alice").message == "You aren't allowed to alter login");
    CHECK(failure_of(d, "ALTER ROLE alice WITH SUPERUSER = true;", "alice").message == "You aren't allowed to alter your own superuser status or that of a role granted to you");
    CHECK(failure_of(d, "DROP ROLE admin;", "admin").message == "Cannot DROP primary role for current login");

    // a role that does not exist is as unviewable as one that does
    CHECK(failure_of(d, "LIST ROLES OF other;", "alice").message == "You are not authorized to view roles granted to other");
    CHECK(failure_of(d, "LIST ROLES OF ghost;", "alice").message == "You are not authorized to view roles granted to ghost");
    CHECK(failure_of(d, "LIST ALL PERMISSIONS OF ghost;", "alice").message == "You are not authorized to view ghost's permissions");
    CHECK(failure_of(d, "LIST ROLES OF ghost;", "admin").message == "ghost doesn't exist");
    CHECK(select_text(d, "LIST ROLES;", "alice") == "alice, 0, 1, {}, ALL");
    CHECK(failure_of(d, "CREATE ROLE other;", "admin").message == "other already exists");
    exec(d, "CREATE ROLE IF NOT EXISTS other;", "admin");
    CHECK(failure_of(d, "CREATE ROLE r WITH PASSWORD = 'a' AND PASSWORD = 'b';", "admin").message == "Multiple definition for property password");
    CHECK(failure_of(d, "CREATE ROLE r WITH OPTIONS = {'a': 'b'};", "admin").message == "Custom options are not supported by CassandraRoleManager");
}

TEST_CASE("statements about roles need a login", "[cql.engine][auth]") {
    Database d;
    for (String8 cql : {String8("CREATE ROLE r;"), String8("LIST ROLES;"), String8("GRANT SELECT ON ALL KEYSPACES TO r;")}) {
        INFO(cql);
        engine::ExecutionResult result = run(d, cql, discard_rows());
        REQUIRE(type_matches_tag<engine::Failure>(result));
        CHECK(get<engine::Failure>(result).kind == engine::FailureKind::Unauthorized);
    }
}
