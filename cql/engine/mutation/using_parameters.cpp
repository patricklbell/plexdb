module cql.engine.mutation.using_parameters;

import plexdb.tagged_union;

import cql.engine.plan.values;

namespace cql::engine {
    constexpr S64 MAX_TTL_SECONDS = 20_s64 * 365_s64 * 24_s64 * 60_s64 * 60_s64;

    static bool is_null_or_unset(const Evaluated& value) {
        return is_null(value) || is_unset(value);
    }

    bool has_timestamp(const UsingParameters& params) {
        for (const UpdateParameter& p : params) {
            if (p.kind == UpdateParameter::Kind::TIMESTAMP) {
                return true;
            }
        }
        return false;
    }

    Expected<WriteParameters, AutoString8> bind_parameters(const UsingParameters& params, const EvalContext& ctx) {
        WriteParameters bound;
        for (const UpdateParameter& p : params) {
            const bool is_ttl = p.kind == UpdateParameter::Kind::TTL;
            // @note a null or unset TTL means none, not the table's default
            if (is_ttl && type_matches_tag<BindMarker>(p.value) && is_null_or_unset(evaluate(Term{.value = get<BindMarker>(p.value)}, ctx))) {
                bound.ttl_seconds = 0;
                continue;
            }
            auto value = planner::bind_integer(p.value, is_ttl ? "[ttl]" : "[timestamp]", ctx);
            if (!value) {
                return Unexpected<AutoString8>{move(value.error())};
            }
            (is_ttl ? bound.ttl_seconds : bound.timestamp_us) = *value;
        }
        return bound;
    }

    Optional<AutoString8> parameters_error(const schema::Table& tbl, const WriteParameters& params) {
        if (params.ttl_seconds && *params.ttl_seconds < 0) {
            return "A TTL must be greater or equal to 0"_as;
        }
        if (params.ttl_seconds && *params.ttl_seconds > MAX_TTL_SECONDS) {
            return "ttl is too large."_as;
        }
        if (params.ttl_seconds && schema::has_counters(tbl)) {
            return "Cannot provide custom TTL for counter updates"_as;
        }
        if (params.timestamp_us && *params.timestamp_us == cells::NO_TIMESTAMP) {
            return "Out of bound timestamp, must be greater than -9223372036854775808"_as;
        }
        return {};
    }

    CellStamp cell_stamp(const WriteParameters& params, S64 default_ttl_ms, WriteTime time) {
        S64 ttl_ms = params.ttl_seconds ? *params.ttl_seconds * 1000 : default_ttl_ms;
        return CellStamp{
            .ts_us     = params.timestamp_us ? *params.timestamp_us : time.timestamp_us,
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
