export module cql.language.term_text;

import plexdb.base;

import cql.language.statements;

using namespace plexdb;

export namespace cql {
    // A constant, or a collection, tuple or user type value of constants, as CQL spells it. Any
    // other term, or one inside it, is `?`.
    AutoString8 term_text(const Term& term);
}
