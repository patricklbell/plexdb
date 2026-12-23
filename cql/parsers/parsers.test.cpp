#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cql/test_macros/test_macros.h>

import plexdb.base;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.dynamic.containers;

import cql.parsers;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;
using namespace cql::parsers;

TEST_CASE("CQL CREATE KEYSPACE", "[cql.cql]") {
    SECTION("basic") {
        auto result = parse("CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': '1'};").statement;
        REQUIRE(result.has_value());
        auto& stmt = get<CreateKeyspace>(result->value);
        REQUIRE(stmt.name == "ks");
        REQUIRE(stmt.if_not_exists == false);
    }
    SECTION("if not exists") {
        auto result = parse("CREATE KEYSPACE IF NOT EXISTS ks WITH replication = {'class': 'SimpleStrategy'};").statement;
        REQUIRE(result.has_value());
        auto& stmt = get<CreateKeyspace>(result->value);
        REQUIRE(stmt.if_not_exists == true);
    }
}

TEST_CASE("CQL USE KEYSPACE", "[cql.cql]") {
    auto result = parse("USE my_keyspace;").statement;
    REQUIRE(result.has_value());
    auto& stmt = get<UseKeyspace>(result->value);
    REQUIRE(stmt.keyspace == "my_keyspace");
}

TEST_CASE("CQL DROP KEYSPACE", "[cql.cql]") {
    auto result = parse("DROP KEYSPACE IF EXISTS ks;").statement;
    REQUIRE(result.has_value());
    auto& stmt = get<DropKeyspace>(result->value);
    REQUIRE(stmt.if_exists == true);
    REQUIRE(stmt.keyspace == "ks");
}

TEST_CASE("CQL CREATE KEYSPACE statements", "[cql.parser]") {
    SECTION("Basic CREATE KEYSPACE") {
        auto query  = "CREATE KEYSPACE my_keyspace WITH replication = 'SimpleStrategy';";
        auto result = parse(query).statement;
    }
}

TEST_CASE("CQL CREATE TABLE", "[cql.cql]") {
    SECTION("simple table with inline primary key") {
        auto result = parse("CREATE TABLE ks.tbl (id int PRIMARY KEY, name text, age int);").statement;

        REQUIRE(result.has_value());
        auto& stmt = get<CreateTable>(result->value);
        REQUIRE(stmt.name.table_name == "tbl");
        REQUIRE(stmt.column_definitions.length == 3);
    }

    SECTION("CREATE KEYSPACE IF NOT EXISTS") {
        auto query  = "CREATE KEYSPACE IF NOT EXISTS test_ks WITH replication = 'NetworkTopologyStrategy';";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<CreateKeyspace>(result->value));

        const auto& ks = get<CreateKeyspace>(result->value);
        REQUIRE(ks.name == "test_ks");
        REQUIRE(ks.if_not_exists == true);
        REQUIRE(ks.options.identifier_values.length == 1);
        REQUIRE(ks.options.identifier_values[0].first == "replication");
        // @note quoted option values are stored as Literal{AutoString8}
        REQUIRE(type_matches_tag<Literal>(ks.options.identifier_values[0].second));
        REQUIRE(get<AutoString8>(get<Literal>(ks.options.identifier_values[0].second).value) == "NetworkTopologyStrategy");
    }

    SECTION("CREATE KEYSPACE with multiple options") {
        auto query  = "CREATE KEYSPACE prod WITH replication = 'SimpleStrategy' AND durable_writes = 'true';";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<CreateKeyspace>(result->value));

        const auto& ks = get<CreateKeyspace>(result->value);
        REQUIRE(ks.name == "prod");
        REQUIRE(ks.if_not_exists == false);
        REQUIRE(ks.options.identifier_values.length == 2);
        REQUIRE(ks.options.identifier_values[0].first == "replication");
        // @note quoted option values are stored as Literal{AutoString8}
        REQUIRE(type_matches_tag<Literal>(ks.options.identifier_values[0].second));
        REQUIRE(get<AutoString8>(get<Literal>(ks.options.identifier_values[0].second).value) == "SimpleStrategy");
        REQUIRE(ks.options.identifier_values[1].first == "durable_writes");
        REQUIRE(type_matches_tag<Literal>(ks.options.identifier_values[1].second));
        REQUIRE(get<AutoString8>(get<Literal>(ks.options.identifier_values[1].second).value) == "true");
    }

    SECTION("CREATE KEYSPACE with three options") {
        auto query  = "CREATE KEYSPACE multi_opt WITH replication = 'NetworkTopologyStrategy' AND durable_writes = 'true' AND strategy_class = 'SimpleStrategy';";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<CreateKeyspace>(result->value));

        const auto& ks = get<CreateKeyspace>(result->value);
        REQUIRE(ks.options.identifier_values.length == 3);
        REQUIRE(ks.options.identifier_values[0].first == "replication");
        REQUIRE(ks.options.identifier_values[1].first == "durable_writes");
        REQUIRE(ks.options.identifier_values[2].first == "strategy_class");
    }

    SECTION("CREATE KEYSPACE case insensitive") {
        auto query  = "create keyspace TestKS with replication = 'test';";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<CreateKeyspace>(result->value));

        const auto& ks = get<CreateKeyspace>(result->value);
        REQUIRE(ks.name == "testks"); // @note CQL folds unquoted identifiers to lowercase
    }

    SECTION("CREATE KEYSPACE with underscore in name") {
        auto query  = "CREATE KEYSPACE my_test_keyspace WITH replication = 'SimpleStrategy';";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& ks = get<CreateKeyspace>(result->value);
        REQUIRE(ks.name == "my_test_keyspace");
    }

    SECTION("CREATE KEYSPACE with mixed case IF NOT EXISTS") {
        auto query  = "CREATE KEYSPACE If Not Exists mixed_case WITH replication = 'test';";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& ks = get<CreateKeyspace>(result->value);
        REQUIRE(ks.if_not_exists == true);
        REQUIRE(ks.name == "mixed_case");
    }

    SECTION("CREATE KEYSPACE with quoted option value") {
        // @note CQL uses '' to escape single quotes inside strings, not backslash
        auto query  = "CREATE KEYSPACE ks WITH replication = '{''class'': ''SimpleStrategy''}';";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& ks = get<CreateKeyspace>(result->value);
        REQUIRE(ks.options.identifier_values.length == 1);
    }
}

TEST_CASE("CQL CREATE TABLE statements", "[cql.parser]") {
    SECTION("Basic CREATE TABLE with single column") {
        auto query  = "CREATE TABLE ks.users (id int PRIMARY KEY);";
        auto result = parse(query).statement;
    }

    SECTION("if not exists") {
        auto result = parse("CREATE TABLE IF NOT EXISTS tbl (id int PRIMARY KEY);").statement;
        REQUIRE(result.has_value());
        auto& stmt = get<CreateTable>(result->value);
        REQUIRE(stmt.if_not_exists == true);
    }
}

TEST_CASE("CQL DROP TABLE", "[cql.cql]") {
    auto result = parse("DROP TABLE IF EXISTS ks.tbl;").statement;
    REQUIRE(result.has_value());
    auto& stmt = get<DropTable>(result->value);
    REQUIRE(stmt.if_exists == true);
    REQUIRE(stmt.table.table_name == "tbl");
}

TEST_CASE("CQL TRUNCATE", "[cql.cql]") {
    auto result = parse("TRUNCATE TABLE ks.tbl;").statement;
    REQUIRE(result.has_value());
    auto& stmt = get<TruncateTable>(result->value);
    REQUIRE(stmt.table.table_name == "tbl");
}

TEST_CASE("CQL INSERT INTO", "[cql.cql]") {
    SECTION("with column names and values") {
        auto result = parse("INSERT INTO tbl (id, name) VALUES (1, 'hello');").statement;
        REQUIRE(result.has_value());
        auto& stmt = get<Insert>(result->value);
        REQUIRE(stmt.table.table_name == "tbl");
        auto& nv = get<Insert::NamesValues>(stmt.insert_clause);
        REQUIRE(nv.names.length == 2);
        REQUIRE(nv.values.length == 2);
    }

    SECTION("whitespace before comma in column name list") {
        auto result = parse("INSERT INTO tbl (id , name) VALUES (1, 'hello');").statement;
        REQUIRE(result.has_value());
        auto& nv = get<Insert::NamesValues>(get<Insert>(result->value).insert_clause);
        REQUIRE(nv.names.length == 2);
    }

    SECTION("whitespace before comma in values list") {
        auto result = parse("INSERT INTO tbl (id, name) VALUES (1 , 'hello');").statement;
        REQUIRE(result.has_value());
        auto& nv = get<Insert::NamesValues>(get<Insert>(result->value).insert_clause);
        REQUIRE(nv.values.length == 2);
    }

    SECTION("CREATE TABLE with multiple columns") {
        auto query  = "CREATE TABLE ks.users (id int PRIMARY KEY, name text, age int);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<CreateTable>(result->value));

        const auto& tbl = get<CreateTable>(result->value);
        REQUIRE(tbl.name.table_name == "users");
        REQUIRE(tbl.column_definitions.length == 3);

        REQUIRE(tbl.column_definitions[0].name.identifier == "id");
        REQUIRE(tbl.column_definitions[0].type == type::ast::create_basic(type::Basic::int_));
        REQUIRE(tbl.column_definitions[0].primary_key == true);

        REQUIRE(tbl.column_definitions[1].name.identifier == "name");
        REQUIRE(tbl.column_definitions[1].type == type::ast::create_basic(type::Basic::text));
        REQUIRE(tbl.column_definitions[1].primary_key == false);

        REQUIRE(tbl.column_definitions[2].name.identifier == "age");
        REQUIRE(tbl.column_definitions[2].type == type::ast::create_basic(type::Basic::int_));
        REQUIRE(tbl.column_definitions[2].primary_key == false);
    }

    SECTION("CREATE TABLE IF NOT EXISTS") {
        auto query  = "CREATE TABLE IF NOT EXISTS ks.products (sku int PRIMARY KEY, name text, price int);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<CreateTable>(result->value));

        const auto& tbl = get<CreateTable>(result->value);
        REQUIRE(tbl.name.table_name == "products");
        REQUIRE(tbl.if_not_exists == true);
        REQUIRE(tbl.column_definitions.length == 3);
    }

    SECTION("CREATE TABLE with various data types") {
        auto query  = "CREATE TABLE ks.data (id int PRIMARY KEY, name text, count bigint, created timestamp, active boolean);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& tbl = get<CreateTable>(result->value);
        REQUIRE(tbl.column_definitions.length == 5);
        REQUIRE(tbl.column_definitions[0].type == type::ast::create_basic(type::Basic::int_));
        REQUIRE(tbl.column_definitions[1].type == type::ast::create_basic(type::Basic::text));
        REQUIRE(tbl.column_definitions[2].type == type::ast::create_basic(type::Basic::bigint));
        REQUIRE(tbl.column_definitions[3].type == type::ast::create_basic(type::Basic::timestamp));
        REQUIRE(tbl.column_definitions[4].type == type::ast::create_basic(type::Basic::boolean));
    }

    SECTION("CREATE TABLE with FLOAT and DOUBLE types") {
        auto query  = "CREATE TABLE prod.metrics (id int PRIMARY KEY, temperature float, precision_value double);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& tbl = get<CreateTable>(result->value);
        REQUIRE(tbl.column_definitions.length == 3);
        REQUIRE(tbl.column_definitions[1].type == type::ast::create_basic(type::Basic::float_));
        REQUIRE(tbl.column_definitions[2].type == type::ast::create_basic(type::Basic::double_));
    }

    SECTION("CREATE TABLE with UUID type") {
        auto query  = "CREATE TABLE ks.sessions (session_id uuid PRIMARY KEY, user_id int);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& tbl = get<CreateTable>(result->value);
        REQUIRE(tbl.column_definitions.length == 2);
        REQUIRE(tbl.column_definitions[0].type == type::ast::create_basic(type::Basic::uuid));
        REQUIRE(tbl.column_definitions[0].primary_key == true);
    }

    SECTION("CREATE TABLE case insensitive") {
        auto query  = "create table ks.TestTable (Id INT primary key, Name TEXT);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<CreateTable>(result->value));

        const auto& tbl = get<CreateTable>(result->value);
        REQUIRE(tbl.name.table_name == "testtable"); // @note case folding
    }

    SECTION("CREATE TABLE with non-primary key as last column") {
        auto query  = "CREATE TABLE ks.test (id int PRIMARY KEY, data text);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& tbl = get<CreateTable>(result->value);
        REQUIRE(tbl.column_definitions[0].primary_key == true);
        REQUIRE(tbl.column_definitions[1].primary_key == false);
    }

    SECTION("CREATE TABLE with primary key in middle") {
        auto query  = "CREATE TABLE ks.test (name text, id int PRIMARY KEY, email text);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& tbl = get<CreateTable>(result->value);
        REQUIRE(tbl.column_definitions.length == 3);
        REQUIRE(tbl.column_definitions[0].primary_key == false);
        REQUIRE(tbl.column_definitions[1].primary_key == true);
        REQUIRE(tbl.column_definitions[2].primary_key == false);
    }

    SECTION("CREATE TABLE with many columns") {
        auto query  = "CREATE TABLE ks.large (c1 int PRIMARY KEY, c2 text, c3 bigint, c4 timestamp, c5 boolean, c6 float, c7 double);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& tbl = get<CreateTable>(result->value);
        REQUIRE(tbl.column_definitions.length == 7);
    }

    SECTION("CREATE TABLE with underscore column names") {
        auto query  = "CREATE TABLE ks.test (user_id int PRIMARY KEY, first_name text, last_name text);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& tbl = get<CreateTable>(result->value);
        REQUIRE(tbl.column_definitions[0].name.identifier == "user_id");
        REQUIRE(tbl.column_definitions[1].name.identifier == "first_name");
        REQUIRE(tbl.column_definitions[2].name.identifier == "last_name");
    }
}

TEST_CASE("CQL INSERT INTO statements", "[cql.parser]") {
    SECTION("INSERT INTO with integer values") {
        auto query  = "INSERT INTO ks.users VALUES (1, 2, 3);";
        auto result = parse(query).statement;
    }

    SECTION("if not exists") {
        auto result = parse("INSERT INTO tbl (id) VALUES (1) IF NOT EXISTS;").statement;
        REQUIRE(result.has_value());
        auto& stmt = get<Insert>(result->value);
        REQUIRE(stmt.if_not_exists == true);
    }
}

TEST_CASE("CQL SELECT", "[cql.cql]") {
    SECTION("select star") {
        auto result = parse("SELECT * FROM tbl;").statement;
        REQUIRE(result.has_value());
        auto& stmt = get<Select>(result->value);
        REQUIRE(stmt.from.table_name == "tbl");
    }

    SECTION("INSERT INTO with string values") {
        auto query  = "INSERT INTO my_ks.table VALUES ('text1', 'text2');";
        auto result = parse(query).statement;
    }

    SECTION("select columns") {
        auto result = parse("SELECT id, name FROM ks.tbl;").statement;
        REQUIRE(result.has_value());
        auto& stmt = get<Select>(result->value);
        REQUIRE(stmt.from.table_name == "tbl");
    }

    SECTION("INSERT INTO with mixed values") {
        auto query  = "INSERT INTO app.users VALUES (123, 'John Doe', 'john@example.com');";
        auto result = parse(query).statement;
    }

    SECTION("select with where") {
        auto result = parse("SELECT * FROM tbl WHERE id = 1;").statement;
        REQUIRE(result.has_value());
        auto& stmt = get<Select>(result->value);
        REQUIRE(stmt.where.has_value());
    }

    SECTION("INSERT INTO with single value") {
        auto query  = "INSERT INTO test.data VALUES (42);";
        auto result = parse(query).statement;
    }

    SECTION("select with limit") {
        auto result = parse("SELECT * FROM tbl LIMIT 10;").statement;
        REQUIRE(result.has_value());
        [[maybe_unused]] auto& stmt = get<Select>(result->value);
    }

    SECTION("INSERT INTO with negative integers") {
        // @note negation is represented as UnaryMinusArithmeticOperation, not a folded Literal
        auto query  = "INSERT INTO ks.data VALUES (-100, -50, -1);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& ins = get<Insert>(result->value);
        const auto& nv  = get<Insert::NamesValues>(ins.insert_clause);
        REQUIRE(nv.values.length == 3);
        auto check_neg = [](const Term& t, S64 expected) {
            const auto& arith = get<ArithmeticOperation>(t.value);
            const auto& unary = get<UnaryMinusArithmeticOperation>(arith.value);
            REQUIRE(get<S64>(get<Literal>(unary.operand.value).value) == expected);
        };
        check_neg(nv.values[0], 100);
        check_neg(nv.values[1], 50);
        check_neg(nv.values[2], 1);
    }

    SECTION("INSERT INTO arithmetic precedence") {
        auto  query  = "INSERT INTO ks.data VALUES (1 + 2 * 3 - 5);";
        auto  pr     = parse(query);
        auto& result = pr.statement;
        UNSCOPED_INFO(String8(pr.err));
        REQUIRE(result.has_value());
        const auto& ins  = get<Insert>(result->value);
        const auto& expr = get<ArithmeticOperation>(get<Insert::NamesValues>(ins.insert_clause).values[0].value);
        const auto& top  = get<BinaryArithmeticOperation>(expr.value);
        REQUIRE(top.op == ArithmeticOperator::minus);

        const auto& left     = get<ArithmeticOperation>(top.lhs.value);
        const auto& left_bin = get<BinaryArithmeticOperation>(left.value);
        REQUIRE(left_bin.op == ArithmeticOperator::plus);
        REQUIRE(get<S64>(get<Literal>(left_bin.lhs.value).value) == 1);

        const auto& times_expr = get<ArithmeticOperation>(left_bin.rhs.value);
        const auto& times_bin  = get<BinaryArithmeticOperation>(times_expr.value);
        REQUIRE(times_bin.op == ArithmeticOperator::times);
        REQUIRE(get<S64>(get<Literal>(times_bin.lhs.value).value) == 2);
        REQUIRE(get<S64>(get<Literal>(times_bin.rhs.value).value) == 3);
        REQUIRE(get<S64>(get<Literal>(top.rhs.value).value) == 5);
    }

    SECTION("INSERT INTO modulo operator") {
        auto  query  = "INSERT INTO ks.data VALUES (20 % 6);";
        auto  pr     = parse(query);
        auto& result = pr.statement;
        UNSCOPED_INFO(String8(pr.err));
        REQUIRE(result.has_value());
        const auto& ins     = get<Insert>(result->value);
        const auto& expr    = get<ArithmeticOperation>(get<Insert::NamesValues>(ins.insert_clause).values[0].value);
        const auto& mod_bin = get<BinaryArithmeticOperation>(expr.value);
        REQUIRE(mod_bin.op == ArithmeticOperator::mod);
        REQUIRE(get<S64>(get<Literal>(mod_bin.lhs.value).value) == 20);
        REQUIRE(get<S64>(get<Literal>(mod_bin.rhs.value).value) == 6);
    }

    SECTION("INSERT INTO named values with arithmetic expression") {
        auto  query  = "INSERT INTO ks.data (id, tag) VALUES (1 + 2 * 3, 'mul_precedence');";
        auto  pr     = parse(query);
        auto& result = pr.statement;
        UNSCOPED_INFO(String8(pr.err));
        REQUIRE(result.has_value());
    }

    SECTION("INSERT INTO named values with string concatenation") {
        auto  query  = "INSERT INTO ks.data (id, tag) VALUES (1, 'he' + 'llo');";
        auto  pr     = parse(query);
        auto& result = pr.statement;
        UNSCOPED_INFO(String8(pr.err));
        REQUIRE(result.has_value());
    }

    SECTION("INSERT INTO named values with function call") {
        auto  query  = "INSERT INTO ks.data (id, tag) VALUES (toDate(86400000), 'date');";
        auto  pr     = parse(query);
        auto& result = pr.statement;
        UNSCOPED_INFO(String8(pr.err));
        REQUIRE(result.has_value());
    }

    SECTION("INSERT INTO with large integer") {
        auto query  = "INSERT INTO ks.data VALUES (9223372036854775807);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& ins = get<Insert>(result->value);
        REQUIRE(get<Insert::NamesValues>(ins.insert_clause).values.length == 1);
        REQUIRE(get<S64>(get<Literal>(get<Insert::NamesValues>(ins.insert_clause).values[0].value).value) == 9223372036854775807LL);
    }

    SECTION("INSERT INTO case insensitive") {
        auto query  = "insert into ks.tbl values (1, 'test');";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Insert>(result->value));
    }

    SECTION("INSERT INTO with empty string") {
        auto query  = "INSERT INTO ks.tbl VALUES ('');";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& ins = get<Insert>(result->value);
        REQUIRE(get<Insert::NamesValues>(ins.insert_clause).values.length == 1);
        REQUIRE(get<AutoString8>(get<Literal>(get<Insert::NamesValues>(ins.insert_clause).values[0].value).value) == "");
    }

    SECTION("INSERT INTO with string containing spaces") {
        auto query  = "INSERT INTO ks.tbl VALUES ('hello world', 'foo bar baz');";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& ins = get<Insert>(result->value);
        REQUIRE(get<Insert::NamesValues>(ins.insert_clause).values.length == 2);
        REQUIRE(get<AutoString8>(get<Literal>(get<Insert::NamesValues>(ins.insert_clause).values[0].value).value) == "hello world");
        REQUIRE(get<AutoString8>(get<Literal>(get<Insert::NamesValues>(ins.insert_clause).values[1].value).value) == "foo bar baz");
    }

    SECTION("INSERT INTO with escaped quotes") {
        // @note CQL uses '' to escape single quotes inside strings, not backslash
        auto query  = "INSERT INTO ks.tbl VALUES ('''quoted''');";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& ins = get<Insert>(result->value);
        REQUIRE(get<Insert::NamesValues>(ins.insert_clause).values.length == 1);
        REQUIRE(get<AutoString8>(get<Literal>(get<Insert::NamesValues>(ins.insert_clause).values[0].value).value) == "'quoted'");
    }

    SECTION("INSERT INTO with zero value") {
        auto query  = "INSERT INTO ks.tbl VALUES (0);";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& ins = get<Insert>(result->value);
        REQUIRE(get<S64>(get<Literal>(get<Insert::NamesValues>(ins.insert_clause).values[0].value).value) == 0);
    }

    SECTION("INSERT INTO with multiple string values") {
        auto query  = "INSERT INTO app.messages VALUES ('msg1', 'msg2', 'msg3', 'msg4', 'msg5');";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& ins = get<Insert>(result->value);
        REQUIRE(get<Insert::NamesValues>(ins.insert_clause).values.length == 5);
        for (size_t i = 0; i < 5; ++i) {
            REQUIRE(type_matches_tag<AutoString8>(get<Literal>(get<Insert::NamesValues>(ins.insert_clause).values[0].value).value));
        }
    }
}

TEST_CASE("CQL SELECT FROM statements", "[cql.parser]") {
    SECTION("Basic SELECT FROM") {
        auto query  = "SELECT * FROM ks.users;";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Select>(result->value));

        const auto& sel = get<Select>(result->value);
        REQUIRE(*sel.from.keyspace_name == "ks");
        REQUIRE(sel.from.table_name == "users");
    }

    SECTION("SELECT FROM case insensitive") {
        auto query  = "select * from TestTable;";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Select>(result->value));

        const auto& sel = get<Select>(result->value);
        REQUIRE(!sel.from.keyspace_name);
        REQUIRE(sel.from.table_name == "testtable"); // @note CQL folds unquoted identifiers to lowercase
    }

    SECTION("SELECT FROM with underscores") {
        auto query  = "SELECT * FROM my_table;";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& sel = get<Select>(result->value);
        REQUIRE(!sel.from.keyspace_name);
        REQUIRE(sel.from.table_name == "my_table");
    }

    SECTION("SELECT FROM with mixed case keywords") {
        auto query  = "SeLeCt * FrOm ks.tbl;";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Select>(result->value));
    }

    SECTION("SELECT FROM with extra whitespace") {
        auto query  = "SELECT   *   FROM   ks.users  ;";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& sel = get<Select>(result->value);
        REQUIRE(*sel.from.keyspace_name == "ks");
        REQUIRE(sel.from.table_name == "users");
    }

    SECTION("SELECT FROM with leading/trailing whitespace") {
        auto query  = "  SELECT * FROM ks.users;  ";
        auto result = parse(query).statement;

        REQUIRE(result.has_value());
        const auto& sel = get<Select>(result->value);
        REQUIRE(*sel.from.keyspace_name == "ks");
        REQUIRE(sel.from.table_name == "users");
    }
}

TEST_CASE("CQL Invalid syntax handling", "[cql.parser]") {
    SECTION("Invalid keyword") {
        auto query  = "INVALID STATEMENT;";
        auto result = parse(query).statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Missing table name in CREATE TABLE") {
        auto query  = "CREATE TABLE;";
        auto result = parse(query).statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("SELECT with column selection") {
        // @todo
    }

    SECTION("Missing parentheses in CREATE TABLE") {
        auto query  = "CREATE TABLE ks.users id int PRIMARY KEY;";
        auto result = parse(query).statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Missing WITH in CREATE KEYSPACE") {
        auto query  = "CREATE KEYSPACE ks replication = 'test';";
        auto result = parse(query).statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Empty query") {
        auto query  = "";
        auto result = parse(query).statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Only whitespace") {
        auto query  = "   \n\t  ";
        auto result = parse(query).statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Unclosed string in INSERT") {
        auto query  = "INSERT INTO ks.tbl VALUES ('unclosed);";
        auto result = parse(query).statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Missing comma between columns") {
        auto query  = "CREATE TABLE ks.test (id int PRIMARY KEY name text);";
        auto result = parse(query).statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Missing comma between values") {
        auto query  = "INSERT INTO ks.tbl VALUES (1 2 3);";
        auto result = parse(query).statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Unknown identifier in data-type position parses as a UDT reference") {
        // @note The parser cannot tell at parse time whether `invalidtype` is a UDT name
        // or a misspelled built-in, so it emits an ast::UdtRef. Resolution against the
        // keyspace happens at engine time and is where unknown UDTs are rejected.
        auto query  = "CREATE TABLE ks.test (id invalidtype PRIMARY KEY);";
        auto result = parse(query).statement;
        REQUIRE(result.has_value());
    }

    SECTION("Missing closing parenthesis in INSERT") {
        auto query  = "INSERT INTO ks.tbl VALUES (1, 2, 3;";
        auto result = parse(query).statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Missing closing parenthesis in CREATE TABLE") {
        auto query  = "CREATE TABLE ks.test (id int PRIMARY KEY;";
        auto result = parse(query).statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("select json") {
        auto result = parse("SELECT JSON * FROM tbl;").statement;
        REQUIRE(result.has_value());
        auto& stmt = get<Select>(result->value);
        REQUIRE(stmt.transform.has_value());
    }
}

TEST_CASE("CQL UPDATE", "[cql.cql]") {
    SECTION("basic") {
        auto result = parse("UPDATE tbl SET name = 'new' WHERE id = 1;").statement;
        REQUIRE(result.has_value());
        auto& stmt = get<Update>(result->value);
        REQUIRE(stmt.table.table_name == "tbl");
        REQUIRE(stmt.assignments.length == 1);
    }
    SECTION("whitespace before comma in SET list") {
        auto result = parse("UPDATE tbl SET a = 1 , b = 2 WHERE id = 1;").statement;
        REQUIRE(result.has_value());
        REQUIRE(get<Update>(result->value).assignments.length == 2);
    }
}

TEST_CASE("CQL DELETE", "[cql.cql]") {
    SECTION("basic") {
        auto result = parse("DELETE FROM tbl WHERE id = 1;").statement;
        REQUIRE(result.has_value());
        auto& stmt = get<Delete>(result->value);
        REQUIRE(stmt.table.table_name == "tbl");
    }
    SECTION("whitespace before comma in selection list") {
        auto result = parse("DELETE a , b FROM tbl WHERE id = 1;").statement;
        REQUIRE(result.has_value());
        REQUIRE(get<Delete>(result->value).selections.length == 2);
    }
}

TEST_CASE("CQL whitespace before comma is tolerated", "[cql.cql][cql.parser]") {
    SECTION("collection literal: list") {
        REQUIRE(parse("INSERT INTO tbl (k, l) VALUES (1, [1 , 2 , 3]);").statement.has_value());
    }
    SECTION("collection literal: set") {
        REQUIRE(parse("INSERT INTO tbl (k, s) VALUES (1, {1 , 2 , 3});").statement.has_value());
    }
    SECTION("collection literal: map") {
        REQUIRE(parse("INSERT INTO tbl (k, m) VALUES (1, {'a': 1 , 'b': 2});").statement.has_value());
    }
    SECTION("CREATE TABLE column definitions") {
        REQUIRE(parse("CREATE TABLE t (id int PRIMARY KEY , name text , age int);").statement.has_value());
    }
    SECTION("SELECT projection list") {
        REQUIRE(parse("SELECT a , b , c FROM tbl WHERE k = 1;").statement.has_value());
    }
    SECTION("composite PRIMARY KEY column list") {
        REQUIRE(parse("CREATE TABLE t (a int, b int, c int, PRIMARY KEY ((a , b) , c));").statement.has_value());
    }
}

TEST_CASE("CQL case insensitive keywords", "[cql.cql]") {
    REQUIRE(parse("select * from tbl;").statement.has_value());
    REQUIRE(parse("Select * From tbl;").statement.has_value());
    REQUIRE(parse("CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy'};").statement.has_value());
}

TEST_CASE("Parse USE statement", "[cql.parser]") {
    SECTION("Basic USE") {
        auto result = parse("USE my_keyspace;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<UseKeyspace>(result->value));
        const auto& stmt = get<UseKeyspace>(result->value);
        REQUIRE(stmt.keyspace == "my_keyspace");
    }
}

TEST_CASE("Parse DROP statements", "[cql.parser]") {
    SECTION("DROP KEYSPACE") {
        auto result = parse("DROP KEYSPACE my_keyspace;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<DropKeyspace>(result->value));
        const auto& stmt = get<DropKeyspace>(result->value);
        REQUIRE(stmt.keyspace == "my_keyspace");
        REQUIRE_FALSE(stmt.if_exists);
    }

    SECTION("DROP KEYSPACE IF EXISTS") {
        auto result = parse("DROP KEYSPACE IF EXISTS my_keyspace;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<DropKeyspace>(result->value));
        const auto& stmt = get<DropKeyspace>(result->value);
        REQUIRE(stmt.keyspace == "my_keyspace");
        REQUIRE(stmt.if_exists);
    }

    SECTION("DROP TABLE") {
        auto result = parse("DROP TABLE ks.my_table;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<DropTable>(result->value));
        const auto& stmt = get<DropTable>(result->value);
        REQUIRE(*stmt.table.keyspace_name == "ks");
        REQUIRE(stmt.table.table_name == "my_table");
        REQUIRE_FALSE(stmt.if_exists);
    }

    SECTION("DROP TABLE IF EXISTS") {
        auto result = parse("DROP TABLE IF EXISTS my_table;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<DropTable>(result->value));
        const auto& stmt = get<DropTable>(result->value);
        REQUIRE(!stmt.table.keyspace_name);
        REQUIRE(stmt.table.table_name == "my_table");
        REQUIRE(stmt.if_exists);
    }
}

TEST_CASE("Parse TRUNCATE statement", "[cql.parser]") {
    SECTION("TRUNCATE with keyspace") {
        auto result = parse("TRUNCATE ks.my_table;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<TruncateTable>(result->value));
        const auto& stmt = get<TruncateTable>(result->value);
        REQUIRE(*stmt.table.keyspace_name == "ks");
        REQUIRE(stmt.table.table_name == "my_table");
    }

    SECTION("TRUNCATE TABLE with keyspace") {
        auto result = parse("TRUNCATE TABLE my_table;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<TruncateTable>(result->value));
        const auto& stmt = get<TruncateTable>(result->value);
        REQUIRE(!stmt.table.keyspace_name);
        REQUIRE(stmt.table.table_name == "my_table");
    }
}

TEST_CASE("Parse UPDATE statement", "[cql.parser]") {
    SECTION("Basic UPDATE") {
        auto result = parse("UPDATE ks.users SET name = 'Alice' WHERE id = 1;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Update>(result->value));
        const auto& stmt = get<Update>(result->value);
        REQUIRE(*stmt.table.keyspace_name == "ks");
        REQUIRE(stmt.table.table_name == "users");
        // @todo
    }

    SECTION("UPDATE multiple assignments") {
        auto result = parse("UPDATE ks.users SET name = 'Alice', age = 30 WHERE id = 1;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Update>(result->value));
        [[maybe_unused]] const auto& stmt = get<Update>(result->value);
        // @todo
    }
}

TEST_CASE("Parse DELETE statement", "[cql.parser]") {
    SECTION("DELETE all columns") {
        auto result = parse("DELETE FROM ks.users WHERE id = 1;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Delete>(result->value));
        const auto& stmt = get<Delete>(result->value);
        REQUIRE(*stmt.table.keyspace_name == "ks");
        REQUIRE(stmt.table.table_name == "users");
        // @todo
    }

    SECTION("DELETE specific columns") {
        auto result = parse("DELETE name, age FROM users WHERE id = 1;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Delete>(result->value));
        [[maybe_unused]] const auto& stmt = get<Delete>(result->value);
        // @todo
    }
}

TEST_CASE("Parse SELECT with WHERE and LIMIT", "[cql.parser]") {
    SECTION("SELECT with WHERE") {
        auto result = parse("SELECT * FROM ks.users WHERE id = 1;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Select>(result->value));
        const auto& stmt = get<Select>(result->value);
        REQUIRE(*stmt.from.keyspace_name == "ks");
        REQUIRE(stmt.from.table_name == "users");
        // @todo
    }

    SECTION("SELECT with LIMIT") {
        auto result = parse("SELECT * FROM ks.users LIMIT 10;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Select>(result->value));
        const auto& stmt = get<Select>(result->value);
        REQUIRE(get<S64>(stmt.limit.value) == 10);
    }

    SECTION("SELECT with WHERE and LIMIT") {
        auto result = parse("SELECT * FROM users WHERE active = true LIMIT 5;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Select>(result->value));
        const auto& stmt = get<Select>(result->value);
        REQUIRE(!stmt.from.keyspace_name);
        REQUIRE(stmt.from.table_name == "users");
        REQUIRE(get<S64>(stmt.limit.value) == 5);
        // @todo
    }

    SECTION("SELECT specific columns") {
        auto result = parse("SELECT id, name, age FROM ks.users;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Select>(result->value));
        [[maybe_unused]] const auto& stmt = get<Select>(result->value);
        // @todo
    }

    SECTION("SELECT multiple WHERE conditions") {
        auto result = parse("SELECT * FROM ks.users WHERE id = 1 AND name = 'Alice';").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Select>(result->value));
        [[maybe_unused]] const auto& stmt = get<Select>(result->value);
        // @todo
    }
}

TEST_CASE("Parse INSERT with column names", "[cql.parser]") {
    SECTION("INSERT with column list") {
        auto result = parse("INSERT INTO ks.users (id, name) VALUES (1, 'Alice');").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Insert>(result->value));
        const auto& stmt = get<Insert>(result->value);
        REQUIRE(*stmt.table.keyspace_name == "ks");
        REQUIRE(stmt.table.table_name == "users");
        // @todo
    }

    SECTION("INSERT without column list") {
        auto result = parse("INSERT INTO users VALUES (1, 'Alice', 30);").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Insert>(result->value));
        const auto& stmt = get<Insert>(result->value);
        REQUIRE(!stmt.table.keyspace_name);
        REQUIRE(stmt.table.table_name == "users");
        // @todo
    }

    SECTION("INSERT IF NOT EXISTS") {
        auto result = parse("INSERT INTO ks.users (id) VALUES (1) IF NOT EXISTS;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Insert>(result->value));
        const auto& stmt = get<Insert>(result->value);
        REQUIRE(stmt.if_not_exists);
    }
}

TEST_CASE("Parse SELECT with ORDER BY", "[cql.parser]") {
    SECTION("ORDER BY single column ascending") {
        auto result = parse("SELECT * FROM ks.users ORDER BY created_at ASC;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Select>(result->value));
        [[maybe_unused]] const auto& stmt = get<Select>(result->value);
        // @todo
    }

    SECTION("ORDER BY single column descending") {
        auto result = parse("SELECT * FROM ks.users ORDER BY created_at DESC;").statement;
        REQUIRE(result.has_value());
        const auto& stmt = get<Select>(result->value);
        REQUIRE(stmt.order_by->columns.length == 1);
        REQUIRE(stmt.order_by->columns[0].sort == Sort::DESC);
    }

    SECTION("ORDER BY default ascending") {
        auto result = parse("SELECT * FROM ks.users ORDER BY name;").statement;
        REQUIRE(result.has_value());
        const auto& stmt = get<Select>(result->value);
        REQUIRE(stmt.order_by->columns.length == 1);
        REQUIRE(stmt.order_by->columns[0].sort == Sort::ASC);
        REQUIRE(stmt.order_by->columns[0].column.identifier == "name");
    }

    SECTION("ORDER BY with WHERE and LIMIT") {
        auto result = parse("SELECT * FROM ks.users WHERE id = 1 ORDER BY created_at DESC LIMIT 10;").statement;
        REQUIRE(result.has_value());
        [[maybe_unused]] const auto& stmt = get<Select>(result->value);
        // @todo
    }
}

TEST_CASE("Parse SELECT with ALLOW FILTERING", "[cql.parser]") {
    SECTION("Basic ALLOW FILTERING") {
        auto result = parse("SELECT * FROM ks.users WHERE age = 25 ALLOW FILTERING;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Select>(result->value));
        const auto& stmt = get<Select>(result->value);
        REQUIRE(stmt.allow_filtering == true);
    }

    SECTION("ALLOW FILTERING with ORDER BY and LIMIT") {
        auto result = parse("SELECT * FROM ks.users WHERE age = 25 ORDER BY name LIMIT 100 ALLOW FILTERING;").statement;
        REQUIRE(result.has_value());
        const auto& stmt = get<Select>(result->value);
        REQUIRE(get<S64>(stmt.limit.value) == 100);
        REQUIRE(stmt.allow_filtering == true);
        // @todo
    }
}

TEST_CASE("Parse SELECT with GROUP BY", "[cql.parser]") {
    SECTION("GROUP BY single column") {
        auto result = parse("SELECT user_id FROM ks.events GROUP BY user_id;").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<Select>(result->value));
        [[maybe_unused]] const auto& stmt = get<Select>(result->value);
        // @todo
    }

    SECTION("GROUP BY multiple columns") {
        auto result = parse("SELECT * FROM ks.events GROUP BY year, month, day;").statement;
        REQUIRE(result.has_value());
        [[maybe_unused]] const auto& stmt = get<Select>(result->value);
        // @todo
    }

    SECTION("GROUP BY with WHERE and ORDER BY") {
        auto result = parse("SELECT * FROM ks.events WHERE user_id = 1 GROUP BY event_type ORDER BY created_at DESC;").statement;
        REQUIRE(result.has_value());
        [[maybe_unused]] const auto& stmt = get<Select>(result->value);
        // @todo
    }

    SECTION("GROUP BY with LIMIT and ALLOW FILTERING") {
        auto result = parse("SELECT * FROM ks.events GROUP BY user_id LIMIT 50 ALLOW FILTERING;").statement;
        REQUIRE(result.has_value());
        [[maybe_unused]] const auto& stmt = get<Select>(result->value);
        // @todo
    }
}

TEST_CASE("Parse CREATE KEYSPACE with map literal replication", "[cql.parser]") {
    SECTION("Simple map replication") {
        auto result = parse("CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy'};").statement;
        REQUIRE(result.has_value());
        REQUIRE(type_matches_tag<CreateKeyspace>(result->value));
        const auto& ks = get<CreateKeyspace>(result->value);
        REQUIRE(ks.options.identifier_values.length == 1);
        REQUIRE(ks.options.identifier_values[0].first == "replication");
        REQUIRE(type_matches_tag<MapLiteral>(ks.options.identifier_values[0].second));
        [[maybe_unused]] const auto& map = get<MapLiteral>(ks.options.identifier_values[0].second);
        // @todo
    }

    SECTION("Map with multiple entries") {
        auto result = parse("CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 3};").statement;
        REQUIRE(result.has_value());
        const auto&                  ks  = get<CreateKeyspace>(result->value);
        [[maybe_unused]] const auto& map = get<MapLiteral>(ks.options.identifier_values[0].second);
        // @todo
    }

    SECTION("NetworkTopologyStrategy with datacenter configs") {
        auto result = parse("CREATE KEYSPACE ks WITH replication = {'class': 'NetworkTopologyStrategy', 'dc1': 3, 'dc2': 2};").statement;
        REQUIRE(result.has_value());
        const auto&                  ks  = get<CreateKeyspace>(result->value);
        [[maybe_unused]] const auto& map = get<MapLiteral>(ks.options.identifier_values[0].second);
        // @todo
    }

    SECTION("Mix of map and scalar options") {
        auto result = parse("CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy'} AND durable_writes = 'true';").statement;
        REQUIRE(result.has_value());
        const auto& ks = get<CreateKeyspace>(result->value);
        REQUIRE(ks.options.identifier_values.length == 2);
        REQUIRE(type_matches_tag<MapLiteral>(ks.options.identifier_values[0].second));
        // @note quoted option values are stored as Literal{AutoString8}
        REQUIRE(type_matches_tag<Literal>(ks.options.identifier_values[1].second));
        REQUIRE(get<AutoString8>(get<Literal>(ks.options.identifier_values[1].second).value) == "true");
    }
}

TEST_CASE("CQL parse error reporting", "[cql.parser]") {
    SECTION("Invalid syntax returns empty with Catch2 reporter") {
        auto result = parse("INVALID STATEMENT;").statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Valid query succeeds with Catch2 reporter") {
        auto result = parse("SELECT * FROM ks.tbl;").statement;
        REQUIRE(result.has_value());
    }

    SECTION("Empty query returns empty with Catch2 reporter") {
        auto result = parse("").statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Unclosed string returns empty with Catch2 reporter") {
        auto result = parse("INSERT INTO ks.tbl VALUES ('unclosed);").statement;
        REQUIRE_FALSE(result.has_value());
    }

    SECTION("Invalid syntax returns empty with bool reporter") {
        auto result = parse("CREATE TABLE;").statement;
        REQUIRE_FALSE(result.has_value());
    }
}

TEST_CASE("CQL quoted identifiers", "[cql.cql]") {
    auto result = parse("SELECT * FROM \"MyTable\";").statement;
    REQUIRE(result.has_value());
    auto& stmt = get<Select>(result->value);
    REQUIRE(stmt.from.table_name == "MyTable");
}

TEST_CASE("CQL string escape", "[cql.cql]") {
    auto result = parse("INSERT INTO tbl (id, name) VALUES (1, 'it''s');").statement;
    REQUIRE(result.has_value());
    auto& stmt    = get<Insert>(result->value);
    auto& nv      = get<Insert::NamesValues>(stmt.insert_clause);
    auto& str_val = get<AutoString8>(get<Literal>(nv.values[1].value).value);
    REQUIRE(str_val == "it's");
}

TEST_CASE("Conformance: CREATE INDEX", "[cql.conformance.parser]") {
    SECTION("anonymous index on column") {
        auto r = parse("CREATE INDEX ON ks.tbl(categories);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateIndex>(r->value);
        REQUIRE(!s.custom);
        REQUIRE(!s.if_not_exists);
        REQUIRE(!s.index_name);
        REQUIRE(s.table.table_name == "tbl");
    }
    SECTION("named index on column") {
        auto r = parse("CREATE INDEX v_idx_1 ON ks.tbl(v);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateIndex>(r->value);
        REQUIRE(!s.custom);
        REQUIRE(s.index_name.has_value());
        REQUIRE(*s.index_name == "v_idx_1");
        REQUIRE(s.table.table_name == "tbl");
    }
    SECTION("custom index") {
        auto r = parse("CREATE CUSTOM INDEX ON ks.tbl(col);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateIndex>(r->value);
        REQUIRE(s.custom);
    }
    SECTION("if not exists") {
        auto r = parse("CREATE INDEX IF NOT EXISTS ON ks.tbl(col);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateIndex>(r->value);
        REQUIRE(s.if_not_exists);
        REQUIRE(!s.index_name);
    }
    SECTION("named index if not exists") {
        auto r = parse("CREATE INDEX IF NOT EXISTS idx_name ON ks.tbl(col);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateIndex>(r->value);
        REQUIRE(s.if_not_exists);
        REQUIRE(s.index_name.has_value());
        REQUIRE(*s.index_name == "idx_name");
    }
    SECTION("function column specifier keys()") {
        auto r = parse("CREATE INDEX ON ks.tbl(keys(categories));").statement;
        REQUIRE(r.has_value());
        REQUIRE(type_matches_tag<CreateIndex>(r->value));
    }
    SECTION("unqualified table name") {
        auto r = parse("CREATE INDEX ON tbl(col);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateIndex>(r->value);
        REQUIRE(!s.table.keyspace_name);
        REQUIRE(s.table.table_name == "tbl");
    }
}

TEST_CASE("Conformance: CREATE TYPE", "[cql.conformance.parser]") {
    SECTION("single field") {
        auto r = parse("CREATE TYPE ks.my_type(v1 int);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateType>(r->value);
        REQUIRE(s.name.table_name == "my_type");
        REQUIRE(*s.name.keyspace_name == "ks");
        REQUIRE(!s.if_not_exists);
        REQUIRE(s.fields.length == 1);
        REQUIRE(s.fields[0].name.identifier == "v1");
        REQUIRE(s.fields[0].type == type::ast::create_basic(type::Basic::int_));
    }
    SECTION("multiple fields") {
        auto r = parse("CREATE TYPE ks.address(street text, city text, zip int);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateType>(r->value);
        REQUIRE(s.fields.length == 3);
        REQUIRE(s.fields[0].name.identifier == "street");
        REQUIRE(s.fields[1].name.identifier == "city");
        REQUIRE(s.fields[2].name.identifier == "zip");
    }
    SECTION("if not exists") {
        auto r = parse("CREATE TYPE IF NOT EXISTS ks.my_type(a int, b text);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateType>(r->value);
        REQUIRE(s.if_not_exists);
        REQUIRE(s.fields.length == 2);
    }
    SECTION("alter_test shape single int field") {
        auto r = parse("CREATE TYPE ks.t1(v1 int);").statement;
        REQUIRE(r.has_value());
        REQUIRE(type_matches_tag<CreateType>(r->value));
    }
    SECTION("DROP TYPE IF EXISTS") {
        auto r = parse("DROP TYPE IF EXISTS ks.type_does_not_exist;").statement;
        REQUIRE(r.has_value());
        REQUIRE(type_matches_tag<DropType>(r->value));
    }
}

TEST_CASE("Conformance: ALTER TABLE DROP with USING TIMESTAMP", "[cql.conformance.parser]") {
    SECTION("single column DROP with USING TIMESTAMP") {
        auto r = parse("ALTER TABLE ks.tbl DROP todrop USING TIMESTAMP 20000;").statement;
        REQUIRE(r.has_value());
        auto& s     = get<AlterTable>(r->value);
        auto& instr = get<AlterTable::DropColumnInstruction>(s.alter_table_instruction);
        REQUIRE(instr.columns.length == 1);
        REQUIRE(instr.columns[0].identifier == "todrop");
    }
    SECTION("parenthesized multi-column DROP with USING TIMESTAMP") {
        auto r = parse("ALTER TABLE ks.tbl DROP (todrop1, todrop2) USING TIMESTAMP 20000;").statement;
        REQUIRE(r.has_value());
        auto& s     = get<AlterTable>(r->value);
        auto& instr = get<AlterTable::DropColumnInstruction>(s.alter_table_instruction);
        REQUIRE(instr.columns.length == 2);
        REQUIRE(instr.columns[0].identifier == "todrop1");
        REQUIRE(instr.columns[1].identifier == "todrop2");
    }
    SECTION("DROP without USING TIMESTAMP") {
        auto r = parse("ALTER TABLE ks.tbl DROP myCollection;").statement;
        REQUIRE(r.has_value());
        auto& s     = get<AlterTable>(r->value);
        auto& instr = get<AlterTable::DropColumnInstruction>(s.alter_table_instruction);
        REQUIRE(instr.columns.length == 1);
    }
    SECTION("multiple columns DROP without parens") {
        auto r = parse("ALTER TABLE ks.tbl DROP col1, col2;").statement;
        REQUIRE(r.has_value());
        auto& s     = get<AlterTable>(r->value);
        auto& instr = get<AlterTable::DropColumnInstruction>(s.alter_table_instruction);
        REQUIRE(instr.columns.length == 2);
    }
    SECTION("ALTER TABLE ADD with list<text>") {
        auto r = parse("ALTER TABLE ks.tbl ADD myCollection list<text>;").statement;
        REQUIRE(r.has_value());
        auto& s = get<AlterTable>(r->value);
        REQUIRE(type_matches_tag<AlterTable::AddColumnInstruction>(s.alter_table_instruction));
        auto& instr = get<AlterTable::AddColumnInstruction>(s.alter_table_instruction);
        REQUIRE(instr.column_definitions.length == 1);
    }
    SECTION("ALTER TABLE ADD with map<text, text>") {
        auto r = parse("ALTER TABLE ks.tbl ADD myCollection map<text, text>;").statement;
        REQUIRE(r.has_value());
        REQUIRE(type_matches_tag<AlterTable::AddColumnInstruction>(get<AlterTable>(r->value).alter_table_instruction));
    }
}

TEST_CASE("Conformance: collection literals in INSERT VALUES", "[cql.conformance.parser]") {
    SECTION("list literal in VALUES") {
        auto r = parse("INSERT INTO tbl (k, l, c) VALUES (3, [0, 1, 2], 4);").statement;
        REQUIRE(r.has_value());
        auto& s  = get<Insert>(r->value);
        auto& nv = get<Insert::NamesValues>(s.insert_clause);
        REQUIRE(nv.values.length == 3);
        REQUIRE(type_matches_tag<ListOrVectorLiteral>(nv.values[1].value));
    }
    SECTION("list, map and set literals in VALUES") {
        auto r = parse("INSERT INTO tbl (a, b, c, d, e, f) VALUES (1, 1, 1, [1, 2], {1: 2}, {1, 2});").statement;
        REQUIRE(r.has_value());
        auto& s  = get<Insert>(r->value);
        auto& nv = get<Insert::NamesValues>(s.insert_clause);
        REQUIRE(nv.values.length == 6);
        REQUIRE(type_matches_tag<ListOrVectorLiteral>(nv.values[3].value));
        REQUIRE(type_matches_tag<MapLiteral>(nv.values[4].value));
        REQUIRE(type_matches_tag<SetLiteral>(nv.values[5].value));
    }
    SECTION("set literal with single element") {
        auto r = parse("INSERT INTO tbl (k, s) VALUES (1, {1});").statement;
        REQUIRE(r.has_value());
        auto& s  = get<Insert>(r->value);
        auto& nv = get<Insert::NamesValues>(s.insert_clause);
        REQUIRE(nv.values.length == 2);
        REQUIRE(type_matches_tag<SetLiteral>(nv.values[1].value));
    }
    SECTION("list with function call element") {
        auto r = parse("INSERT INTO tbl (k, v) VALUES (0, [now()]);").statement;
        REQUIRE(r.has_value());
        auto& s  = get<Insert>(r->value);
        auto& nv = get<Insert::NamesValues>(s.insert_clause);
        REQUIRE(type_matches_tag<ListOrVectorLiteral>(nv.values[1].value));
    }
    SECTION("list literal in positional VALUES") {
        auto r = parse("INSERT INTO tbl VALUES (1, [1, 2, 3]);").statement;
        REQUIRE(r.has_value());
        auto& s  = get<Insert>(r->value);
        auto& nv = get<Insert::NamesValues>(s.insert_clause);
        REQUIRE(nv.values.length == 2);
        REQUIRE(type_matches_tag<ListOrVectorLiteral>(nv.values[1].value));
    }
}

TEST_CASE("Conformance: USING TTL AND TIMESTAMP combined", "[cql.conformance.parser]") {
    SECTION("INSERT USING TTL then TIMESTAMP literal") {
        auto r = parse("INSERT INTO ks.tbl (id, name) VALUES (1, 'a') USING TTL 1000 AND TIMESTAMP 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Insert>(r->value);
        REQUIRE(s.using_parameters.length == 2);
        bool has_ttl = false, has_ts = false;
        for (U64 i = 0; i < s.using_parameters.length; ++i) {
            if (s.using_parameters[i].kind == UpdateParameter::Kind::TTL) {
                has_ttl = true;
            }
            if (s.using_parameters[i].kind == UpdateParameter::Kind::TIMESTAMP) {
                has_ts = true;
            }
        }
        REQUIRE(has_ttl);
        REQUIRE(has_ts);
    }
    SECTION("INSERT USING TIMESTAMP then TTL bind markers") {
        auto r = parse("INSERT INTO ks.tbl (k, c, i) VALUES (?, ?, ?) USING TIMESTAMP ? AND TTL ?;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Insert>(r->value);
        REQUIRE(s.using_parameters.length == 2);
    }
    SECTION("UPDATE USING TIMESTAMP then TTL bind markers") {
        auto r = parse("UPDATE ks.tbl USING TIMESTAMP ? AND TTL ? SET i = 1 WHERE k = 1;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(s.using_parameters.length == 2);
    }
    SECTION("INSERT USING TTL only") {
        auto r = parse("INSERT INTO ks.tbl (k, v) VALUES (1, 1) USING TTL 300;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Insert>(r->value);
        REQUIRE(s.using_parameters.length == 1);
        REQUIRE(s.using_parameters[0].kind == UpdateParameter::Kind::TTL);
    }
    SECTION("INSERT USING TIMESTAMP only") {
        auto r = parse("INSERT INTO ks.tbl (k, v) VALUES (1, 1) USING TIMESTAMP 12345;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Insert>(r->value);
        REQUIRE(s.using_parameters.length == 1);
        REQUIRE(s.using_parameters[0].kind == UpdateParameter::Kind::TIMESTAMP);
    }
}

TEST_CASE("Conformance: SELECT with distinct/json as column names", "[cql.conformance.parser]") {
    SECTION("both distinct and json as column names") {
        auto r = parse("SELECT distinct, json FROM tbl;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(!s.transform.has_value());
        REQUIRE(s.select.clauses.length == 2);
    }
    // "SELECT distinct distinct" = SELECT DISTINCT <col named distinct>; first keyword is the transform.
    SECTION("SELECT DISTINCT with column named distinct") {
        auto r = parse("SELECT distinct distinct FROM tbl;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.transform.has_value());
        REQUIRE(*s.transform == Select::Transform::UNIQUE);
        REQUIRE(s.select.clauses.length == 1);
    }
    SECTION("SELECT JSON transform still works") {
        auto r = parse("SELECT JSON * FROM tbl;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.transform.has_value());
        REQUIRE(*s.transform == Select::Transform::JSON);
    }
    SECTION("SELECT DISTINCT transform still works") {
        auto r = parse("SELECT DISTINCT * FROM tbl;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.transform.has_value());
        REQUIRE(*s.transform == Select::Transform::UNIQUE);
    }
}

TEST_CASE("Conformance: tuple<> type in CREATE TABLE", "[cql.conformance.parser]") {
    SECTION("two-element tuple column") {
        auto r = parse("CREATE TABLE ks.tbl (pk int PRIMARY KEY, t tuple<int, duration>);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.column_definitions.length == 2);
        auto& col = s.column_definitions[1];
        REQUIRE(col.name.identifier == "t");
        REQUIRE(type_matches_tag<type::ast::TupleAst>(col.type.value));
        auto& tup = get<type::ast::TupleAst>(col.type.value);
        REQUIRE(tup.elements.length == 2);
        REQUIRE(tup.frozen == false);
        REQUIRE(type_matches_tag<type::Basic>(tup.elements[0].value));
        REQUIRE(get<type::Basic>(tup.elements[0].value) == type::Basic::int_);
        REQUIRE(type_matches_tag<type::Basic>(tup.elements[1].value));
        REQUIRE(get<type::Basic>(tup.elements[1].value) == type::Basic::duration);
    }
    SECTION("frozen tuple as PRIMARY KEY column") {
        auto r = parse("CREATE TABLE ks.tbl (t frozen<tuple<int, duration>> PRIMARY KEY, v int);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.column_definitions.length == 2);
        auto& col = s.column_definitions[0];
        REQUIRE(col.name.identifier == "t");
        REQUIRE(type_matches_tag<type::ast::TupleAst>(col.type.value));
        auto& tup = get<type::ast::TupleAst>(col.type.value);
        REQUIRE(tup.elements.length == 2);
        REQUIRE(tup.frozen == true);
    }
    SECTION("single-element tuple") {
        auto r = parse("CREATE TABLE ks.tbl (pk int PRIMARY KEY, t tuple<text>);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<CreateTable>(r->value);
        auto& col = s.column_definitions[1];
        REQUIRE(type_matches_tag<type::ast::TupleAst>(col.type.value));
        REQUIRE(get<type::ast::TupleAst>(col.type.value).elements.length == 1);
    }
    SECTION("three-element tuple") {
        auto r = parse("CREATE TABLE ks.tbl (pk int PRIMARY KEY, t tuple<int, text, boolean>);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<CreateTable>(r->value);
        auto& col = s.column_definitions[1];
        REQUIRE(type_matches_tag<type::ast::TupleAst>(col.type.value));
        REQUIRE(get<type::ast::TupleAst>(col.type.value).elements.length == 3);
    }
    SECTION("tuple with collection element") {
        auto r = parse("CREATE TABLE ks.tbl (pk int PRIMARY KEY, t tuple<int, list<text>>);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<CreateTable>(r->value);
        auto& col = s.column_definitions[1];
        REQUIRE(type_matches_tag<type::ast::TupleAst>(col.type.value));
        auto& tup = get<type::ast::TupleAst>(col.type.value);
        REQUIRE(tup.elements.length == 2);
        REQUIRE(type_matches_tag<type::ast::ListAst>(tup.elements[1].value));
    }
    SECTION("CREATE TYPE with tuple field") {
        auto r = parse("CREATE TYPE ks.my_type (a tuple<int, text>);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateType>(r->value);
        REQUIRE(s.fields.length == 1);
        REQUIRE(type_matches_tag<type::ast::TupleAst>(s.fields[0].type.value));
        REQUIRE(get<type::ast::TupleAst>(s.fields[0].type.value).elements.length == 2);
    }
    SECTION("frozen<map<text, list<tuple<int, duration>>>> nested type") {
        auto r = parse("CREATE TABLE ks.tbl (pk int, m frozen<map<text, list<tuple<int, duration>>>>, v int, PRIMARY KEY (pk, m));").statement;
        REQUIRE(r.has_value());
        auto& s   = get<CreateTable>(r->value);
        auto& col = s.column_definitions[1];
        REQUIRE(type_matches_tag<type::ast::MapAst>(col.type.value));
        auto& m = get<type::ast::MapAst>(col.type.value);
        REQUIRE(m.frozen == true);
        REQUIRE(type_matches_tag<type::Basic>(m.key.value));
        REQUIRE(get<type::Basic>(m.key.value) == type::Basic::text);
        REQUIRE(type_matches_tag<type::ast::ListAst>(m.value.value));
        auto& l = get<type::ast::ListAst>(m.value.value);
        REQUIRE(type_matches_tag<type::ast::TupleAst>(l.element.value));
        REQUIRE(get<type::ast::TupleAst>(l.element.value).elements.length == 2);
    }
    SECTION("frozen<set<tuple<int, text, double>>> nested type") {
        auto r = parse("CREATE TABLE ks.tbl (k int PRIMARY KEY, s frozen<set<tuple<int, text, double>>>);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<CreateTable>(r->value);
        auto& col = s.column_definitions[1];
        REQUIRE(type_matches_tag<type::ast::SetAst>(col.type.value));
        auto& st = get<type::ast::SetAst>(col.type.value);
        REQUIRE(st.frozen == true);
        REQUIRE(type_matches_tag<type::ast::TupleAst>(st.key.value));
        REQUIRE(get<type::ast::TupleAst>(st.key.value).elements.length == 3);
    }
    SECTION("map<text, frozen<map<text, set<int>>>> nested type") {
        auto r = parse("CREATE TABLE ks.tbl (k int PRIMARY KEY, m map<text, frozen<map<text, set<int>>>>);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<CreateTable>(r->value);
        auto& col = s.column_definitions[1];
        REQUIRE(type_matches_tag<type::ast::MapAst>(col.type.value));
        auto& outer = get<type::ast::MapAst>(col.type.value);
        REQUIRE(type_matches_tag<type::Basic>(outer.key.value));
        REQUIRE(type_matches_tag<type::ast::MapAst>(outer.value.value));
        REQUIRE(get<type::ast::MapAst>(outer.value.value).frozen == true);
    }
}

TEST_CASE("USE with bind marker rejected", "[cql.cql]") {
    const String8 expected = "Bind variables cannot be used for keyspace names";
    SECTION("USE with positional bind marker") {
        auto pr = parse("USE ?");
        REQUIRE_FALSE(pr.statement.has_value());
        REQUIRE(contains(String8(pr.err), expected));
    }
    SECTION("USE with named bind marker") {
        auto pr = parse("USE :name");
        REQUIRE_FALSE(pr.statement.has_value());
        REQUIRE(contains(String8(pr.err), expected));
    }
    SECTION("USE case-insensitive") {
        auto pr = parse("use ?");
        REQUIRE_FALSE(pr.statement.has_value());
        REQUIRE(contains(String8(pr.err), expected));
    }
    SECTION("valid USE parses") {
        auto pr = parse("USE my_keyspace");
        REQUIRE(pr.statement.has_value());
    }
    SECTION("non-USE bind marker parses") {
        auto pr = parse("SELECT * FROM t WHERE k = ?");
        REQUIRE(pr.statement.has_value());
    }
}

TEST_CASE("CREATE TABLE trailing comma", "[cql.cql]") {
    SECTION("trailing comma after last column") {
        auto r = parse("CREATE TABLE ks.t (k int PRIMARY KEY, v int,);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.column_definitions.length == 2);
    }
    SECTION("trailing comma after standalone PRIMARY KEY clause") {
        auto r = parse("CREATE TABLE ks.t (k int, c int, PRIMARY KEY (k),);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.column_definitions.length == 2);
        REQUIRE(s.primary_key.has_value());
    }
}

TEST_CASE("ALTER TYPE", "[cql.cql]") {
    SECTION("ADD field") {
        auto r = parse("ALTER TYPE ks.mytype ADD v2 int;").statement;
        REQUIRE(r.has_value());
        REQUIRE(type_matches_tag<AlterType>(r->value));
        auto& s = get<AlterType>(r->value);
        REQUIRE(type_matches_tag<AlterType::AddFieldInstruction>(s.instruction));
        REQUIRE(get<AlterType::AddFieldInstruction>(s.instruction).fields.length == 1);
    }
    SECTION("RENAME field") {
        auto r = parse("ALTER TYPE ks.mytype RENAME v1 TO v1_renamed;").statement;
        REQUIRE(r.has_value());
        REQUIRE(type_matches_tag<AlterType>(r->value));
        auto& s = get<AlterType>(r->value);
        REQUIRE(type_matches_tag<AlterType::RenameFieldInstruction>(s.instruction));
    }
}

TEST_CASE("composite partition key parsing", "[cql.parser]") {
    SECTION("compound partition key with single clustering column") {
        auto r = parse("CREATE TABLE ks.t (a int, b text, c int, PRIMARY KEY ((a, b), c));").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.primary_key.has_value());
        REQUIRE(type_matches_tag<DynamicArray<ColumnName>>(s.primary_key->partition_key.column_or_columns));
        auto& pk_cols = get<DynamicArray<ColumnName>>(s.primary_key->partition_key.column_or_columns);
        REQUIRE(pk_cols.length == 2);
        REQUIRE(pk_cols[0].identifier == "a");
        REQUIRE(pk_cols[1].identifier == "b");
        REQUIRE(s.primary_key->clustering_columns.length == 1);
        REQUIRE(s.primary_key->clustering_columns[0].identifier == "c");
    }
    SECTION("compound partition key only (no clustering)") {
        auto r = parse("CREATE TABLE ks.t (a int, b int, PRIMARY KEY ((a, b)));").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.primary_key.has_value());
        REQUIRE(type_matches_tag<DynamicArray<ColumnName>>(s.primary_key->partition_key.column_or_columns));
        auto& pk_cols = get<DynamicArray<ColumnName>>(s.primary_key->partition_key.column_or_columns);
        REQUIRE(pk_cols.length == 2);
        REQUIRE(s.primary_key->clustering_columns.length == 0);
    }
    SECTION("three-column compound partition key") {
        auto r = parse("CREATE TABLE ks.t (a int, b int, c int, PRIMARY KEY ((a, b, c)));").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.primary_key.has_value());
        auto& pk_cols = get<DynamicArray<ColumnName>>(s.primary_key->partition_key.column_or_columns);
        REQUIRE(pk_cols.length == 3);
    }
    SECTION("single partition key (non-compound) is still a ColumnName not array") {
        auto r = parse("CREATE TABLE ks.t (k int, PRIMARY KEY (k));").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.primary_key.has_value());
        REQUIRE(type_matches_tag<ColumnName>(s.primary_key->partition_key.column_or_columns));
    }
}

TEST_CASE("frozen collection type parsing", "[cql.parser]") {
    SECTION("FROZEN<LIST<INT>>") {
        auto r = parse("CREATE TABLE ks.t (k int PRIMARY KEY, v frozen<list<int>>);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.column_definitions.length == 2);
        auto& col = s.column_definitions[1];
        REQUIRE(type_matches_tag<type::ast::ListAst>(col.type.value));
        REQUIRE(get<type::ast::ListAst>(col.type.value).frozen == true);
        REQUIRE(type_matches_tag<type::Basic>(get<type::ast::ListAst>(col.type.value).element.value));
        REQUIRE(get<type::Basic>(get<type::ast::ListAst>(col.type.value).element.value) == type::Basic::int_);
    }
    SECTION("FROZEN<SET<TEXT>>") {
        auto r = parse("CREATE TABLE ks.t (k int PRIMARY KEY, v frozen<set<text>>);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<CreateTable>(r->value);
        auto& col = s.column_definitions[1];
        REQUIRE(type_matches_tag<type::ast::SetAst>(col.type.value));
        REQUIRE(get<type::ast::SetAst>(col.type.value).frozen == true);
    }
    SECTION("FROZEN<MAP<TEXT, INT>>") {
        auto r = parse("CREATE TABLE ks.t (k int PRIMARY KEY, v frozen<map<text, int>>);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<CreateTable>(r->value);
        auto& col = s.column_definitions[1];
        REQUIRE(type_matches_tag<type::ast::MapAst>(col.type.value));
        REQUIRE(get<type::ast::MapAst>(col.type.value).frozen == true);
    }
    SECTION("non-frozen list parses with frozen=false") {
        auto r = parse("CREATE TABLE ks.t (k int PRIMARY KEY, v list<int>);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<CreateTable>(r->value);
        auto& col = s.column_definitions[1];
        REQUIRE(type_matches_tag<type::ast::ListAst>(col.type.value));
        REQUIRE(get<type::ast::ListAst>(col.type.value).frozen == false);
    }
}

TEST_CASE("CREATE TABLE WITH options parsing", "[cql.parser]") {
    SECTION("unknown option key is parsed without error") {
        auto r = parse("CREATE TABLE ks.t (k int PRIMARY KEY) WITH some_future_option = 'value';").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.options.value.length == 1);
    }
    SECTION("default_time_to_live option is parsed") {
        auto r = parse("CREATE TABLE ks.t (k int PRIMARY KEY) WITH default_time_to_live = 3600;").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.options.value.length == 1);
    }
    SECTION("multiple mixed options are all parsed") {
        auto r = parse(
                     "CREATE TABLE ks.t (k int PRIMARY KEY) "
                     "WITH compaction = {'class': 'SizeTieredCompactionStrategy'} "
                     "AND compression = {'sstable_compression': 'LZ4Compressor'} "
                     "AND gc_grace_seconds = 864000;"
        )
                     .statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.options.value.length == 3);
    }
}

TEST_CASE("Conformance: CREATE TABLE static columns", "[cql.conformance.parser]") {
    SECTION("single static column") {
        auto r = parse("CREATE TABLE ks.t (pk int, ck int, v int, s text static, PRIMARY KEY (pk, ck));").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.column_definitions.length == 4);
        REQUIRE(s.column_definitions[3]._static == true);
        REQUIRE(s.column_definitions[0]._static == false);
        REQUIRE(s.column_definitions[2]._static == false);
    }
    SECTION("multiple static columns") {
        auto r = parse("CREATE TABLE ks.t (pk int, ck int, v int, s1 text static, s2 int static, PRIMARY KEY (pk, ck));").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.column_definitions.length == 5);
        REQUIRE(s.column_definitions[3]._static == true);
        REQUIRE(s.column_definitions[4]._static == true);
    }
    SECTION("partition key only table has no static columns") {
        auto r = parse("CREATE TABLE ks.t (k int PRIMARY KEY, v int);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        for (U64 i = 0; i < s.column_definitions.length; ++i) {
            REQUIRE(s.column_definitions[i]._static == false);
        }
    }
}

TEST_CASE("Conformance: CREATE TABLE CLUSTERING ORDER BY", "[cql.conformance.parser]") {
    SECTION("single clustering column DESC") {
        auto r = parse("CREATE TABLE ks.t (p text, c text, v text, PRIMARY KEY (p, c)) WITH CLUSTERING ORDER BY (c DESC);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.options.value.length == 1);
        REQUIRE(type_matches_tag<CreateTable::ClusteringOrder>(s.options.value[0]));
        auto& co = get<CreateTable::ClusteringOrder>(s.options.value[0]);
        REQUIRE(co.column_orders.length == 1);
        REQUIRE(co.column_orders[0].column.identifier == "c");
        REQUIRE(co.column_orders[0].sort == Sort::DESC);
    }
    SECTION("multiple clustering columns ASC and DESC") {
        auto r = parse("CREATE TABLE ks.t (k int, c1 int, c2 int, PRIMARY KEY (k, c1, c2)) WITH CLUSTERING ORDER BY (c1 ASC, c2 DESC);").statement;
        REQUIRE(r.has_value());
        auto& s     = get<CreateTable>(r->value);
        bool  found = false;
        for (U64 i = 0; i < s.options.value.length; ++i) {
            if (type_matches_tag<CreateTable::ClusteringOrder>(s.options.value[i])) {
                auto& co = get<CreateTable::ClusteringOrder>(s.options.value[i]);
                REQUIRE(co.column_orders.length == 2);
                REQUIRE(co.column_orders[0].column.identifier == "c1");
                REQUIRE(co.column_orders[0].sort == Sort::ASC);
                REQUIRE(co.column_orders[1].sort == Sort::DESC);
                found = true;
            }
        }
        REQUIRE(found);
    }
    SECTION("CLUSTERING ORDER BY combined with AND options") {
        auto r = parse("CREATE TABLE ks.t (k int, c text, PRIMARY KEY (k, c)) WITH CLUSTERING ORDER BY (c DESC) AND default_time_to_live = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.options.value.length == 2);
    }
    SECTION("CLUSTERING ORDER BY with static column and composite PK") {
        auto r = parse("CREATE TABLE ks.t (partitionKey int, clustering_1 int, clustering_2 int, value int, staticValue text static, PRIMARY KEY (partitionKey, clustering_1, clustering_2)) WITH CLUSTERING ORDER BY (clustering_1 DESC, clustering_2 ASC);").statement;
        REQUIRE(r.has_value());
        auto& s = get<CreateTable>(r->value);
        REQUIRE(s.column_definitions.length == 5);
        REQUIRE(s.column_definitions[4]._static == true);
        REQUIRE(s.options.value.length == 1);
        REQUIRE(type_matches_tag<CreateTable::ClusteringOrder>(s.options.value[0]));
    }
}

TEST_CASE("Conformance: SELECT COUNT and aggregate functions", "[cql.conformance.parser]") {
    SECTION("COUNT(*)") {
        auto r = parse("SELECT COUNT(*) FROM ks.t;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.select.clauses.length == 1);
        REQUIRE(type_matches_tag<Select::Count>(s.select.clauses[0].column.value));
    }
    SECTION("COUNT(*) with WHERE") {
        auto r = parse("SELECT COUNT(*) FROM ks.t WHERE k = 'ev1';").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(type_matches_tag<Select::Count>(s.select.clauses[0].column.value));
        REQUIRE(s.where.has_value());
    }
    SECTION("COUNT(1) is a call of count with a constant") {
        auto r = parse("SELECT COUNT(1) FROM ks.t WHERE k IN ('ev1', 'ev2') AND time = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(type_matches_tag<Select::Function>(s.select.clauses[0].column.value));
        const auto& fn = get<Select::Function>(s.select.clauses[0].column.value);
        REQUIRE(fn.arguments.length == 1);
        REQUIRE(type_matches_tag<Term>(fn.arguments[0].value));
        REQUIRE(s.where.has_value());
    }
    SECTION("count of a column") {
        auto r = parse("SELECT count(v), max(v) FROM ks.t;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(type_matches_tag<Select::Function>(s.select.clauses[0].column.value));
        REQUIRE(type_matches_tag<Select::Function>(s.select.clauses[1].column.value));
    }
    SECTION("field and element selectors") {
        auto r = parse("SELECT u.x, m['a'], s[1..3], m[..'b'] FROM ks.t;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.select.clauses.length == 4);
        REQUIRE(type_matches_tag<Select::Field>(s.select.clauses[0].column.value));
        REQUIRE(get<Select::Field>(s.select.clauses[0].column.value).field == String8("x"));
        const auto& element = get<Select::Element>(s.select.clauses[1].column.value);
        REQUIRE((element.from.has_value() && !element.to.has_value() && !element.slice));
        const auto& slice = get<Select::Element>(s.select.clauses[2].column.value);
        REQUIRE((slice.from.has_value() && slice.to.has_value() && slice.slice));
        const auto& upper = get<Select::Element>(s.select.clauses[3].column.value);
        REQUIRE((!upper.from.has_value() && upper.to.has_value() && upper.slice));
    }
}

TEST_CASE("Conformance: SELECT function calls in clause", "[cql.conformance.parser]") {
    SECTION("writetime() in SELECT") {
        auto r = parse("SELECT writetime(v) FROM ks.t WHERE k = 1;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.select.clauses.length == 1);
        REQUIRE(type_matches_tag<Select::Function>(s.select.clauses[0].column.value));
        auto& fn = get<Select::Function>(s.select.clauses[0].column.value);
        REQUIRE(fn.function_name == "writetime");
        REQUIRE(fn.arguments.length == 1);
    }
    SECTION("ttl() in SELECT") {
        auto r = parse("SELECT ttl(c) FROM ks.t;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(type_matches_tag<Select::Function>(s.select.clauses[0].column.value));
        auto& fn = get<Select::Function>(s.select.clauses[0].column.value);
        REQUIRE(fn.function_name == "ttl");
    }
    SECTION("multiple function calls alongside column names") {
        auto r = parse("SELECT k, c, writetime(c), ttl(c) FROM ks.t;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.select.clauses.length == 4);
    }
    SECTION("column alias with AS") {
        auto r = parse("SELECT v AS value FROM ks.t;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.select.clauses.length == 1);
        REQUIRE(s.select.clauses[0].as.has_value());
        REQUIRE(*s.select.clauses[0].as == "value");
    }
    SECTION("function call with alias") {
        auto r = parse("SELECT COUNT(*) AS cnt FROM ks.t;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.select.clauses[0].as.has_value());
        REQUIRE(*s.select.clauses[0].as == "cnt");
    }
    SECTION("type conversion function toTimestamp()") {
        auto r = parse("SELECT k, toTimestamp(now()) FROM ks.t;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.select.clauses.length == 2);
    }
}

TEST_CASE("Conformance: SELECT WHERE operators", "[cql.conformance.parser]") {
    SECTION("IN clause on partition key") {
        auto r = parse("SELECT * FROM ks.t WHERE k IN (1, 2, 3);").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.where.has_value());
        REQUIRE(s.where->relations.length == 1);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where->relations[0].value);
        REQUIRE(rel.operator_ == Operator::in);
        REQUIRE(rel.column.identifier == "k");
    }
    SECTION("IN clause on clustering key") {
        auto r = parse("SELECT * FROM ks.t WHERE pk = 0 AND ck IN (1, 2, 3);").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.where->relations.length == 2);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where->relations[1].value);
        REQUIRE(rel.operator_ == Operator::in);
    }
    SECTION("range >= on clustering key") {
        auto r = parse("SELECT * FROM ks.t WHERE k = 1 AND c >= 5;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.where->relations.length == 2);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where->relations[1].value);
        REQUIRE(rel.operator_ == Operator::ge);
    }
    SECTION("range < on clustering key") {
        auto r = parse("SELECT * FROM ks.t WHERE k = 1 AND c < 10;").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Select>(r->value);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where->relations[1].value);
        REQUIRE(rel.operator_ == Operator::lt);
    }
    SECTION("range > on clustering key") {
        auto r = parse("SELECT * FROM ks.t WHERE k = 1 AND c > 0;").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Select>(r->value);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where->relations[1].value);
        REQUIRE(rel.operator_ == Operator::gt);
    }
    SECTION("range <= on clustering key") {
        auto r = parse("SELECT * FROM ks.t WHERE k = 1 AND c <= 10;").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Select>(r->value);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where->relations[1].value);
        REQUIRE(rel.operator_ == Operator::le);
    }
    SECTION("CONTAINS on collection column") {
        auto r = parse("SELECT * FROM ks.t WHERE categories CONTAINS 'foo' ALLOW FILTERING;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.where.has_value());
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where->relations[0].value);
        REQUIRE(rel.operator_ == Operator::contains);
        REQUIRE(rel.column.identifier == "categories");
    }
    SECTION("CONTAINS KEY on map column") {
        auto r = parse("SELECT * FROM ks.t WHERE m CONTAINS KEY 'k1' ALLOW FILTERING;").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Select>(r->value);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where->relations[0].value);
        REQUIRE(rel.operator_ == Operator::contains_key);
    }
    SECTION("token() relation") {
        auto r = parse("SELECT k FROM ks.t WHERE token(k) >= ?;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.where.has_value());
        REQUIRE(s.where->relations.length == 1);
        REQUIRE(type_matches_tag<WhereClause::TokenRelation>(s.where->relations[0].value));
        auto& tok = get<WhereClause::TokenRelation>(s.where->relations[0].value);
        REQUIRE(tok.columns.length == 1);
        REQUIRE(tok.columns[0].identifier == "k");
        REQUIRE(tok.operator_ == Operator::ge);
    }
    SECTION("IS NOT NULL and LIKE relations") {
        auto r = parse("SELECT k FROM ks.t WHERE b IS NOT NULL AND c LIKE 'x%';").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.where->relations.length == 2);
        CHECK(get<WhereClause::ColumnExpressionRelation>(s.where->relations[0].value).operator_ == Operator::is_not);
        CHECK(get<WhereClause::ColumnExpressionRelation>(s.where->relations[1].value).operator_ == Operator::like);
    }
    SECTION("a doubled quote in a quoted identifier is one quote") {
        auto r = parse("SELECT \"a\"\"b\" FROM ks.t;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        CHECK(get<ColumnName>(s.select.clauses[0].column.value).identifier == "a\"b");
    }
    SECTION("INSERT JSON takes a bind marker and defaults missing columns to null") {
        auto r = parse("INSERT INTO ks.t JSON ?;").statement;
        REQUIRE(r.has_value());
        auto& jc = get<Insert::JsonClause>(get<Insert>(r->value).insert_clause);
        CHECK(type_matches_tag<BindMarker>(jc.value.value));
        CHECK(jc.default_ == Insert::JsonClause::Default::NUL);
    }
    SECTION("a hex constant, NaN or Infinity may be followed by a keyword") {
        CHECK(parse("SELECT k FROM ks.t WHERE b = 0x01 AND k = 1;").statement.has_value());
        CHECK(parse("SELECT k FROM ks.t WHERE d = NaN AND k = 1;").statement.has_value());
        CHECK(parse("SELECT k FROM ks.t WHERE d > -Infinity AND k = 1;").statement.has_value());
    }
    SECTION("a function name may name its keyspace") {
        auto r = parse("INSERT INTO ks.t (k, v) VALUES (0, system.fromjson('1'));").statement;
        REQUIRE(r.has_value());
        auto& nv = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
        CHECK(get<FunctionCall>(nv.values[1].value).identifier == "system.fromjson");
        CHECK(parse("SELECT system.now() FROM ks.t;").statement.has_value());
    }
    SECTION("a quoted identifier is not empty") {
        CHECK(!parse("CREATE TYPE \"\" (a int, b int);").statement.has_value());
        CHECK(!parse("CREATE TYPE ks.t (\"\" int, b int);").statement.has_value());
        CHECK(parse("SELECT \"\"\"\" FROM ks.t;").statement.has_value());
    }
    SECTION("CREATE TYPE skips empty field entries") {
        auto r = parse("CREATE TYPE ks.t (a int, , b text,);").statement;
        REQUIRE(r.has_value());
        CHECK(get<CreateType>(r->value).fields.length == 2);
    }
    SECTION("a duration may use the micro sign") {
        CHECK(parse("INSERT INTO ks.t (k, d) VALUES (0, 12\xC2\xB5s);").statement.has_value());
    }
    SECTION("token() takes no IN or CONTAINS") {
        CHECK(!parse("SELECT k FROM ks.t WHERE token(k) IN (token(1));").statement.has_value());
        CHECK(!parse("SELECT k FROM ks.t WHERE token(k) CONTAINS 1;").statement.has_value());
    }
    SECTION("multi-column tuple IN") {
        auto r = parse("SELECT * FROM ks.t WHERE (c1, c2) IN ((1, 1), (2, 2));").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(s.where.has_value());
        REQUIRE(s.where->relations.length == 1);
        REQUIRE(type_matches_tag<WhereClause::TupleExpressionRelation>(s.where->relations[0].value));
        auto& tup = get<WhereClause::TupleExpressionRelation>(s.where->relations[0].value);
        REQUIRE(tup.columns.length == 2);
        REQUIRE(tup.operator_ == Operator::in);
        REQUIRE(tup.values.length == 2);
    }
}

TEST_CASE("Conformance: SELECT PER PARTITION LIMIT", "[cql.conformance.parser]") {
    SECTION("PER PARTITION LIMIT literal") {
        auto r = parse("SELECT * FROM ks.t PER PARTITION LIMIT 1;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(get<S64>(s.per_partition_limit.value) == 1);
    }
    SECTION("PER PARTITION LIMIT bind marker") {
        auto r = parse("SELECT * FROM ks.t PER PARTITION LIMIT ?;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(type_matches_tag<BindMarker>(s.per_partition_limit.value));
    }
    SECTION("PER PARTITION LIMIT combined with WHERE and LIMIT") {
        auto r = parse("SELECT * FROM ks.t WHERE k = 1 PER PARTITION LIMIT 5 LIMIT 50;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Select>(r->value);
        REQUIRE(get<S64>(s.per_partition_limit.value) == 5);
        REQUIRE(get<S64>(s.limit.value) == 50);
    }
}

TEST_CASE("Conformance: UPDATE counter columns", "[cql.conformance.parser]") {
    SECTION("increment counter") {
        auto r = parse("UPDATE ks.t SET c = c + 1 WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(s.assignments.length == 1);
        auto& assign = s.assignments[0];
        REQUIRE(assign.target.column.identifier == "c");
        REQUIRE(!assign.target.access.has_value());
        REQUIRE(type_matches_tag<TOIArithmeticOperation>(assign.value.value));
        auto& arith = get<TOIArithmeticOperation>(assign.value.value);
        auto& bin   = get<TOIBinaryArithmetic>(arith.value);
        REQUIRE(bin.op == ArithmeticOperator::plus);
        REQUIRE(get<AutoString8>(bin.lhs.value) == "c");
        REQUIRE(get<S64>(get<Literal>(bin.rhs.value).value) == 1);
    }
    SECTION("decrement counter") {
        auto r = parse("UPDATE ks.t SET c = c - 1 WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Update>(r->value);
        auto& bin = get<TOIBinaryArithmetic>(get<TOIArithmeticOperation>(s.assignments[0].value.value).value);
        REQUIRE(bin.op == ArithmeticOperator::minus);
    }
    SECTION("counter with bind marker operand") {
        auto r = parse("UPDATE ks.t SET a = a - ? WHERE k = 1;").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Update>(r->value);
        auto& bin = get<TOIBinaryArithmetic>(get<TOIArithmeticOperation>(s.assignments[0].value.value).value);
        REQUIRE(bin.op == ArithmeticOperator::minus);
        REQUIRE(type_matches_tag<BindMarker>(bin.rhs.value));
    }
}

TEST_CASE("Conformance: UPDATE collection operations", "[cql.conformance.parser]") {
    SECTION("list append (col = col + [v])") {
        auto r = parse("UPDATE ks.t SET l = l + ['v'] WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(type_matches_tag<TOIArithmeticOperation>(s.assignments[0].value.value));
        auto& bin = get<TOIBinaryArithmetic>(get<TOIArithmeticOperation>(s.assignments[0].value.value).value);
        REQUIRE(bin.op == ArithmeticOperator::plus);
    }
    SECTION("list prepend ([v] + col)") {
        auto r = parse("UPDATE ks.t SET l = ['v'] + l WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(type_matches_tag<TOIArithmeticOperation>(s.assignments[0].value.value));
    }
    SECTION("list remove (col = col - [v])") {
        auto r = parse("UPDATE ks.t SET l = l - ['v'] WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Update>(r->value);
        auto& bin = get<TOIBinaryArithmetic>(get<TOIArithmeticOperation>(s.assignments[0].value.value).value);
        REQUIRE(bin.op == ArithmeticOperator::minus);
    }
    SECTION("set add (col = col + {v})") {
        auto r = parse("UPDATE ks.t SET s = s + {'v'} WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(type_matches_tag<TOIArithmeticOperation>(s.assignments[0].value.value));
    }
    SECTION("set remove (col = col - {v})") {
        auto r = parse("UPDATE ks.t SET tags = tags - {'bar'} WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(type_matches_tag<TOIArithmeticOperation>(s.assignments[0].value.value));
    }
    SECTION("map add (col = col + {k: v})") {
        auto r = parse("UPDATE ks.t SET m = m + {'foobar': 4} WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(type_matches_tag<TOIArithmeticOperation>(s.assignments[0].value.value));
    }
    SECTION("map subscript assignment") {
        auto r = parse("UPDATE ks.t SET m['key'] = 3 WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(s.assignments.length == 1);
        REQUIRE(s.assignments[0].target.access.has_value());
        REQUIRE(type_matches_tag<SimpleSelection::Subscript>(*s.assignments[0].target.access));
    }
    SECTION("list subscript assignment by index") {
        auto r = parse("UPDATE ks.t SET l[0] = 'v' WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(s.assignments[0].target.access.has_value());
        REQUIRE(type_matches_tag<SimpleSelection::Subscript>(*s.assignments[0].target.access));
    }
    SECTION("full collection replacement") {
        auto r = parse("UPDATE ks.t SET m = {'k1': 1, 'k2': 2} WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(type_matches_tag<MapLiteral>(s.assignments[0].value.value));
    }
    SECTION("multiple assignments in single UPDATE") {
        auto r = parse("UPDATE ks.t SET m['v3'] = 3, m['v4'] = 4 WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(s.assignments.length == 2);
    }
}

TEST_CASE("Conformance: UPDATE with IN and USING", "[cql.conformance.parser]") {
    SECTION("IN on partition key") {
        auto r = parse("UPDATE ks.t SET v = 9 WHERE k IN (0, 1);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Update>(r->value);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where.relations[0].value);
        REQUIRE(rel.operator_ == Operator::in);
    }
    SECTION("IN on clustering key") {
        auto r = parse("UPDATE ks.t SET v = 10 WHERE pk = 0 AND ck IN (1, 0);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Update>(r->value);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where.relations[1].value);
        REQUIRE(rel.operator_ == Operator::in);
    }
    SECTION("tuple IN on composite clustering key") {
        auto r = parse("UPDATE ks.t SET v = 20 WHERE pk = 0 AND (c1, c2) IN ((0, 2), (1, 2));").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(s.where.relations.length == 2);
        REQUIRE(type_matches_tag<WhereClause::TupleExpressionRelation>(s.where.relations[1].value));
        auto& tup = get<WhereClause::TupleExpressionRelation>(s.where.relations[1].value);
        REQUIRE(tup.operator_ == Operator::in);
        REQUIRE(tup.columns.length == 2);
    }
    SECTION("USING TIMESTAMP on UPDATE") {
        auto r = parse("UPDATE ks.t USING TIMESTAMP 10 SET v = 1 WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(s.using_parameters.length == 1);
        REQUIRE(s.using_parameters[0].kind == UpdateParameter::Kind::TIMESTAMP);
    }
    SECTION("USING TTL on UPDATE") {
        auto r = parse("UPDATE ks.t USING TTL 5 SET v = 1 WHERE k = 1 AND c = 1;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Update>(r->value);
        REQUIRE(s.using_parameters.length == 1);
        REQUIRE(s.using_parameters[0].kind == UpdateParameter::Kind::TTL);
    }
}

TEST_CASE("Conformance: DELETE range and subscript", "[cql.conformance.parser]") {
    SECTION("DELETE with clustering key range >=") {
        auto r = parse("DELETE FROM ks.t WHERE k = 0 AND c >= 1;").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Delete>(r->value);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where.relations[1].value);
        REQUIRE(rel.operator_ == Operator::ge);
    }
    SECTION("DELETE with IN on partition key") {
        auto r = parse("DELETE FROM ks.t WHERE k IN (0, 1);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Delete>(r->value);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where.relations[0].value);
        REQUIRE(rel.operator_ == Operator::in);
    }
    SECTION("DELETE with IN on clustering key") {
        auto r = parse("DELETE FROM ks.t WHERE pk = 0 AND ck IN (4, 5);").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Delete>(r->value);
        auto& rel = get<WhereClause::ColumnExpressionRelation>(s.where.relations[1].value);
        REQUIRE(rel.operator_ == Operator::in);
    }
    SECTION("DELETE map element by key subscript") {
        auto r = parse("DELETE m['foo'] FROM ks.t WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Delete>(r->value);
        REQUIRE(s.selections.length == 1);
        REQUIRE(s.selections[0].column.identifier == "m");
        REQUIRE(s.selections[0].access.has_value());
        REQUIRE(type_matches_tag<SimpleSelection::Subscript>(*s.selections[0].access));
    }
    SECTION("DELETE list element by index subscript") {
        auto r = parse("DELETE l[0] FROM ks.t WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Delete>(r->value);
        REQUIRE(s.selections.length == 1);
        REQUIRE(s.selections[0].access.has_value());
        REQUIRE(type_matches_tag<SimpleSelection::Subscript>(*s.selections[0].access));
    }
    SECTION("DELETE entire collection column") {
        auto r = parse("DELETE m FROM ks.t WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Delete>(r->value);
        REQUIRE(s.selections.length == 1);
        REQUIRE(s.selections[0].column.identifier == "m");
        REQUIRE(!s.selections[0].access.has_value());
    }
    SECTION("DELETE USING TIMESTAMP") {
        auto r = parse("DELETE FROM ks.t USING TIMESTAMP 1000 WHERE k = 0;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Delete>(r->value);
        REQUIRE(s.using_parameters.length == 1);
        REQUIRE(s.using_parameters[0].kind == UpdateParameter::Kind::TIMESTAMP);
    }
}

TEST_CASE("Conformance: BATCH statements", "[cql.conformance.parser]") {
    SECTION("LOGGED BATCH (default kind)") {
        auto r = parse("BEGIN BATCH INSERT INTO ks.t (k, v) VALUES (1, 1); UPDATE ks.t SET v = 2 WHERE k = 2; APPLY BATCH;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Batch>(r->value);
        REQUIRE(s.kind == Batch::Kind::LOGGED);
        REQUIRE(s.statements.length == 2);
        REQUIRE(type_matches_tag<Insert>(s.statements[0].value));
        REQUIRE(type_matches_tag<Update>(s.statements[1].value));
    }
    SECTION("UNLOGGED BATCH") {
        auto r = parse("BEGIN UNLOGGED BATCH INSERT INTO ks.t (k, v) VALUES (1, 1); INSERT INTO ks.t (k, v) VALUES (2, 2); APPLY BATCH;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Batch>(r->value);
        REQUIRE(s.kind == Batch::Kind::UNLOGGED);
        REQUIRE(s.statements.length == 2);
    }
    SECTION("COUNTER BATCH") {
        auto r = parse("BEGIN COUNTER BATCH UPDATE ks.t SET c = c + 1 WHERE k = 0; APPLY BATCH;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Batch>(r->value);
        REQUIRE(s.kind == Batch::Kind::COUNTER);
        REQUIRE(s.statements.length == 1);
        REQUIRE(type_matches_tag<Update>(s.statements[0].value));
    }
    SECTION("BATCH USING TIMESTAMP") {
        auto r = parse("BEGIN BATCH USING TIMESTAMP 1000 INSERT INTO ks.t (k, v) VALUES (1, 1); APPLY BATCH;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Batch>(r->value);
        REQUIRE(s.using_parameters.length == 1);
        REQUIRE(s.using_parameters[0].kind == UpdateParameter::Kind::TIMESTAMP);
        REQUIRE(s.statements.length == 1);
    }
}

TEST_CASE("Conformance: INSERT JSON clause", "[cql.conformance.parser]") {
    SECTION("INSERT JSON basic") {
        auto r = parse("INSERT INTO ks.t JSON '{\"k\": 1, \"v\": \"text\"}';").statement;
        REQUIRE(r.has_value());
        auto& s = get<Insert>(r->value);
        REQUIRE(type_matches_tag<Insert::JsonClause>(s.insert_clause));
    }
    SECTION("INSERT JSON DEFAULT NULL") {
        auto r = parse("INSERT INTO ks.t JSON '{\"k\": 1}' DEFAULT NULL;").statement;
        REQUIRE(r.has_value());
        auto& s  = get<Insert>(r->value);
        auto& jc = get<Insert::JsonClause>(s.insert_clause);
        REQUIRE(jc.default_ == Insert::JsonClause::Default::NUL);
    }
    SECTION("INSERT JSON DEFAULT UNSET") {
        auto r = parse("INSERT INTO ks.t JSON '{\"k\": 1}' DEFAULT UNSET;").statement;
        REQUIRE(r.has_value());
        auto& s  = get<Insert>(r->value);
        auto& jc = get<Insert::JsonClause>(s.insert_clause);
        REQUIRE(jc.default_ == Insert::JsonClause::Default::UNSET);
    }
}

TEST_CASE("Conformance: INSERT USING TIMESTAMP negative value", "[cql.conformance.parser]") {
    SECTION("negative TIMESTAMP literal") {
        auto r = parse("INSERT INTO ks.t (k, v) VALUES (1, 1) USING TIMESTAMP -42;").statement;
        REQUIRE(r.has_value());
        auto& s = get<Insert>(r->value);
        REQUIRE(s.using_parameters.length == 1);
        REQUIRE(s.using_parameters[0].kind == UpdateParameter::Kind::TIMESTAMP);
    }
}

TEST_CASE("Conformance: CREATE INDEX column specifiers", "[cql.conformance.parser]") {
    SECTION("values() specifier on map column") {
        auto r = parse("CREATE INDEX ON ks.tbl(values(categories));").statement;
        REQUIRE(r.has_value());
        REQUIRE(type_matches_tag<CreateIndex>(r->value));
    }
    SECTION("entries() specifier on map column") {
        auto r = parse("CREATE INDEX ON ks.tbl(entries(categories));").statement;
        REQUIRE(r.has_value());
        REQUIRE(type_matches_tag<CreateIndex>(r->value));
    }
    SECTION("full() specifier on frozen collection") {
        auto r = parse("CREATE INDEX ON ks.tbl(full(categories));").statement;
        REQUIRE(r.has_value());
        REQUIRE(type_matches_tag<CreateIndex>(r->value));
    }
}

TEST_CASE("Conformance: INSERT UDT literal", "[cql.conformance.parser]") {
    SECTION("UDT literal in named INSERT VALUES") {
        auto r = parse("INSERT INTO ks.t (k, v) VALUES (1, {f1: 42, f2: 'text'});").statement;
        REQUIRE(r.has_value());
        auto& s  = get<Insert>(r->value);
        auto& nv = get<Insert::NamesValues>(s.insert_clause);
        REQUIRE(type_matches_tag<UdtLiteral>(nv.values[1].value));
        auto& udt = get<UdtLiteral>(nv.values[1].value);
        REQUIRE(udt.identifier_values.length == 2);
        REQUIRE(udt.identifier_values[0].first == "f1");
        REQUIRE(udt.identifier_values[1].first == "f2");
    }
}

TEST_CASE("Conformance: INSERT tuple literal", "[cql.conformance.parser]") {
    SECTION("tuple literal in named INSERT VALUES") {
        auto r = parse("INSERT INTO ks.t (k, t) VALUES (1, (42, 'text'));").statement;
        REQUIRE(r.has_value());
        auto& s  = get<Insert>(r->value);
        auto& nv = get<Insert::NamesValues>(s.insert_clause);
        REQUIRE(type_matches_tag<TupleLiteral>(nv.values[1].value));
        auto& tup = get<TupleLiteral>(nv.values[1].value);
        REQUIRE(tup.elements.length == 2);
    }
    SECTION("nested tuple literal") {
        auto r = parse("INSERT INTO ks.t (k, t) VALUES (1, (1, 'a', true));").statement;
        REQUIRE(r.has_value());
        auto& s   = get<Insert>(r->value);
        auto& nv  = get<Insert::NamesValues>(s.insert_clause);
        auto& tup = get<TupleLiteral>(nv.values[1].value);
        REQUIRE(tup.elements.length == 3);
    }
}

TEST_CASE("Parentheses around one term are counted on the term, and a cast needs its operand", "[cql.conformance.parser]") {
    auto r = parse("INSERT INTO ks.t (k, a, b, c, d, e) VALUES (1, (2), ((3)), (true), (text) 'x', (int)(4));").statement;
    REQUIRE(r.has_value());
    auto& nv = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
    REQUIRE(nv.values.length == 6);
    CHECK(nv.values[0].parentheses == 0);
    CHECK(nv.values[1].parentheses == 1);
    CHECK(type_matches_tag<Literal>(nv.values[1].value));
    CHECK(nv.values[2].parentheses == 2);
    // a parenthesized term is not a cast to a user type named true
    CHECK(nv.values[3].parentheses == 1);
    CHECK(type_matches_tag<Literal>(nv.values[3].value));
    CHECK(type_matches_tag<TypeHint>(nv.values[4].value));
    REQUIRE(type_matches_tag<TypeHint>(nv.values[5].value));
    CHECK(get<TypeHint>(nv.values[5].value).operand.parentheses == 1);

    auto many = parse("INSERT INTO ks.t (k, a) VALUES (1, (1, (2)));").statement;
    REQUIRE(many.has_value());
    auto& tuple = get<TupleLiteral>(get<Insert::NamesValues>(get<Insert>(many->value).insert_clause).values[1].value);
    CHECK(tuple.elements[1].parentheses == 1);
}

TEST_CASE("A brace literal keyed by a boolean is a map, keyed by a name a user type", "[cql.conformance.parser]") {
    auto r = parse("INSERT INTO ks.t (k, a, b, c, d) VALUES (1, {True: False}, {false : true}, {trueish: 1}, {\"true\": 1});").statement;
    REQUIRE(r.has_value());
    auto& nv = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
    CHECK(type_matches_tag<MapLiteral>(nv.values[1].value));
    CHECK(type_matches_tag<MapLiteral>(nv.values[2].value));
    CHECK(type_matches_tag<UdtLiteral>(nv.values[3].value));
    CHECK(type_matches_tag<UdtLiteral>(nv.values[4].value));
}

TEST_CASE("Conformance: UUID literals", "[cql.conformance.parser]") {
    SECTION("UUID in INSERT VALUES (digit-leading)") {
        auto r = parse("INSERT INTO ks.t (k, u) VALUES (1, 4d481800-4c5f-11e1-82e0-3f484de45426);").statement;
        REQUIRE(r.has_value());
        auto& nv   = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
        auto& uuid = get<UUID>(get<Literal>(nv.values[1].value).value);
        REQUIRE(uuid.value[0] == 0x4d);
        REQUIRE(uuid.value[1] == 0x48);
        REQUIRE(uuid.value[15] == 0x26);
    }
    SECTION("UUID in INSERT VALUES (letter-leading)") {
        auto r = parse("INSERT INTO ks.t (k, u) VALUES (1, faceb00c-cafe-babe-dead-beefdeadbeef);").statement;
        REQUIRE(r.has_value());
        auto& nv = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
        REQUIRE(type_matches_tag<UUID>(get<Literal>(nv.values[1].value).value));
    }
    SECTION("UUID in WHERE clause") {
        auto r = parse("SELECT * FROM ks.t WHERE u = 4d481800-4c5f-11e1-82e0-3f484de45426;").statement;
        REQUIRE(r.has_value());
        auto& sel = get<Select>(r->value);
        REQUIRE(sel.where.has_value());
        REQUIRE(sel.where->relations.length == 1);
        REQUIRE(type_matches_tag<UUID>(get<Literal>(get<WhereClause::ColumnExpressionRelation>(sel.where->relations[0].value).value.value).value));
    }
}

TEST_CASE("Conformance: Duration literals", "[cql.conformance.parser]") {
    SECTION("simple duration (seconds)") {
        auto r = parse("INSERT INTO ks.t (k, d) VALUES (1, 1s);").statement;
        REQUIRE(r.has_value());
        auto& nv  = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
        auto& dur = get<Duration>(get<Literal>(nv.values[1].value).value);
        REQUIRE(dur.months == 0);
        REQUIRE(dur.days == 0);
        REQUIRE(dur.nanoseconds == 1'000'000'000LL);
    }
    SECTION("compound duration (hours and minutes)") {
        auto r = parse("INSERT INTO ks.t (k, d) VALUES (1, 2h30m);").statement;
        REQUIRE(r.has_value());
        auto& nv  = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
        auto& dur = get<Duration>(get<Literal>(nv.values[1].value).value);
        REQUIRE(dur.nanoseconds == 2 * 3'600'000'000'000LL + 30 * 60'000'000'000LL);
    }
    SECTION("a duration whose fields overflow parses, carrying why it is invalid") {
        auto invalid_of = [](String8 literal) -> String8 {
            auto r = parse(AutoString8("INSERT INTO ks.t (k, d) VALUES (1, ") + literal + ");").statement;
            REQUIRE(r.has_value());
            auto&       nv      = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
            const char* invalid = get<Literal>(nv.values[1].value).invalid;
            return invalid ? String8(invalid) : String8("");
        };
        CHECK(invalid_of("9223372036854775807d") == String8("Invalid duration. The total number of days must be less or equal to 2147483647"));
        CHECK(invalid_of("2147483648mo") == String8("Invalid duration. The total number of months must be less or equal to 2147483647"));
        CHECK(invalid_of("9223372036854775807h") == String8("Invalid duration. The total number of nanoseconds must be less or equal to 9223372036854775807"));
        CHECK(invalid_of("2147483647d") == String8(""));
    }
    SECTION("ISO 8601 durations, where M is months before T and minutes after it") {
        auto duration_of = [](String8 literal) {
            auto r = parse(AutoString8("INSERT INTO ks.t (k, d) VALUES (1, ") + literal + ");").statement;
            REQUIRE(r.has_value());
            auto& nv = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
            return get<Duration>(get<Literal>(nv.values[1].value).value);
        };
        CHECK(duration_of("P1Y1M2DT10H5M") == Duration{.months = 13, .days = 2, .nanoseconds = 10 * 3'600'000'000'000LL + 5 * 60'000'000'000LL});
        CHECK(duration_of("PT20M") == Duration{.months = 0, .days = 0, .nanoseconds = 20 * 60'000'000'000LL});
        CHECK(duration_of("P2W") == Duration{.months = 0, .days = 14, .nanoseconds = 0});
        CHECK(duration_of("p1y3mt2h") == Duration{.months = 15, .days = 0, .nanoseconds = 2 * 3'600'000'000'000LL});
        CHECK(duration_of("P0001-03-00T02:10:00") == Duration{.months = 15, .days = 0, .nanoseconds = (2 * 3600 + 10 * 60) * 1'000'000'000LL});
        CHECK(duration_of("1Y2MO") == Duration{.months = 14, .days = 0, .nanoseconds = 0});
    }
    SECTION("compound duration (years, months, days)") {
        auto r = parse("INSERT INTO ks.t (k, d) VALUES (1, 1y2mo3d);").statement;
        REQUIRE(r.has_value());
        auto& nv  = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
        auto& dur = get<Duration>(get<Literal>(nv.values[1].value).value);
        REQUIRE(dur.months == 12 + 2);
        REQUIRE(dur.days == 3);
        REQUIRE(dur.nanoseconds == 0);
    }
    SECTION("duration in collection literal") {
        auto r = parse("INSERT INTO ks.t (k, d) VALUES (1, [1s, 2h30m]);").statement;
        REQUIRE(r.has_value());
        auto& nv = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
        REQUIRE(type_matches_tag<ListOrVectorLiteral>(nv.values[1].value));
        auto& list = get<ListOrVectorLiteral>(nv.values[1].value);
        REQUIRE(list.elements.length == 2);
        REQUIRE(type_matches_tag<Duration>(get<Literal>(list.elements[0].value).value));
        REQUIRE(type_matches_tag<Duration>(get<Literal>(list.elements[1].value).value));
    }
    SECTION("milliseconds and microseconds and nanoseconds") {
        auto r = parse("INSERT INTO ks.t (k, d) VALUES (1, 1ms);").statement;
        REQUIRE(r.has_value());
        auto& nv  = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause);
        auto& dur = get<Duration>(get<Literal>(nv.values[1].value).value);
        REQUIRE(dur.nanoseconds == 1'000'000LL);
    }
}

TEST_CASE("Conformance: Empty IN clause", "[cql.conformance.parser]") {
    SECTION("SELECT with empty IN") {
        auto r = parse("SELECT * FROM ks.t WHERE k IN ();").statement;
        REQUIRE(r.has_value());
        auto& sel = get<Select>(r->value);
        REQUIRE(sel.where.has_value());
        auto& rel = get<WhereClause::ColumnExpressionRelation>(sel.where->relations[0].value);
        REQUIRE(type_matches_tag<TupleLiteral>(rel.value.value));
        auto& tup = get<TupleLiteral>(rel.value.value);
        REQUIRE(tup.elements.length == 0);
    }
    SECTION("DELETE with empty IN") {
        auto r = parse("DELETE FROM ks.t WHERE k IN ();").statement;
        REQUIRE(r.has_value());
        REQUIRE(type_matches_tag<Delete>(r->value));
    }
    SECTION("UPDATE with empty IN") {
        auto r = parse("UPDATE ks.t SET v = 1 WHERE k IN ();").statement;
        REQUIRE(r.has_value());
        REQUIRE(type_matches_tag<Update>(r->value));
    }
}

TEST_CASE("Conformance: Empty BATCH body", "[cql.conformance.parser]") {
    SECTION("empty BATCH (no statements)") {
        auto r = parse("BEGIN BATCH APPLY BATCH;").statement;
        REQUIRE(r.has_value());
        auto& batch = get<Batch>(r->value);
        REQUIRE(batch.statements.length == 0);
    }
    SECTION("empty UNLOGGED BATCH") {
        auto r = parse("BEGIN UNLOGGED BATCH APPLY BATCH;").statement;
        REQUIRE(r.has_value());
        auto& batch = get<Batch>(r->value);
        REQUIRE(batch.kind == Batch::Kind::UNLOGGED);
        REQUIRE(batch.statements.length == 0);
    }
}

TEST_CASE("CQL vector type", "[cql.cql]") {
    auto r = parse("CREATE TABLE ks.tbl (k int PRIMARY KEY, v vector<float, 3>);").statement;
    REQUIRE(r.has_value());
    auto& col = get<CreateTable>(r->value).column_definitions[1];
    REQUIRE(type_matches_tag<type::ast::VectorAst>(col.type.value));
    auto& vec = get<type::ast::VectorAst>(col.type.value);
    REQUIRE(vec.count == 3);
    REQUIRE(get<type::Basic>(vec.element.value) == type::Basic::float_);
}

TEST_CASE("CQL standalone types", "[cql.cql]") {
    SECTION("nested collections") {
        auto t = parse_type("frozen<map<text, list<frozen<tuple<int, text>>>>>");
        REQUIRE(t.has_value());
        REQUIRE(type_matches_tag<type::ast::MapAst>(t->value));
        REQUIRE(get<type::ast::MapAst>(t->value).frozen);
    }
    SECTION("vector") {
        auto t = parse_type("vector<frozen<list<int>>, 2>");
        REQUIRE(t.has_value());
        REQUIRE(get<type::ast::VectorAst>(t->value).count == 2);
    }
    SECTION("user type") {
        auto t = parse_type("frozen<\"Address\">");
        REQUIRE(t.has_value());
        REQUIRE(get<type::ast::UdtRef>(t->value).name == "Address");
    }
    SECTION("a type followed by more input is rejected") {
        REQUIRE_FALSE(parse_type("int int").has_value());
        REQUIRE_FALSE(parse_type("").has_value());
    }
}

namespace {
    Term inserted_term(String8 value_text) {
        AutoString8 query = AutoString8("INSERT INTO t (k, v) VALUES (0, ") + AutoString8(value_text) + AutoString8(");");
        auto        r     = parse(query).statement;
        REQUIRE(r.has_value());
        return get<Insert::NamesValues>(get<Insert>(r->value).insert_clause).values[1];
    }

    Literal inserted_literal(String8 value_text) {
        AutoString8 query = AutoString8("INSERT INTO t (k, v) VALUES (0, ") + AutoString8(value_text) + AutoString8(");");
        auto        r     = parse(query).statement;
        REQUIRE(r.has_value());
        auto& values = get<Insert::NamesValues>(get<Insert>(r->value).insert_clause).values;
        REQUIRE(type_matches_tag<Literal>(values[1].value));
        return get<Literal>(values[1].value);
    }
}

TEST_CASE("CQL constants", "[cql.cql]") {
    SECTION("blob constants") {
        Literal lit = inserted_literal("0xCAfe");
        REQUIRE(type_matches_tag<Blob>(lit.value));
        REQUIRE(get<Blob>(lit.value).value.length == 2);
        CHECK(get<Blob>(lit.value).value[0] == 0xca);
        CHECK(get<Blob>(lit.value).value[1] == 0xfe);
        CHECK(get<Blob>(inserted_literal("0x").value).value.length == 0);
    }
    SECTION("floats with an exponent or no fraction digits") {
        CHECK(get<F64>(inserted_literal("3.E10").value) == 3e10);
        CHECK(get<F64>(inserted_literal("1.5e-3").value) == 1.5e-3);
        CHECK(get<F64>(inserted_literal("2e2").value) == 200.0);
    }
    SECTION("NaN and Infinity") {
        F64 nan = get<F64>(inserted_literal("NaN").value);
        CHECK(nan != nan);
        CHECK(get<F64>(inserted_literal("Infinity").value) > 1e308);
    }
    SECTION("UTF-8 strings and quoted identifiers") {
        CHECK(String8(get<AutoString8>(inserted_literal("'h\xc3\xa9llo \xe2\x82\xac'").value)) == String8("h\xc3\xa9llo \xe2\x82\xac"));
        auto r = parse("SELECT \"\xc3\xa9t\xc3\xa9\" FROM t;").statement;
        CHECK(r.has_value());
    }
}

TEST_CASE("CQL reserved keywords are not identifiers unless quoted", "[cql.cql]") {
    CHECK_FALSE(parse("CREATE TABLE ks.t (k int PRIMARY KEY, select int);").statement.has_value());
    CHECK_FALSE(parse("CREATE TABLE ks.from (k int PRIMARY KEY);").statement.has_value());
    CHECK(parse("CREATE TABLE ks.t (k int PRIMARY KEY, \"select\" int);").statement.has_value());
    // unreserved keywords stay usable as names
    CHECK(parse("CREATE TABLE ks.t (k int PRIMARY KEY, ttl int, key text, writetime int);").statement.has_value());
    CHECK(parse("SELECT token(k) FROM ks.t WHERE token(k) > 0;").statement.has_value());
}

TEST_CASE("CQL IF conditions", "[cql.cql]") {
    SECTION("IN takes a parenthesized list or a bind marker") {
        auto r = parse("UPDATE t SET v = 1 WHERE k = 0 IF v IN ({a: 1});").statement;
        REQUIRE(r.has_value());
        const auto& cond = get<IfConditions>(*get<Update>(r->value).if_).conditions[0];
        CHECK(cond.op == Operator::in);
        REQUIRE(type_matches_tag<TupleLiteral>(cond.value.value));
        CHECK(get<TupleLiteral>(cond.value.value).elements.length == 1);
        CHECK(parse("UPDATE t SET v = 1 WHERE k = 0 IF v IN ?;").statement.has_value());
        CHECK_FALSE(parse("UPDATE t SET v = 1 WHERE k = 0 IF v IN 367;").statement.has_value());
        CHECK_FALSE(parse("UPDATE t SET v = 1 WHERE k = 0 IF v IN null;").statement.has_value());
    }
    SECTION("a map literal may have null keys and values") {
        CHECK(parse("UPDATE t SET v = 1 WHERE k = 0 IF m = {null: null};").statement.has_value());
    }
}

TEST_CASE("CQL nested collection literals", "[cql.cql]") {
    SECTION("a map keyed by sets") {
        Term t = inserted_term("{{1, 2} : 1, {}: 2}");
        REQUIRE(type_matches_tag<MapLiteral>(t.value));
        const auto& m = get<MapLiteral>(t.value);
        REQUIRE(m.key_values.length == 2);
        CHECK(type_matches_tag<SetLiteral>(m.key_values[0].first.value));
    }
    SECTION("a set of maps and of user-type values") {
        Term t = inserted_term("{{1 : 1, 2 : 2}, {}}");
        REQUIRE(type_matches_tag<SetLiteral>(t.value));
        CHECK(get<SetLiteral>(t.value).keys.length == 2);
        CHECK(type_matches_tag<MapLiteral>(get<SetLiteral>(t.value).keys[0].value));
        Term u = inserted_term("{ { k: 1 } }");
        REQUIRE(type_matches_tag<SetLiteral>(u.value));
        CHECK(type_matches_tag<UdtLiteral>(get<SetLiteral>(u.value).keys[0].value));
    }
    SECTION("an empty tuple is not a term") {
        CHECK_FALSE(parse("INSERT INTO t (k, v) VALUES (0, ());").statement.has_value());
    }
}

TEST_CASE("Statements of unsupported features are recognised and rejected", "[cql.cql]") {
    struct Case {
        const char* cql;
        const char* err;
    };
    const Case cases[] = {
        {                       "CREATE FUNCTION ks.f (a int) CALLED ON NULL INPUT RETURNS int LANGUAGE lua AS 'return a';",     UNSUPPORTED_USER_FUNCTIONS},
        {"create or replace function ks.f (a int) RETURNS NULL ON NULL INPUT RETURNS int LANGUAGE java AS $$ return a; $$;",     UNSUPPORTED_USER_FUNCTIONS},
        {                                                                  "CREATE AGGREGATE ks.a (int) SFUNC f STYPE int;",     UNSUPPORTED_USER_FUNCTIONS},
        {                                                                                 "  DROP FUNCTION IF EXISTS ks.f;",     UNSUPPORTED_USER_FUNCTIONS},
        {                                                                                      "DROP AGGREGATE ks.a (int);",     UNSUPPORTED_USER_FUNCTIONS},
        {                       "CREATE MATERIALIZED VIEW ks.mv AS SELECT * FROM ks.t WHERE k IS NOT NULL PRIMARY KEY (k);", UNSUPPORTED_MATERIALIZED_VIEWS},
        {                                                               "alter materialized view ks.mv WITH comment = 'x';", UNSUPPORTED_MATERIALIZED_VIEWS},
        {                                                                         "DROP MATERIALIZED VIEW IF EXISTS ks.mv;", UNSUPPORTED_MATERIALIZED_VIEWS},
        {                                                   "CREATE CUSTOM INDEX ON ks.t (v) USING 'StorageAttachedIndex';",     UNSUPPORTED_CUSTOM_INDEXES},
        {                                                                       "CREATE INDEX idx ON ks.t (v) USING 'sai';",     UNSUPPORTED_CUSTOM_INDEXES},
        {                                                        "SELECT * FROM ks.t ORDER BY v ANN OF [1.0, 2.0] LIMIT 3;",      UNSUPPORTED_VECTOR_SEARCH},
    };
    for (const Case& c : cases) {
        INFO(c.cql);
        auto r = parse(c.cql);
        CHECK_FALSE(r.statement.has_value());
        CHECK(r.unsupported);
        CHECK(String8(r.err) == String8(c.err));
    }

    const char* syntax_errors[] = {
        "CREATE FUNCTIONAL ks.f;",
        "CREATE TABLEX ks.t;",
        "CREATE MATERIALIZED VIEWS ks.mv;",
        "SELECT * FROM ks.t ORDER BY channel OF;",
    };
    for (const char* cql : syntax_errors) {
        INFO(cql);
        auto r = parse(cql);
        CHECK_FALSE(r.statement.has_value());
        CHECK_FALSE(r.unsupported);
    }
}
