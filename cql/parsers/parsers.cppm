export module cql.parsers;

import plexdb.base;
import plexdb.plugin;
import plexdb.tagged_union;
import cql.engine.language.types;
import cql.engine.language.statements;
import cql.log;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::parsers {
    struct ParseResult {
        Optional<Statement> statement;
        AutoString8         err;
    };

    ParseResult parse(String8 bytes);
}
