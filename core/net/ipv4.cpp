module plexdb.net.ipv4;

import plexdb.base;
import plexdb.os;

namespace plexdb::net {
    Optional<os::IPv4Address> parse_ipv4(String8 text) {
        constexpr U64   MAX_OCTET_DIGITS = 3;
        os::IPv4Address address{};
        U64             pos = 0;
        for (U64 octet = 0; octet < 4; octet++) {
            if (octet > 0 && (pos == text.length || text[pos++] != '.')) {
                return {};
            }
            U32 value = 0;
            U64 start = pos;
            for (; pos < text.length && text[pos] >= '0' && text[pos] <= '9' && pos - start < MAX_OCTET_DIGITS; pos++) {
                value = value * 10 + U32(text[pos] - '0');
            }
            if (pos == start || value > MAX_U8) {
                return {};
            }
            address.octets[octet] = U8(value);
        }
        return pos == text.length ? Optional<os::IPv4Address>{address} : Optional<os::IPv4Address>{};
    }
}
