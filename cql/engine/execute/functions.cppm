export module cql.engine.execute.functions;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.language.column_value;
import cql.language.statements;
import cql.language.types;
import cql.engine.schema;

using namespace plexdb;
using namespace cql::column_types;

// Cassandra's native functions, typed: a call resolves to one signature from its arguments' types,
// then runs on values of those types.
export namespace cql::functions {
    using FunctionId = U32;

    enum class Aggregate : U8 {
        None,
        CountRows, // count(*) and count(1)
        Count,
        Max,
        Min,
        Sum,
        Avg,
    };

    // What resolution knows of an argument: its type when it is a column, a call or a type-hinted
    // term; otherwise the literal it is, whose type comes from the parameter it is passed to.
    struct Argument {
        Optional<type::Type> type;
        const Literal*       literal = nullptr; // null for a bind marker or a collection literal
        String8              text    = {};      // how the query wrote it, for errors
    };

    struct Resolution {
        FunctionId               id;
        Aggregate                aggregate;
        DynamicArray<type::Type> parameters;
        type::Type               return_type;
        AutoString8              name; // as Cassandra labels a result column: `system.<name>`
    };

    struct Resolved {
        Optional<Resolution> resolution;
        AutoString8          error;
    };

    // The type Cassandra gives a constant where nothing else types it; empty for null.
    Optional<type::Basic> preferred_type(const Literal& lit);

    bool is_known(String8 name);
    // A version-1 UUID of the current time, greater than every one this process made before.
    column_types::UUID now_timeuuid();
    bool               is_aggregate(String8 name);
    // `name` is matched case-insensitively and may carry a `system.` keyspace.
    Resolved resolve(String8 name, TArrayView<const Argument> args, const schema::Table* table);

    // Whether a receiver of type `receiver` takes a value of type `value` unchanged: the same
    // type, or one with the same serialization (any type into a blob, ascii into text, a timestamp
    // into a bigint, an integer or timestamp into a varint, a timeuuid into a uuid).
    bool value_compatible(const type::Type& receiver, const type::Type& value);

    struct CallContext {
        TArrayView<const type::Type> parameters;
        const schema::Table*         table = nullptr;
    };

    struct CallResult {
        ColumnValue           value;
        Optional<AutoString8> error;
    };

    // @note `args` are of the resolution's parameter types, or null
    CallResult call(FunctionId id, TArrayView<const ColumnValue> args, const CallContext& ctx);

    struct AggregateState {
        ColumnValue value        = Null{};
        U64         count        = 0;
        F64         compensation = 0; // Kahan summation of float and double
    };

    void        aggregate_add(Aggregate kind, const type::Type& arg_type, AggregateState& state, const ColumnValue& arg);
    ColumnValue aggregate_result(Aggregate kind, const type::Type& return_type, const AggregateState& state);

    // `CAST(v AS to)`, which Cassandra allows only between some types.
    bool        can_cast(type::Basic from, type::Basic to);
    ColumnValue cast_value(const ColumnValue& v, type::Basic from, type::Basic to);

    // Cassandra's text form of a value, as CAST(v AS text) gives it.
    AutoString8 value_text(const ColumnValue& v, type::Basic t);

    // A value as JSON, as toJson() and SELECT JSON give it.
    AutoString8 to_json(const ColumnValue& v, const type::Type& t);
    // `s` as a JSON string.
    AutoString8 json_quote(String8 s);
    // A column or field name as SELECT JSON keys it: quoted when it is case-sensitive.
    AutoString8 json_name(String8 name);
}
