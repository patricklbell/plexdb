export module cql.language.recorded_text;

import plexdb.base;

import cql.language.statements;

using namespace plexdb;

export namespace cql {
    // `query` as traces and logs may keep it: without what follows the first `password` of a
    // statement that sets one. `parsed` is null when `query` is not a valid statement
    AutoString8 recorded_text(String8 query, const Statement* parsed);
}
