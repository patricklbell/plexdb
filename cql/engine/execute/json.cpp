module;
#include <math.h>
#include <stdio.h>

module cql.engine.execute.json;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.language.statements;
import cql.language.types;
import cql.engine.execute.value_text;
import cql.engine.schema;
import cql.language.column_value;
import cql.parsers;

using namespace plexdb;
using namespace cql::column_types;

namespace cql::json {
    struct Value {
        enum class Kind : U8 {
            Null,
            Boolean,
            Number,
            String,
            Array,
            Object,
        };
        Kind                      kind    = Kind::Null;
        bool                      boolean = false;
        AutoString8               text{};  // a number's or a string's text
        DynamicArray<Value>       items{}; // an array's elements, or an object's values
        DynamicArray<AutoString8> keys{};  // an object's keys
    };

    // ========================================================================
    // parsing
    // ========================================================================
    constexpr U32 MAX_DEPTH = 256;

    struct Reader {
        String8     s;
        U64         at = 0;
        AutoString8 error{};
    };

    static bool fail(Reader& r, const char* message) {
        if (r.error.length == 0) {
            r.error = AutoString8(message) + " at character " + to_str(S64(r.at));
        }
        return false;
    }

    static void skip_space(Reader& r) {
        while (r.at < r.s.length && (r.s.data[r.at] == ' ' || r.s.data[r.at] == '\t' || r.s.data[r.at] == '\n' || r.s.data[r.at] == '\r')) {
            r.at++;
        }
    }

    static bool next_is(Reader& r, char c) {
        return r.at < r.s.length && r.s.data[r.at] == c;
    }

    static bool take_word(Reader& r, String8 word) {
        if (r.s.length - r.at < word.length || String8(r.s.data + r.at, word.length) != word) {
            return false;
        }
        r.at += word.length;
        return true;
    }

    static Optional<U32> hex4(Reader& r) {
        if (r.s.length - r.at < 4) {
            return {};
        }
        U32 v = 0;
        for (U64 i = 0; i < 4; i++) {
            char c = r.s.data[r.at + i];
            U32  d = c >= '0' && c <= '9' ? U32(c - '0') : c >= 'a' && c <= 'f' ? U32(c - 'a' + 10)
                                                     : c >= 'A' && c <= 'F'     ? U32(c - 'A' + 10)
                                                                                : 16;
            if (d == 16) {
                return {};
            }
            v = v << 4 | d;
        }
        r.at += 4;
        return v;
    }

    static void append_utf8(DynamicArray<char>& out, U32 cp) {
        if (cp < 0x80) {
            push_back(out, char(cp));
        } else if (cp < 0x800) {
            push_back(out, char(0xC0 | cp >> 6));
            push_back(out, char(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            push_back(out, char(0xE0 | cp >> 12));
            push_back(out, char(0x80 | (cp >> 6 & 0x3F)));
            push_back(out, char(0x80 | (cp & 0x3F)));
        } else {
            push_back(out, char(0xF0 | cp >> 18));
            push_back(out, char(0x80 | (cp >> 12 & 0x3F)));
            push_back(out, char(0x80 | (cp >> 6 & 0x3F)));
            push_back(out, char(0x80 | (cp & 0x3F)));
        }
    }

    static bool parse_string(Reader& r, AutoString8& out) {
        r.at++; // opening quote
        DynamicArray<char> bytes;
        while (true) {
            if (r.at >= r.s.length) {
                return fail(r, "Unterminated string");
            }
            char c = r.s.data[r.at++];
            if (c == '"') {
                break;
            }
            if (c != '\\') {
                push_back(bytes, c);
                continue;
            }
            if (r.at >= r.s.length) {
                return fail(r, "Unterminated escape");
            }
            char e = r.s.data[r.at++];
            switch (e) {
                case '"':
                case '\\':
                case '/':
                    push_back(bytes, e);
                    break;
                case 'b':
                    push_back(bytes, '\b');
                    break;
                case 'f':
                    push_back(bytes, '\f');
                    break;
                case 'n':
                    push_back(bytes, '\n');
                    break;
                case 'r':
                    push_back(bytes, '\r');
                    break;
                case 't':
                    push_back(bytes, '\t');
                    break;
                case 'u': {
                    Optional<U32> cp = hex4(r);
                    if (!cp) {
                        return fail(r, "Invalid unicode escape");
                    }
                    if (*cp >= 0xD800 && *cp < 0xDC00 && take_word(r, "\\u")) {
                        Optional<U32> low = hex4(r);
                        if (!low || *low < 0xDC00 || *low >= 0xE000) {
                            return fail(r, "Invalid surrogate pair");
                        }
                        cp = 0x10000 + ((*cp - 0xD800) << 10) + (*low - 0xDC00);
                    }
                    append_utf8(bytes, *cp);
                    break;
                }
                default:
                    return fail(r, "Invalid escape");
            }
        }
        out = AutoString8(String8(bytes.ptr, bytes.length));
        return true;
    }

    static bool parse_number(Reader& r, AutoString8& out) {
        U64  begin  = r.at;
        auto digits = [&]() {
            U64 from = r.at;
            while (r.at < r.s.length && r.s.data[r.at] >= '0' && r.s.data[r.at] <= '9') {
                r.at++;
            }
            return r.at > from;
        };
        r.at += next_is(r, '-');
        if (!digits()) {
            return fail(r, "Invalid number");
        }
        if (next_is(r, '.')) {
            r.at++;
            if (!digits()) {
                return fail(r, "Invalid number");
            }
        }
        if (next_is(r, 'e') || next_is(r, 'E')) {
            r.at++;
            r.at += next_is(r, '+') || next_is(r, '-');
            if (!digits()) {
                return fail(r, "Invalid number");
            }
        }
        out = AutoString8(String8(r.s.data + begin, r.at - begin));
        return true;
    }

    static bool parse_value(Reader& r, Value& out, U32 depth) {
        if (depth > MAX_DEPTH) {
            return fail(r, "Nesting too deep");
        }
        skip_space(r);
        if (r.at >= r.s.length) {
            return fail(r, "Unexpected end of input");
        }
        char c = r.s.data[r.at];
        if (c == '"') {
            out.kind = Value::Kind::String;
            return parse_string(r, out.text);
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            out.kind = Value::Kind::Number;
            return parse_number(r, out.text);
        }
        if (take_word(r, "true") || take_word(r, "false")) {
            out.kind    = Value::Kind::Boolean;
            out.boolean = r.s.data[r.at - 1] == 'e' && r.s.data[r.at - 2] == 'u';
            return true;
        }
        if (take_word(r, "null")) {
            out.kind = Value::Kind::Null;
            return true;
        }
        if (c == '[' || c == '{') {
            bool object = c == '{';
            char close  = object ? '}' : ']';
            out.kind    = object ? Value::Kind::Object : Value::Kind::Array;
            r.at++;
            skip_space(r);
            if (next_is(r, close)) {
                r.at++;
                return true;
            }
            while (true) {
                skip_space(r);
                if (object) {
                    AutoString8 key{};
                    if (!next_is(r, '"') || !parse_string(r, key)) {
                        return fail(r, "Expected a string key");
                    }
                    skip_space(r);
                    if (!next_is(r, ':')) {
                        return fail(r, "Expected ':'");
                    }
                    r.at++;
                    push_back(out.keys, move(key));
                }
                Value item{};
                if (!parse_value(r, item, depth + 1)) {
                    return false;
                }
                push_back(out.items, move(item));
                skip_space(r);
                if (next_is(r, ',')) {
                    r.at++;
                    continue;
                }
                if (next_is(r, close)) {
                    r.at++;
                    return true;
                }
                return fail(r, object ? "Expected ',' or '}'" : "Expected ',' or ']'");
            }
        }
        return fail(r, "Unexpected character");
    }

    static Expected<Value, AutoString8> parse(String8 text) {
        Reader r{.s = text};
        Value  v{};
        if (!parse_value(r, v, 0)) {
            return Unexpected{move(r.error)};
        }
        skip_space(r);
        if (r.at != r.s.length) {
            fail(r, "Unexpected trailing characters");
            return Unexpected{move(r.error)};
        }
        return v;
    }

    // ========================================================================
    // conversion
    // ========================================================================
    static const char* kind_name(Value::Kind k) {
        switch (k) {
            case Value::Kind::Null:
                return "null";
            case Value::Kind::Boolean:
                return "boolean";
            case Value::Kind::Number:
                return "number";
            case Value::Kind::String:
                return "string";
            case Value::Kind::Array:
                return "list";
            case Value::Kind::Object:
                return "map";
        }
        return "value";
    }

    static Term literal_term(Literal lit) {
        return Term{.value = move(lit)};
    }

    // A name as CQL reads an identifier: exact when double-quoted, otherwise lowercased.
    static AutoString8 identifier_of(String8 key) {
        if (key.length >= 2 && key.data[0] == '"' && key.data[key.length - 1] == '"') {
            return AutoString8(String8(key.data + 1, key.length - 2));
        }
        AutoString8 lowered = AutoString8(key);
        to_lowercase_inplace(lowered);
        return lowered;
    }

    static bool takes_fraction(type::Basic b) {
        return b == type::Basic::float_ || b == type::Basic::double_ || b == type::Basic::decimal;
    }

    using Converted = Expected<Term, AutoString8>;

    static Converted basic_term(const Value& v, type::Basic b, const type::Type& type) {
        AutoString8 type_text = to_str(type);
        if (type::is_text(b)) {
            if (v.kind != Value::Kind::String) {
                return Unexpected{AutoString8("Expected a UTF-8 string, but got a ") + kind_name(v.kind)};
            }
            return literal_term(Literal{.value = AutoString8(v.text)});
        }
        // an empty string is the type's empty value
        if (v.kind == Value::Kind::String && v.text.length == 0 && b != type::Basic::blob) {
            return Term{.value = ColumnValue{Empty{}}};
        }
        if (type::is_numeric(b)) {
            Optional<Literal> lit = v.kind == Value::Kind::Number || v.kind == Value::Kind::String ? parsers::parse_constant(v.text) : Optional<Literal>{};
            bool              ok  = lit && (type_matches_tag<S64>(lit->value) || type_matches_tag<VarInt>(lit->value) || (takes_fraction(b) && type_matches_tag<F64>(lit->value)));
            if (!ok) {
                AutoString8 shown = v.kind == Value::Kind::Number || v.kind == Value::Kind::String ? AutoString8(v.text) : AutoString8(kind_name(v.kind));
                return Unexpected{AutoString8("Unable to make ") + type_text + " from '" + shown + "'"};
            }
            return literal_term(move(*lit));
        }
        switch (b) {
            case type::Basic::boolean: {
                if (v.kind == Value::Kind::Boolean) {
                    return literal_term(Literal{.value = v.boolean});
                }
                AutoString8 lowered = AutoString8(v.text);
                to_lowercase_inplace(lowered);
                if (v.kind == Value::Kind::String && (lowered == String8("true") || lowered == String8("false"))) {
                    return literal_term(Literal{.value = lowered == String8("true")});
                }
                return Unexpected{AutoString8("Unable to make boolean from '") + v.text + "'"};
            }
            case type::Basic::blob:
            case type::Basic::hex: {
                Optional<Literal> lit = v.kind == Value::Kind::String ? parsers::parse_constant(v.text) : Optional<Literal>{};
                if (!lit || !type_matches_tag<Blob>(lit->value)) {
                    return Unexpected{AutoString8("Value '") + v.text + "' is not a valid blob representation"};
                }
                return literal_term(move(*lit));
            }
            case type::Basic::uuid:
            case type::Basic::timeuuid: {
                Optional<Literal> lit = v.kind == Value::Kind::String ? parsers::parse_constant(v.text) : Optional<Literal>{};
                if (!lit || !type_matches_tag<UUID>(lit->value)) {
                    return Unexpected{AutoString8("Unable to make ") + type_text + " from '" + v.text + "'"};
                }
                return literal_term(move(*lit));
            }
            case type::Basic::duration: {
                Optional<Literal> lit = v.kind == Value::Kind::String ? parsers::parse_constant(v.text) : Optional<Literal>{};
                if (!lit || !type_matches_tag<Duration>(lit->value)) {
                    return Unexpected{AutoString8("Unable to make duration from '") + v.text + "'"};
                }
                return literal_term(move(*lit));
            }
            case type::Basic::timestamp:
                if (v.kind == Value::Kind::Number) {
                    Optional<Literal> lit = parsers::parse_constant(v.text);
                    if (!lit || !type_matches_tag<S64>(lit->value)) {
                        return Unexpected{AutoString8("Unable to make timestamp from '") + v.text + "'"};
                    }
                    return literal_term(move(*lit));
                }
                [[fallthrough]];
            case type::Basic::date:
            case type::Basic::time:
            case type::Basic::inet:
                if (v.kind != Value::Kind::String && v.kind != Value::Kind::Number) {
                    return Unexpected{AutoString8("Expected a string representation of ") + type_text + ", but got a " + kind_name(v.kind)};
                }
                return literal_term(Literal{.value = AutoString8(v.text)});
            default:
                return Unexpected{AutoString8("Unsupported JSON type ") + type_text};
        }
    }

    static Converted term_from_value(const Value& v, const type::Type& type);

    // A collection may also be given as a string holding its JSON.
    static Converted term_from_nested_text(const Value& v, const type::Type& type, const char* expected) {
        if (v.kind != Value::Kind::String) {
            return Unexpected{AutoString8("Expected a ") + expected + ", but got a " + kind_name(v.kind)};
        }
        auto inner = parse(v.text);
        if (!inner || inner->kind == Value::Kind::String) {
            return Unexpected{AutoString8("Expected a ") + expected + ", but got a string"};
        }
        return term_from_value(*inner, type);
    }

    static Converted term_from_value(const Value& v, const type::Type& type) {
        if (v.kind == Value::Kind::Null) {
            return literal_term(Literal{.value = Null{}});
        }
        return visit(type.value, [&](const auto& t) -> Converted {
            using T = RemoveCVRef<decltype(t)>;
            if constexpr (SameAs<T, type::Basic>) {
                return basic_term(v, t, type);
            } else if constexpr (SameAs<T, type::List> || SameAs<T, type::Vector> || SameAs<T, type::Set> || SameAs<T, type::Tuple>) {
                const char* expected = SameAs<T, type::Tuple> ? "tuple" : SameAs<T, type::Set> ? "set"
                                                                                               : "list";
                if (v.kind != Value::Kind::Array) {
                    return term_from_nested_text(v, type, expected);
                }
                DynamicArray<Term> elements;
                for (U64 i = 0; i < v.items.length; i++) {
                    const type::Type* element = nullptr;
                    if constexpr (SameAs<T, type::Tuple>) {
                        if (i >= t.elements.length) {
                            return Unexpected{AutoString8("Tuple contains extra items (expected ") + to_str(S64(t.elements.length)) + ")"};
                        }
                        element = &t.elements[i];
                    } else if constexpr (SameAs<T, type::Set>) {
                        element = &t.key;
                    } else {
                        element = &t.element;
                    }
                    Converted c = term_from_value(v.items[i], *element);
                    if (!c) {
                        return c;
                    }
                    push_back(elements, move(*c));
                }
                if constexpr (SameAs<T, type::Tuple>) {
                    return Term{.value = TupleLiteral{.elements = move(elements)}};
                } else if constexpr (SameAs<T, type::Set>) {
                    return Term{.value = SetLiteral{.keys = move(elements)}};
                } else {
                    return Term{.value = ListOrVectorLiteral{.elements = move(elements)}};
                }
            } else if constexpr (SameAs<T, type::Map>) {
                if (v.kind != Value::Kind::Object) {
                    return term_from_nested_text(v, type, "map");
                }
                bool                           text_key = type::is_text(t.key);
                DynamicArray<Pair<Term, Term>> pairs;
                for (U64 i = 0; i < v.items.length; i++) {
                    // JSON keys are strings: a key of another type is its JSON text
                    Value key{.kind = Value::Kind::String, .text = AutoString8(v.keys[i])};
                    if (!text_key) {
                        auto parsed = parse(v.keys[i]);
                        if (parsed) {
                            key = move(*parsed);
                        }
                    }
                    Converted k = term_from_value(key, t.key);
                    if (!k) {
                        return k;
                    }
                    Converted value = term_from_value(v.items[i], t.value);
                    if (!value) {
                        return value;
                    }
                    push_back(pairs, Pair<Term, Term>{move(*k), move(*value)});
                }
                return Term{.value = MapLiteral{.key_values = move(pairs)}};
            } else {
                static_assert(SameAs<T, type::UdtRef>, "missing type case in term_from_value");
                if (v.kind != Value::Kind::Object) {
                    return term_from_nested_text(v, type, "map");
                }
                DynamicArray<Pair<AutoString8, Term>> fields;
                for (U64 i = 0; i < v.items.length; i++) {
                    AutoString8       name  = identifier_of(v.keys[i]);
                    const type::Type* field = nullptr;
                    for (U64 f = 0; f < t.udt->field_names.length; f++) {
                        field = t.udt->field_names[f] == String8(name) ? &t.udt->field_types[f] : field;
                    }
                    if (field == nullptr) {
                        return Unexpected{AutoString8("Unknown field '") + name + "' in value of user defined type " + t.udt->name};
                    }
                    Converted value = term_from_value(v.items[i], *field);
                    if (!value) {
                        return value;
                    }
                    push_back(fields, Pair<AutoString8, Term>{move(name), move(*value)});
                }
                return Term{.value = UdtLiteral{.identifier_values = move(fields)}};
            }
        });
    }

    Converted term_from_json(String8 text, const type::Type& type) {
        auto parsed = parse(text);
        if (!parsed) {
            return Unexpected{AutoString8("Could not decode JSON string '") + text + "': " + parsed.error()};
        }
        return term_from_value(*parsed, type);
    }

    Converted term_from_tuple_string(String8 text, const type::Type& tuple) {
        const type::Tuple&        t = get<type::Tuple>(tuple.value);
        DynamicArray<AutoString8> parts;
        AutoString8               part{""};
        for (U64 i = 0; i < text.length; i++) {
            if (text[i] == '\\' && i + 1 < text.length && (text[i + 1] == ':' || text[i + 1] == '@')) {
                part = part + String8(&text.c_str()[i + 1], 1);
                i++;
            } else if (text[i] == ':') {
                push_back(parts, move(part));
                part = AutoString8("");
            } else {
                part = part + String8(&text.c_str()[i], 1);
            }
        }
        push_back(parts, move(part));
        if (parts.length > t.elements.length) {
            AutoString8 printed = to_str(tuple);
            printed             = t.frozen ? move(printed) : AutoString8("frozen<") + printed + ">";
            return Unexpected{AutoString8("Invalid tuple literal: too many elements. Type ") + printed + " expects " + to_str(S64(t.elements.length)) + " but got " + to_str(S64(parts.length))};
        }
        DynamicArray<Term> elements;
        for (U64 i = 0; i < parts.length; i++) {
            if (parts[i] == String8("@")) {
                push_back(elements, literal_term(Literal{.value = Null{}}));
                continue;
            }
            if (!type_matches_tag<type::Basic>(t.elements[i].value)) {
                return Unexpected{AutoString8("Invalid tuple literal: component ") + to_str(S64(i)) + " of type " + to_str(t.elements[i]) + " has no string form"};
            }
            Converted c = basic_term(Value{.kind = Value::Kind::String, .text = move(parts[i])}, get<type::Basic>(t.elements[i].value), t.elements[i]);
            if (!c) {
                return c;
            }
            push_back(elements, move(*c));
        }
        return Term{.value = TupleLiteral{.elements = move(elements)}};
    }

    Expected<Insert::NamesValues, AutoString8> parse_inserted_object(String8 text, const schema::Table& table, bool missing_as_null) {
        auto parsed = parse(text);
        if (!parsed) {
            return Unexpected{AutoString8("Could not decode JSON string as a map: ") + parsed.error()};
        }
        const Value& object = *parsed;
        if (object.kind == Value::Kind::Null) {
            return Unexpected{AutoString8("Got null for INSERT JSON values")};
        }
        if (object.kind != Value::Kind::Object) {
            return Unexpected{AutoString8("Could not decode JSON string as a map: ") + text};
        }
        Insert::NamesValues out;
        DynamicArray<bool>  named;
        resize(named, table.cols.length);
        for (U64 i = 0; i < object.items.length; i++) {
            AutoString8   name = identifier_of(object.keys[i]);
            Optional<U64> ci   = schema::find_column(table, name);
            if (!ci || table.cols[*ci].dropped) {
                return Unexpected{AutoString8("JSON values map contains unrecognized column: ") + object.keys[i]};
            }
            Converted value = term_from_value(object.items[i], table.cols[*ci].type);
            if (!value) {
                return Unexpected{AutoString8("Error decoding JSON value for ") + table.cols[*ci].name + ": " + value.error()};
            }
            named[*ci] = true;
            push_back(out.names, ColumnName{.identifier = AutoString8(table.cols[*ci].name)});
            push_back(out.values, move(*value));
        }
        for (U64 ci = 0; ci < table.cols.length && missing_as_null; ci++) {
            const schema::Column& col = table.cols[ci];
            if (!named[ci] && !col.dropped && col.key_kind == schema::KeyKind::None) {
                push_back(out.names, ColumnName{.identifier = AutoString8(col.name)});
                push_back(out.values, literal_term(Literal{.value = Null{}}));
            }
        }
        return out;
    }

    // ========================================================================
    // writing
    // ========================================================================
    AutoString8 quote(String8 s) {
        AutoString8 out = AutoString8("\"");
        for (U64 i = 0; i < s.length; i++) {
            U8 c = U8(s.data[i]);
            if (c == '"' || c == '\\') {
                out = out + (c == '"' ? "\\\"" : "\\\\");
            } else if (c == '\n') {
                out = out + "\\n";
            } else if (c == '\r') {
                out = out + "\\r";
            } else if (c == '\t') {
                out = out + "\\t";
            } else if (c < 0x20) {
                char escaped[8];
                int  n = snprintf(escaped, sizeof(escaped), "\\u%04x", unsigned(c));
                out    = out + String8(escaped, U64(n));
            } else {
                out = out + String8(s.data + i, 1);
            }
        }
        return out + "\"";
    }

    AutoString8 column_key(String8 name) {
        bool lower = true;
        for (U64 i = 0; i < name.length; i++) {
            lower = lower && !(name.data[i] >= 'A' && name.data[i] <= 'Z');
        }
        return lower ? AutoString8(name) : AutoString8("\"") + name + "\"";
    }

    static AutoString8 basic_json(const ColumnValue& v, type::Basic t) {
        switch (t) {
            case type::Basic::tinyint:
            case type::Basic::smallint:
            case type::Basic::int_:
            case type::Basic::bigint:
            case type::Basic::counter:
            case type::Basic::varint:
            case type::Basic::decimal:
            case type::Basic::boolean:
                return value_text(v, t);
            case type::Basic::float_:
            case type::Basic::double_: {
                // JSON has no NaN or infinities
                F64 f = t == type::Basic::float_ ? F64(get<F32>(v)) : get<F64>(v);
                return isnan(f) || isinf(f) ? AutoString8("null") : value_text(v, t);
            }
            case type::Basic::timestamp:
                return quote(timestamp_text(get<S64>(v), " "));
            default:
                return quote(value_text(v, t));
        }
    }

    AutoString8 to_json(const ColumnValue& v, const type::Type& t) {
        if (type_matches_tag<Null>(v)) {
            return AutoString8("null");
        }
        if (type_matches_tag<Empty>(v)) {
            return AutoString8("\"\"");
        }
        return visit(t.value, [&](const auto& ty) -> AutoString8 {
            using T = RemoveCVRef<decltype(ty)>;
            AutoString8 out{};
            auto        join = [&](String8 item) {
                out = out + (out.length > 1 ? ", " : "") + item;
            };
            if constexpr (SameAs<T, type::Basic>) {
                return basic_json(v, ty);
            } else if constexpr (SameAs<T, type::List> || SameAs<T, type::Vector>) {
                out = AutoString8("[");
                for (const auto& e : get<DynamicArray<NestedColumnValue>>(v)) {
                    join(to_json(e.value, ty.element));
                }
                return out + "]";
            } else if constexpr (SameAs<T, type::Set>) {
                out = AutoString8("[");
                for (const auto* e : sorted_set_elements(get<DynamicSet<NestedColumnValue>>(v), ty.key)) {
                    join(to_json(e->value, ty.key));
                }
                return out + "]";
            } else if constexpr (SameAs<T, type::Map>) {
                // JSON keys are strings, so a key that is not text is its JSON text, quoted
                bool text_key = type::is_text(ty.key);
                out           = AutoString8("{");
                for (const auto* e : sorted_map_entries(get<DynamicMap<NestedColumnValue, NestedColumnValue>>(v), ty.key)) {
                    AutoString8 key = text_key ? quote(get<AutoString8>(e->first.value)) : quote(to_json(e->first.value, ty.key));
                    join(key + ": " + to_json(e->second.value, ty.value));
                }
                return out + "}";
            } else if constexpr (SameAs<T, type::Tuple>) {
                const auto& items = get<DynamicArray<NestedColumnValue>>(v);
                out               = AutoString8("[");
                for (U64 i = 0; i < ty.elements.length; i++) {
                    join(i < items.length ? to_json(items[i].value, ty.elements[i]) : AutoString8("null"));
                }
                return out + "]";
            } else {
                static_assert(SameAs<T, type::UdtRef>, "missing type case in to_json");
                const auto& fields = get<DynamicArray<NestedColumnValue>>(v);
                out                = AutoString8("{");
                for (U64 i = 0; i < ty.udt->field_names.length; i++) {
                    AutoString8 value = i < fields.length ? to_json(fields[i].value, ty.udt->field_types[i]) : AutoString8("null");
                    join(quote(column_key(ty.udt->field_names[i])) + ": " + value);
                }
                return out + "}";
            }
        });
    }
}
