export module plexdb.net.ipv4;

import plexdb.base;
import plexdb.os;

export namespace plexdb::net {
    // Parses a dotted-quad address such as "127.0.0.1".
    Optional<os::IPv4Address> parse_ipv4(String8 text);
}
