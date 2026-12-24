module cql.language.recorded_text;

import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;
import plexdb.tagged_union;

namespace cql {
    static bool sets_password(const DynamicArray<RoleOption>& options) {
        for (const RoleOption& option : options) {
            if (option.kind == RoleOption::Kind::Password || option.kind == RoleOption::Kind::HashedPassword) {
                return true;
            }
        }
        return false;
    }

    // @note a mistyped role statement has a password too
    static bool may_set_password(const Statement* parsed) {
        if (parsed == nullptr) {
            return true;
        }
        if (type_matches_tag<CreateRole>(parsed->value)) {
            return sets_password(get<CreateRole>(parsed->value).options);
        }
        return type_matches_tag<AlterRole>(parsed->value) && sets_password(get<AlterRole>(parsed->value).options);
    }

    AutoString8 recorded_text(String8 query, const Statement* parsed) {
        const String8 password = "password";
        if (!may_set_password(parsed)) {
            return AutoString8(query);
        }
        AutoString8 lowercase(query);
        to_lowercase_inplace(lowercase);
        Optional<U64> at = find(String8(lowercase), password);
        if (!at) {
            return AutoString8(query);
        }
        return AutoString8(String8(query.data, *at + password.length)) + " *******";
    }
}
