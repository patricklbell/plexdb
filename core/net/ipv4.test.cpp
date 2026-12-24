#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

import plexdb.base;
import plexdb.os;
import plexdb.net.ipv4;

using namespace plexdb;

TEST_CASE("parse_ipv4 reads the octets most significant first", "[plexdb.net.ipv4]") {
    CHECK(net::parse_ipv4("10.0.255.1") == Optional<os::IPv4Address>{{.octets = {10, 0, 255, 1}}});
}

TEST_CASE("parse_ipv4 rejects anything but four octets", "[plexdb.net.ipv4]") {
    String8 text = GENERATE(as<String8>{}, "", "1.2.3", "1.2.3.", "1.2.3.4.5", "1..2.3", "256.0.0.1", "1.2.3.0004", "1.2.3.4 ", "localhost");
    INFO(AutoString8(text).c_str);
    CHECK_FALSE(net::parse_ipv4(text));
}
