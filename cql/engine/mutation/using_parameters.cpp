module cql.engine.mutation.using_parameters;

import plexdb.tagged_union;

namespace cql::engine {
    constexpr S64 MAX_TTL_SECONDS = 20_s64 * 365_s64 * 24_s64 * 60_s64 * 60_s64;

    // The parameter's value; empty when it is absent or bound to unset.
    static Optional<S64> parameter(const UsingParameters& params, UpdateParameter::Kind kind) {
        for (const UpdateParameter& p : params) {
            if (p.kind == kind && type_matches_tag<S64>(p.value)) {
                return get<S64>(p.value);
            }
        }
        return {};
    }

    bool has_timestamp(const UsingParameters& params) {
        for (const UpdateParameter& p : params) {
            if (p.kind == UpdateParameter::Kind::TIMESTAMP) {
                return true;
            }
        }
        return false;
    }

    Optional<AutoString8> ttl_error(const UsingParameters& params) {
        Optional<S64> seconds = parameter(params, UpdateParameter::Kind::TTL);
        if (seconds && *seconds < 0) {
            return AutoString8("A TTL must be greater or equal to 0");
        }
        if (seconds && *seconds > MAX_TTL_SECONDS) {
            return AutoString8("ttl is too large.");
        }
        return {};
    }

    Optional<AutoString8> timestamp_error(const schema::Table& tbl, const UsingParameters& params) {
        if (schema::has_counters(tbl) && has_timestamp(params)) {
            return AutoString8("Cannot provide custom timestamp for counter updates");
        }
        Optional<S64> timestamp = parameter(params, UpdateParameter::Kind::TIMESTAMP);
        if (timestamp && *timestamp == cells::NO_TIMESTAMP) {
            return AutoString8("Out of bound timestamp, must be greater than -9223372036854775808");
        }
        return {};
    }

    CellStamp cell_stamp(const UsingParameters& params, S64 default_ttl_ms, WriteTime time) {
        Optional<S64> seconds   = parameter(params, UpdateParameter::Kind::TTL);
        Optional<S64> timestamp = parameter(params, UpdateParameter::Kind::TIMESTAMP);
        S64           ttl_ms    = seconds ? *seconds * 1000 : default_ttl_ms;
        return CellStamp{
            .ts_us     = timestamp ? *timestamp : time.timestamp_us,
            .now_ms    = time.now_ms,
            .expiry_ms = ttl_ms > 0 ? time.now_ms + ttl_ms : 0,
        };
    }

    cells::CellHeader stamped_cell(const CellStamp& stamp, bool is_null) {
        return is_null ? cells::tombstone_cell(stamp.ts_us, stamp.now_ms) : cells::live_cell(stamp.ts_us, stamp.expiry_ms);
    }

    cells::Deletion stamped_deletion(const CellStamp& stamp) {
        return cells::Deletion{.ts_us = stamp.ts_us, .deleted_at_ms = stamp.now_ms};
    }
}
