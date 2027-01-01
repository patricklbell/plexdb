export module cql.language.statements;

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.language.types;
import cql.language.column_value;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql {
    // ========================================================================
    // Forward declarations for Term
    // ========================================================================
    struct MapLiteral;
    struct SetLiteral;
    struct ListOrVectorLiteral;
    struct UdtLiteral;
    struct TupleLiteral;
    struct FunctionCall;
    struct ArithmeticOperation;
    struct TypeHint;
    struct TOIArithmeticOperation;

    // ========================================================================
    // constants
    // ========================================================================
    // @note VarInt and Duration are genuine CQL literal grammar forms (an unbounded-precision
    // integer constant, and a duration literal like `2mo3d`). Decimal and Inet are NOT literal
    // kinds — Cassandra has no literal syntax for them; a decimal column widens from an
    // integer/float constant and an inet column widens from a string constant, both handled in
    // resolve_literal_scalar. A bind parameter whose wire-decoded value is already exactly
    // Decimal/Inet (dtype known from the protocol, no widening needed) becomes Term{ColumnValue}
    // directly, not a Literal.
    using LiteralTypes = TypeList<AutoString8, S64, bool, F64, Null, UUID, Hex, Blob, Duration, VarInt, Unset>;
    struct Literal {
        ExpandTaggedUnion<LiteralTypes> value;
        // why a constant that parsed is out of range for its type; reported when the statement is
        // prepared or run
        const char* invalid = nullptr;
        // a constant with a fraction or an exponent as written, which its F64 may not hold exactly;
        // empty for any other
        AutoString8 digits = {};
    };

    struct BindMarker {
        AutoString8 identifier;
        U32         index = 0; // in query-text order, set by `cql.prepared`
    };

    // ========================================================================
    // Term
    // ========================================================================
    struct Term {
        HybridTaggedUnion<
            TypeList<Literal, BindMarker>,
            TypeList<
                MapLiteral, SetLiteral, ListOrVectorLiteral, UdtLiteral, TupleLiteral,
                FunctionCall, ArithmeticOperation, TypeHint, ColumnValue>>
            value;
        // how many pairs of parentheses enclose the term alone: `(x)` groups `x`, except where
        // a tuple is expected, where it is the tuple of `x`
        U8 parentheses = 0;
    };

    struct TermWithIdentifiers {
        TermWithIdentifiers() = default;

        template<typename T>
            requires(!SameAs<Decay<T>, Term> && !SameAs<Decay<T>, TermWithIdentifiers>)
        explicit TermWithIdentifiers(T&& v)
            : value(forward<T>(v)) {
        }

        // this custom constructor unwraps a term -> twi, used to unify the parsing
        // @warn requires that type index needs to match term
        explicit TermWithIdentifiers(Term&& t) noexcept
            : parentheses(t.parentheses) {
            value.index = t.value.index;
            if (t.value.index < decltype(t.value)::static_count) {
                visit(t.value, [&](auto& v) {
                    using T = Decay<decltype(v)>;
                    new (&value.storage) T(move(v));
                    v.~T();
                });
            } else {
                value.ptr   = t.value.ptr;
                t.value.ptr = nullptr;
            }
            t.value.index = decltype(t.value)::invalid_index;
        }

        HybridTaggedUnion<
            TypeList<Literal, BindMarker>,
            TypeList<
                MapLiteral, SetLiteral, ListOrVectorLiteral, UdtLiteral, TupleLiteral,
                FunctionCall, ArithmeticOperation, TypeHint,
                TOIArithmeticOperation, AutoString8>>
            value;
        U8  parentheses = 0; // as in Term
    };

    // ========================================================================
    // literals
    // ========================================================================
    struct MapLiteral {
        DynamicArray<Pair<Term, Term>> key_values;
    };
    struct SetLiteral {
        DynamicArray<Term> keys;
    };
    struct ListOrVectorLiteral {
        DynamicArray<Term> elements;
    };
    struct UdtLiteral {
        DynamicArray<Pair<AutoString8, Term>> identifier_values;
    };
    struct TupleLiteral {
        DynamicArray<Term> elements;
    };

    // ========================================================================
    // functions
    // ========================================================================
    struct FunctionCall {
        AutoString8        identifier;
        DynamicArray<Term> arguments;
    };

    // ========================================================================
    // arithmetic
    // ========================================================================
    enum ArithmeticOperator {
        plus,
        minus,
        times,
        divide,
        mod,
    };

    struct UnaryMinusArithmeticOperation {
        Term operand;
    };
    struct BinaryArithmeticOperation {
        Term               lhs;
        ArithmeticOperator op;
        Term               rhs;
    };
    struct ArithmeticOperation {
        TaggedUnion<UnaryMinusArithmeticOperation, BinaryArithmeticOperation> value;
    };

    // ========================================================================
    // type hinting
    // ========================================================================
    struct TypeHint {
        type::ast::Type type;
        Term            operand;
    };

    // ========================================================================
    // TOI types (TermWithIdentifiers variant types)
    // ========================================================================
    struct TOIUnaryMinus {
        TermWithIdentifiers operand;
    };
    struct TOIBinaryArithmetic {
        TermWithIdentifiers lhs;
        ArithmeticOperator  op;
        TermWithIdentifiers rhs;
    };
    struct TOIArithmeticOperation {
        TaggedUnion<TOIUnaryMinus, TOIBinaryArithmetic> value;
    };
    static_assert(
        decltype(Term::value)::dynamic_allocation_size() == decltype(TermWithIdentifiers::value)::dynamic_allocation_size(),
        "a term with identifiers takes over the allocation of a term"
    );

    // whether `matches` holds for a direct child of `term`
    template<typename T, typename Matches>
    bool any_operand(const T& term, Matches&& matches) {
        auto any = [&](const DynamicArray<Term>& terms) {
            for (const Term& t : terms) {
                if (matches(t)) {
                    return true;
                }
            }
            return false;
        };
        auto any_paired = [&](const auto& pairs) {
            for (const auto& pair : pairs) {
                if constexpr (SameAs<RemoveCVRef<decltype(pair.first)>, Term>) {
                    if (matches(pair.first)) {
                        return true;
                    }
                }
                if (matches(pair.second)) {
                    return true;
                }
            }
            return false;
        };
        return visit(term.value, [&]<typename V>(const V& v) -> bool {
            if constexpr (SameAs<V, ListOrVectorLiteral> || SameAs<V, TupleLiteral>) {
                return any(v.elements);
            } else if constexpr (SameAs<V, SetLiteral>) {
                return any(v.keys);
            } else if constexpr (SameAs<V, FunctionCall>) {
                return any(v.arguments);
            } else if constexpr (SameAs<V, MapLiteral>) {
                return any_paired(v.key_values);
            } else if constexpr (SameAs<V, UdtLiteral>) {
                return any_paired(v.identifier_values);
            } else if constexpr (SameAs<V, TypeHint>) {
                return matches(v.operand);
            } else if constexpr (SameAs<V, ArithmeticOperation> || SameAs<V, TOIArithmeticOperation>) {
                return visit(v.value, [&]<typename O>(const O& operation) -> bool {
                    if constexpr (SameAs<O, UnaryMinusArithmeticOperation> || SameAs<O, TOIUnaryMinus>) {
                        return matches(operation.operand);
                    } else {
                        return matches(operation.lhs) || matches(operation.rhs);
                    }
                });
            } else {
                return false;
            }
        });
    }

    // ========================================================================
    // common
    // ========================================================================
    struct TableName {
        Optional<AutoString8> keyspace_name;
        AutoString8           table_name;
    };
    struct ColumnName {
        AutoString8 identifier;
    };

    using OptionKey   = AutoString8;
    using OptionValue = ExpandTaggedUnion<TypeList<AutoString8, Literal, MapLiteral>>;
    using OptionPair  = Pair<OptionKey, OptionValue>;
    struct Options {
        DynamicArray<OptionPair> identifier_values;
    };

    enum class Sort : U8 {
        ASC,
        DESC
    };

    struct ColumnMask {
        Optional<FunctionCall> mask_function;
    };

    struct UpdateParameter {
        enum class Kind {
            TIMESTAMP,
            TTL
        };
        Kind                         kind;
        TaggedUnion<S64, BindMarker> value;
    };

    enum class Operator {
        eq,
        lt,
        gt,
        le,
        ge,
        ne,
        in,
        contains,
        contains_key,
        // `col IS NOT NULL`, whose value is null
        is_not,
        like
    };

    // the operator as CQL spells it
    String8 operator_text(Operator op);
    String8 operator_text(ArithmeticOperator op);

    struct SimpleSelection {
        struct Subscript {
            Term index;
        };
        struct FieldAccess {
            AutoString8 field;
        };
        ColumnName                                    column;
        Optional<TaggedUnion<Subscript, FieldAccess>> access;
    };

    struct Condition {
        SimpleSelection selection;
        Operator        op;
        Term            value;
    };

    struct IfExists {};
    struct IfConditions {
        DynamicArray<Condition> conditions;
    };
    using IfClause = TaggedUnion<IfExists, IfConditions>;

    struct WhereClause {
        struct ColumnExpressionRelation {
            ColumnName column;
            Operator   operator_;
            Term       value;
        };
        struct TupleExpressionRelation {
            DynamicArray<ColumnName> columns;
            Operator                 operator_;
            DynamicArray<Term>       values;
            // `IN ?`: one marker for the whole list
            bool values_bound_as_list = false;
        };
        struct TokenRelation {
            DynamicArray<ColumnName> columns;
            Operator                 operator_;
            Term                     value;
        };
        struct SubscriptedRelation {
            ColumnName column;
            Term       subscript;
            Operator   operator_;
            Term       value;
        };
        struct Relation {
            TaggedUnion<ColumnExpressionRelation, TupleExpressionRelation, TokenRelation, SubscriptedRelation> value;
        };
        DynamicArray<Relation> relations;
    };

    bool is_inequality(Operator op);

    struct ColumnDefinition {
        ColumnName           name;
        type::ast::Type      type;
        bool                 _static;
        Optional<ColumnMask> mask;
        bool                 primary_key;
    };

    // ========================================================================
    // Data definition (DDL)
    // ========================================================================
    struct CreateKeyspace {
        bool        if_not_exists;
        AutoString8 name;
        Options     options;
    };

    struct UseKeyspace {
        AutoString8 keyspace;
    };

    struct AlterKeyspace {
        bool        if_exists;
        AutoString8 keyspace;
        Options     options;
    };

    struct DropKeyspace {
        bool        if_exists;
        AutoString8 keyspace;
    };

    struct CreateTable {
        struct PartitionKey {
            TaggedUnion<ColumnName, DynamicArray<ColumnName>> column_or_columns;
        };

        using ClusteringColumns = DynamicArray<ColumnName>;
        struct PrimaryKey {
            PartitionKey      partition_key;
            ClusteringColumns clustering_columns;
        };

        struct CompactStorage {};
        struct ColumnOrder {
            ColumnName column;
            Sort       sort;
        };
        struct ClusteringOrder {
            DynamicArray<ColumnOrder> column_orders;
        };
        struct TableOptions {
            DynamicArray<ExpandTaggedUnion<TypeList<CompactStorage, ClusteringOrder, OptionPair>>> value;
        };

        bool                           if_not_exists;
        TableName                      name;
        DynamicArray<ColumnDefinition> column_definitions;
        Optional<PrimaryKey>           primary_key;
        TableOptions                   options;
    };

    struct AlterTable {
        struct AddColumnInstruction {
            bool                           if_not_exists;
            DynamicArray<ColumnDefinition> column_definitions; // @note static & primary_key are not allowed
        };

        struct DropColumnInstruction {
            bool                     if_exists;
            DynamicArray<ColumnName> columns;
            Optional<S64>            timestamp_us;
        };

        struct RenameColumnInstruction {
            bool                                       if_exists;
            DynamicArray<Pair<ColumnName, ColumnName>> old_to_new_columns;
        };

        struct AlterColumnInstruction {
            bool                 if_exists;
            ColumnName           column;
            Optional<ColumnMask> column_mask;
        };

        bool                                                                                                               if_exists;
        TableName                                                                                                          table;
        TaggedUnion<AddColumnInstruction, DropColumnInstruction, RenameColumnInstruction, AlterColumnInstruction, Options> alter_table_instruction;
    };

    struct DropTable {
        bool      if_exists;
        TableName table;
    };

    struct TruncateTable {
        TableName table;
    };

    struct CreateIndex {
        bool                  custom;
        bool                  if_not_exists;
        Optional<AutoString8> index_name;
        TableName             table;
        AutoString8           column_name;
        // @note set when target uses `values(col)`, `keys(col)`, or `entries(col)`.
        Optional<AutoString8> selector;
    };

    struct DropIndex {
        bool      if_exists;
        TableName index_name; // table_name field holds the index name; keyspace_name is optional
    };

    struct CreateType {
        bool                           if_not_exists;
        TableName                      name;
        DynamicArray<ColumnDefinition> fields;
    };

    struct DropType {
        bool      if_exists;
        TableName name;
    };

    struct AlterType {
        struct AddFieldInstruction {
            DynamicArray<ColumnDefinition> fields;
        };
        struct RenameFieldInstruction {
            DynamicArray<Pair<ColumnName, ColumnName>> old_to_new_fields;
        };
        TableName                                                name;
        TaggedUnion<AddFieldInstruction, RenameFieldInstruction> instruction;
    };

    // ========================================================================
    // Data manipulation (DML)
    // ========================================================================
    struct Insert {
        struct NamesValues {
            DynamicArray<ColumnName> names;
            DynamicArray<Term>       values;
        };

        struct JsonClause {
            enum class Default {
                NUL,
                UNSET
            };
            Term    value;    // a string constant or a bind marker
            Default default_; // @note if not in query, defaults to NUL
        };

        TableName                            table;
        TaggedUnion<NamesValues, JsonClause> insert_clause;
        bool                                 if_not_exists;
        DynamicArray<UpdateParameter>        using_parameters;
    };

    struct Update {
        struct Assignment {
            SimpleSelection     target;
            TermWithIdentifiers value;
        };

        TableName                     table;
        DynamicArray<UpdateParameter> using_parameters;
        DynamicArray<Assignment>      assignments;
        WhereClause                   where;
        Optional<IfClause>            if_;
    };

    struct Delete {
        DynamicArray<SimpleSelection> selections;
        TableName                     table;
        DynamicArray<UpdateParameter> using_parameters;
        WhereClause                   where;
        Optional<IfClause>            if_;
    };

    struct Batch {
        enum class Kind {
            LOGGED,
            UNLOGGED,
            COUNTER
        };

        struct ModificationStatement {
            TaggedUnion<Insert, Update, Delete> value;
        };

        Kind                                kind; // @note if not in query, set to LOGGED
        DynamicArray<UpdateParameter>       using_parameters;
        DynamicArray<ModificationStatement> statements;
    };

    // ========================================================================
    // Queries
    // ========================================================================
    struct Select {
        struct Cast;
        struct Selector; // forward-declare for Function (DynamicArray<Selector> needs only a pointer)
        struct Function {
            AutoString8            function_name;
            DynamicArray<Selector> arguments;
        };
        struct Count {};
        struct Field;
        struct Element;
        struct Negation;
        struct Arithmetic;
        struct Hint;
        // Static types (ColumnName, Term, Function, Count, Tuple) are stored inline.
        // The others embed Selector, so they are stored out of line
        struct Tuple {
            DynamicArray<Selector> elements;
        };
        struct Selector {
            HybridTaggedUnion<TypeList<ColumnName, Term, Function, Count, Tuple>, TypeList<Cast, Field, Element, Negation, Arithmetic, Hint>> value;
            // how many pairs of parentheses enclose the selector alone
            U8 parentheses = 0;
        };
        struct Negation {
            Selector operand;
        };
        struct Arithmetic {
            Selector           lhs;
            ArithmeticOperator op;
            Selector           rhs;
        };
        // `(type)operand` of anything but a term, whose hint is part of the term
        struct Hint {
            type::ast::Type type;
            Selector        operand;
        };
        struct Cast {
            Selector        column;
            type::ast::Type to;
        };
        // `base.field` of a UDT
        struct Field {
            Selector    base;
            AutoString8 field;
        };
        // `base[from]` of a collection, or the slice `base[from..to]` with either bound optional
        struct Element {
            Selector       base;
            Optional<Term> from;
            Optional<Term> to;
            bool           slice = false;
        };
        struct SelectColumn {
            Selector              column;
            Optional<AutoString8> as;
        };
        struct SelectClause {
            DynamicArray<SelectColumn> clauses;
        };

        struct GroupByClause {
            DynamicArray<ColumnName> columns;
        };

        struct ColumnOrderBy {
            Sort       sort;
            ColumnName column;
        };
        struct OrderByClause {
            DynamicArray<ColumnOrderBy> columns;
        };

        struct Limit {
            TaggedUnion<S64, BindMarker> value; // @note optional
        };
        struct PerPartitionLimit {
            TaggedUnion<S64, BindMarker> value; // @note optional
        };

        bool                    json     = false;
        bool                    distinct = false;
        SelectClause            select;
        TableName               from;
        Optional<WhereClause>   where;
        Optional<GroupByClause> group_by;
        Optional<OrderByClause> order_by;
        PerPartitionLimit       per_partition_limit;
        Limit                   limit;
        bool                    allow_filtering;
    };

    // ========================================================================
    // roles and permissions
    // ========================================================================
    struct RoleOption {
        enum class Kind : U8 {
            Password,
            HashedPassword,
            Login,
            Superuser,
            Options,
            Access,
        };
        Kind        kind;
        AutoString8 text; // the password or hash
        bool        flag = false;
    };

    // the `USER` statements are the `ROLE` ones with fixed options
    struct CreateRole {
        bool                     user_syntax;
        bool                     if_not_exists;
        AutoString8              name;
        DynamicArray<RoleOption> options;
    };

    struct AlterRole {
        bool                     user_syntax;
        bool                     if_exists;
        AutoString8              name;
        DynamicArray<RoleOption> options;
    };

    struct DropRole {
        bool        user_syntax;
        bool        if_exists;
        AutoString8 name;
    };

    // Cassandra's permissions, as bits
    namespace permission {
        constexpr U16 CREATE        = 1 << 0;
        constexpr U16 ALTER         = 1 << 1;
        constexpr U16 DROP          = 1 << 2;
        constexpr U16 SELECT        = 1 << 3;
        constexpr U16 MODIFY        = 1 << 4;
        constexpr U16 AUTHORIZE     = 1 << 5;
        constexpr U16 DESCRIBE      = 1 << 6;
        constexpr U16 EXECUTE       = 1 << 7;
        constexpr U16 UNMASK        = 1 << 8;
        constexpr U16 SELECT_MASKED = 1 << 9;
        constexpr U16 COUNT         = 10;
    }

    // what a permission is held on. A table without a keyspace takes the session's
    struct AuthResource {
        enum class Kind : U8 {
            AllKeyspaces,
            Keyspace,
            Table,
            AllRoles,
            Role,
            AllFunctions,
            KeyspaceFunctions,
            Function,
        };
        Kind                          kind;
        TableName                     name; // the keyspace, table, role or function
        DynamicArray<type::ast::Type> arguments;
    };

    // GRANT or REVOKE of a role
    struct RoleGrant {
        bool        revoke;
        AutoString8 role;
        AutoString8 grantee;
    };

    // GRANT or REVOKE of permissions; `ALL` is every permission the resource takes
    struct PermissionGrant {
        bool         revoke;
        U16          permissions;
        bool         all;
        AuthResource resource;
        AutoString8  grantee;
    };

    struct ListRoles {
        bool                  user_syntax;
        Optional<AutoString8> of;
        bool                  recursive;
    };

    struct ListPermissions {
        U16                    permissions;
        bool                   all;
        Optional<AuthResource> resource;
        Optional<AutoString8>  of;
        bool                   recursive;
    };

    // ========================================================================
    // statement
    // ========================================================================
    // Failure messages for statements plexdb recognises but does not support.
    inline constexpr const char* UNSUPPORTED_USER_FUNCTIONS =
        "User-defined functions and aggregates are not supported (user_defined_functions_enabled is false)";
    inline constexpr const char* UNSUPPORTED_MATERIALIZED_VIEWS =
        "Materialized views are not supported (materialized_views_enabled is false)";
    inline constexpr const char* UNSUPPORTED_CUSTOM_INDEXES =
        "Custom and storage-attached indexes, including vector indexes, are not supported";
    inline constexpr const char* UNSUPPORTED_TYPE_CHANGES =
        "Altering the type of a column or field is not supported";
    inline constexpr const char* UNSUPPORTED_CUSTOM_TYPES =
        "Custom types (a column type given as a quoted class name) are not supported";
    inline constexpr const char* UNSUPPORTED_VECTOR_SEARCH =
        "Vector search (ORDER BY ... ANN OF and similarity_* functions) is not supported";

    // ========================================================================
    // description
    // ========================================================================
    struct Describe {
        enum class Kind : U8 {
            Cluster,
            Schema,
            Keyspaces,
            Tables,
            Types,
            Functions,
            Aggregates,
            Keyspace,
            Table,
            Type,
            Index,
            Function,
            Aggregate,
            MaterializedView,
            // a keyspace, or anything in one, named without saying which
            Any,
        };
        Kind                kind;
        Optional<TableName> name           = {};    // `table_name` is the element's; empty: the session's keyspace
        bool                with_builtin   = false; // FULL SCHEMA
        bool                only_keyspace  = false; // ONLY KEYSPACE: without what it holds
        bool                with_internals = false; // adds table ids and dropped columns
    };

    struct Statement {
        TaggedUnion<
            CreateKeyspace,
            UseKeyspace,
            AlterKeyspace,
            DropKeyspace,
            CreateTable,
            AlterTable,
            DropTable,
            TruncateTable,
            CreateIndex,
            DropIndex,
            CreateType,
            AlterType,
            DropType,
            Select,
            Insert,
            Update,
            Delete,
            Batch,
            CreateRole,
            AlterRole,
            DropRole,
            RoleGrant,
            PermissionGrant,
            ListRoles,
            ListPermissions,
            Describe>
            value;
    };
}
