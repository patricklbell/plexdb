#include <coroutine>

#include <catch2/catch_test_macros.hpp>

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
    // Empty when the statement succeeds, else its failure's message.
    AutoString8 outcome_as(Database& d, String8 user, String8 cql) {
        INFO(cql);
        engine::ExecutionResult result = run_as(d, user, cql, discard_rows());
        return type_matches_tag<engine::Failure>(result) ? AutoString8(get<engine::Failure>(result).message) : AutoString8("");
    }

    bool unauthorized_as(Database& d, String8 user, String8 cql) {
        engine::ExecutionResult result = run_as(d, user, cql, discard_rows());
        return type_matches_tag<engine::Failure>(result) && get<engine::Failure>(result).kind == engine::FailureKind::Unauthorized;
    }

    AutoString8 rows_as(Database& d, String8 user, String8 cql) {
        INFO(cql);
        CollectedRows           rows;
        engine::ExecutionResult result = run_as(d, user, cql, collect_rows(rows));
        REQUIRE(type_matches_tag<engine::Rows>(result));
        AutoString8 out{""};
        String8     separator = "";
        for (const auto& row : rows.rows) {
            out       = out + separator + row;
            separator = " | ";
        }
        return out;
    }

    bool authenticate(Database& d, String8 role, String8 password) {
        return run_test_task(engine::authenticate(d.database, role, password));
    }

    // A superuser `admin`, a keyspace `ks` with table `t`, and a login role `alice` with no
    // permissions.
    void setup(Database& d) {
        run_test_task(engine::create_superuser_if_missing(d.database, "admin", "secret"));
        exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
        exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
        CHECK(outcome_as(d, "admin", "CREATE ROLE alice WITH LOGIN = true AND PASSWORD = 'pw';") == String8(""));
    }
}

TEST_CASE("A role logs in only with its password and LOGIN", "[cql][engine][auth]") {
    Database d;
    setup(d);
    CHECK(authenticate(d, "admin", "secret"));
    CHECK_FALSE(authenticate(d, "admin", "Secret"));
    CHECK(authenticate(d, "alice", "pw"));
    CHECK_FALSE(authenticate(d, "nobody", "pw"));

    run_test_task(engine::create_superuser_if_missing(d.database, "admin", "other"));
    CHECK(authenticate(d, "admin", "secret"));

    CHECK(outcome_as(d, "admin", "ALTER ROLE alice WITH PASSWORD = 'new';") == String8(""));
    CHECK_FALSE(authenticate(d, "alice", "pw"));
    CHECK(authenticate(d, "alice", "new"));
    CHECK(outcome_as(d, "admin", "ALTER ROLE alice WITH LOGIN = false;") == String8(""));
    CHECK_FALSE(authenticate(d, "alice", "new"));

    CHECK(outcome_as(d, "admin", "CREATE USER bob WITH PASSWORD 'b';") == String8(""));
    CHECK(authenticate(d, "bob", "b"));
    CHECK(rows_as(d, "admin", "LIST USERS;") == String8("admin, 1, ALL | bob, 0, ALL"));
    CHECK(outcome_as(d, "admin", "CREATE USER carol WITH HASHED PASSWORD 'not a hash';") == String8("Invalid hashed password value"));
}

TEST_CASE("Statements need permission on their table or one of its parents", "[cql][engine][auth]") {
    Database d;
    setup(d);
    CHECK(outcome_as(d, "alice", "SELECT * FROM ks.t;") == String8("User alice has no SELECT permission on <table ks.t> or any of its parents"));
    CHECK(rows_as(d, "alice", "SELECT key FROM system.local;").length > 0);

    CHECK(outcome_as(d, "admin", "GRANT SELECT ON KEYSPACE ks TO alice;") == String8(""));
    CHECK(outcome_as(d, "alice", "SELECT * FROM ks.t;") == String8(""));
    CHECK(outcome_as(d, "alice", "INSERT INTO ks.t (k, v) VALUES (1, 1);") == String8("User alice has no MODIFY permission on <table ks.t> or any of its parents"));

    CHECK(outcome_as(d, "admin", "GRANT MODIFY ON ks.t TO alice;") == String8(""));
    CHECK(outcome_as(d, "alice", "BEGIN BATCH INSERT INTO ks.t (k, v) VALUES (1, 1); UPDATE ks.t SET v = 2 WHERE k = 1 IF v = 1; APPLY BATCH;") == String8(""));
    CHECK(outcome_as(d, "admin", "REVOKE SELECT ON KEYSPACE ks FROM alice;") == String8(""));
    CHECK(outcome_as(d, "alice", "UPDATE ks.t SET v = 3 WHERE k = 1 IF v = 2;") == String8("User alice has no SELECT permission on <table ks.t> or any of its parents"));
    CHECK(outcome_as(d, "alice", "UPDATE ks.t SET v = 3 WHERE k = 1;") == String8(""));
    CHECK(unauthorized_as(d, "alice", "DROP TABLE ks.t;"));
    CHECK(unauthorized_as(d, "alice", "CREATE KEYSPACE other WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};"));
    CHECK(unauthorized_as(d, "alice", "SELECT * FROM system_auth.roles;"));
    CHECK(outcome_as(d, "admin", "SELECT * FROM system_auth.roles;") == String8(""));
}

TEST_CASE("A role holds the permissions of the roles granted to it", "[cql][engine][auth]") {
    Database d;
    setup(d);
    CHECK(outcome_as(d, "admin", "CREATE ROLE readers;") == String8(""));
    CHECK(outcome_as(d, "admin", "CREATE ROLE staff;") == String8(""));
    CHECK(outcome_as(d, "admin", "GRANT SELECT ON ks.t TO readers;") == String8(""));
    CHECK(outcome_as(d, "admin", "GRANT readers TO staff;") == String8(""));
    CHECK(outcome_as(d, "admin", "GRANT staff TO alice;") == String8(""));
    CHECK(outcome_as(d, "alice", "SELECT * FROM ks.t;") == String8(""));
    CHECK(rows_as(d, "admin", "LIST ROLES OF alice;") == String8("alice, 0, 1, {}, ALL | readers, 0, 0, {}, ALL | staff, 0, 0, {}, ALL"));
    CHECK(rows_as(d, "admin", "LIST ROLES OF alice NORECURSIVE;") == String8("alice, 0, 1, {}, ALL | staff, 0, 0, {}, ALL"));
    CHECK(rows_as(d, "admin", "LIST ALL PERMISSIONS OF alice;") == String8("readers, readers, <table ks.t>, SELECT"));

    CHECK(outcome_as(d, "admin", "GRANT alice TO readers;") == String8("alice is a member of readers"));
    CHECK(outcome_as(d, "admin", "GRANT staff TO alice;") == String8("alice is a member of staff"));
    CHECK(outcome_as(d, "admin", "REVOKE readers FROM alice;") == String8("alice is not a member of readers"));

    CHECK(outcome_as(d, "admin", "REVOKE staff FROM alice;") == String8(""));
    CHECK(unauthorized_as(d, "alice", "SELECT * FROM ks.t;"));

    CHECK(outcome_as(d, "admin", "CREATE ROLE admins WITH SUPERUSER = true;") == String8(""));
    CHECK(outcome_as(d, "admin", "GRANT admins TO alice;") == String8(""));
    CHECK(outcome_as(d, "alice", "DROP TABLE ks.t;") == String8(""));
}

TEST_CASE("The creator of a resource holds its permissions until it is dropped", "[cql][engine][auth]") {
    Database d;
    setup(d);
    CHECK(outcome_as(d, "admin", "GRANT CREATE ON KEYSPACE ks TO alice;") == String8(""));
    CHECK(outcome_as(d, "admin", "GRANT CREATE ON ALL ROLES TO alice;") == String8(""));
    CHECK(outcome_as(d, "alice", "CREATE TABLE ks.mine (k int PRIMARY KEY);") == String8(""));
    CHECK(outcome_as(d, "alice", "INSERT INTO ks.mine (k) VALUES (1);") == String8(""));
    CHECK(outcome_as(d, "alice", "CREATE ROLE helper;") == String8(""));
    CHECK(rows_as(d, "alice", "LIST ALL PERMISSIONS OF alice;") == String8("alice, alice, <keyspace ks>, CREATE | alice, alice, <table ks.mine>, ALTER | alice, alice, <table ks.mine>, DROP | alice, alice, <table ks.mine>, SELECT | alice, alice, <table ks.mine>, MODIFY | alice, alice, <table ks.mine>, AUTHORIZE | alice, alice, <table ks.mine>, UNMASK | alice, alice, <table ks.mine>, SELECT_MASKED | alice, alice, <all roles>, CREATE | alice, alice, <role helper>, ALTER | alice, alice, <role helper>, DROP | alice, alice, <role helper>, AUTHORIZE | alice, alice, <role helper>, DESCRIBE"));

    CHECK(outcome_as(d, "alice", "DROP TABLE ks.mine;") == String8(""));
    CHECK(outcome_as(d, "alice", "DROP ROLE helper;") == String8(""));
    CHECK(rows_as(d, "alice", "LIST ALL PERMISSIONS OF alice;") == String8("alice, alice, <keyspace ks>, CREATE | alice, alice, <all roles>, CREATE"));
    exec(d, "CREATE TABLE ks.mine (k int PRIMARY KEY);");
    CHECK(unauthorized_as(d, "alice", "INSERT INTO ks.mine (k) VALUES (1);"));
}

TEST_CASE("Granting needs AUTHORIZE and the permission granted", "[cql][engine][auth]") {
    Database d;
    setup(d);
    CHECK(outcome_as(d, "admin", "CREATE ROLE bob WITH LOGIN = true AND PASSWORD = 'b';") == String8(""));
    CHECK(outcome_as(d, "admin", "GRANT AUTHORIZE ON ks.t TO alice;") == String8(""));
    CHECK(outcome_as(d, "alice", "GRANT SELECT ON ks.t TO bob;") == String8("User alice has no SELECT permission on <table ks.t> or any of its parents"));
    CHECK(outcome_as(d, "admin", "GRANT SELECT ON ks.t TO alice;") == String8(""));
    CHECK(outcome_as(d, "alice", "GRANT SELECT ON ks.t TO bob;") == String8(""));
    CHECK(outcome_as(d, "bob", "SELECT * FROM ks.t;") == String8(""));

    CHECK(outcome_as(d, "admin", "GRANT EXECUTE ON ks.t TO bob;") == String8("Resource type DataResource does not support any of the requested permissions"));
    CHECK(outcome_as(d, "admin", "GRANT SELECT ON ks.missing TO bob;") == String8("<table ks.missing> doesn't exist"));
    CHECK(outcome_as(d, "admin", "GRANT SELECT ON ks.t TO nobody;") == String8("Role nobody doesn't exist"));
    CHECK(outcome_as(d, "admin", "REVOKE ALL ON ks.t FROM bob;") == String8(""));
    CHECK(rows_as(d, "admin", "LIST ALL PERMISSIONS OF bob;") == String8(""));
}

TEST_CASE("Role statements and listings check the caller's roles", "[cql][engine][auth]") {
    Database d;
    setup(d);
    CHECK(outcome_as(d, "admin", "CREATE ROLE other;") == String8(""));
    CHECK(outcome_as(d, "alice", "CREATE ROLE nope;") == String8("User alice does not have sufficient privileges to perform the requested operation"));
    CHECK(outcome_as(d, "alice", "DROP ROLE other;") == String8("User alice does not have sufficient privileges to perform the requested operation"));
    CHECK(outcome_as(d, "alice", "ALTER ROLE alice WITH PASSWORD = 'mine';") == String8(""));
    CHECK(outcome_as(d, "alice", "ALTER ROLE alice WITH LOGIN = false;") == String8("You aren't allowed to alter login"));
    CHECK(outcome_as(d, "alice", "ALTER ROLE alice WITH SUPERUSER = true;") == String8("You aren't allowed to alter your own superuser status or that of a role granted to you"));
    CHECK(outcome_as(d, "admin", "DROP ROLE admin;") == String8("Cannot DROP primary role for current login"));

    // a role that does not exist is as unviewable as one that does
    CHECK(outcome_as(d, "alice", "LIST ROLES OF other;") == String8("You are not authorized to view roles granted to other"));
    CHECK(outcome_as(d, "alice", "LIST ROLES OF ghost;") == String8("You are not authorized to view roles granted to ghost"));
    CHECK(outcome_as(d, "alice", "LIST ALL PERMISSIONS OF ghost;") == String8("You are not authorized to view ghost's permissions"));
    CHECK(outcome_as(d, "admin", "LIST ROLES OF ghost;") == String8("ghost doesn't exist"));
    CHECK(rows_as(d, "alice", "LIST ROLES;") == String8("alice, 0, 1, {}, ALL"));
    CHECK(outcome_as(d, "admin", "CREATE ROLE other;") == String8("other already exists"));
    CHECK(outcome_as(d, "admin", "CREATE ROLE IF NOT EXISTS other;") == String8(""));
    CHECK(outcome_as(d, "admin", "CREATE ROLE r WITH PASSWORD = 'a' AND PASSWORD = 'b';") == String8("Multiple definition for property password"));
    CHECK(outcome_as(d, "admin", "CREATE ROLE r WITH OPTIONS = {'a': 'b'};") == String8("Custom options are not supported by CassandraRoleManager"));
}

TEST_CASE("Statements about roles need a login", "[cql][engine][auth]") {
    Database d;
    for (String8 cql : {String8("CREATE ROLE r;"), String8("LIST ROLES;"), String8("GRANT SELECT ON ALL KEYSPACES TO r;")}) {
        INFO(cql);
        engine::ExecutionResult result = run(d, cql, discard_rows());
        REQUIRE(type_matches_tag<engine::Failure>(result));
        CHECK(get<engine::Failure>(result).kind == engine::FailureKind::Unauthorized);
    }
}
