export module cql.parsers;

import plexdb.base;
import plexdb.plugin;
import plexdb.tagged_union;
import cql.language.types;
import cql.language.statements;
import cql.log;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::parsers {
    struct ParseResult {
        Optional<Statement> statement;
        AutoString8         err;
    };

    ParseResult parse(String8 bytes);

    // A CQL type such as `frozen<map<text, int>>`; empty when `text` is not one.
    Optional<type::ast::Type> parse_type(String8 text);
}
