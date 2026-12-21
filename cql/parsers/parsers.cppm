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
        // `err` rejects a statement plexdb recognises but does not support; it is not a syntax error
        bool unsupported = false;
    };

    ParseResult parse(String8 bytes);

    // A CQL constant such as `-12`, `0x0f` or `6h40m`; empty when `text` is not one.
    Optional<Literal> parse_constant(String8 text);

    // A CQL type such as `frozen<map<text, int>>`; empty when `text` is not one.
    Optional<type::ast::Type> parse_type(String8 text);
}
