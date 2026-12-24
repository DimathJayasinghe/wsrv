// SPDX-License-Identifier: Apache-2.0
// The client address behind a reverse proxy (ADR-0029, EC-N21): which header entry is the client,
// when a header is believed at all, and that anything odd falls back to "no answer" (the caller
// then uses the proxy's own address, so the limits only get stricter). Pure functions, no sockets.
#include "server/client_ip.hpp"

#include "net/endpoint.hpp"

#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

namespace {

using wsrv::client_address;
using wsrv::Endpoint;
using wsrv::ForwardedStyle;
using wsrv::IpNet;
using wsrv::is_trusted_proxy;
using wsrv::parse_ip_net;

Endpoint at(std::string_view ip) {
    auto parsed = wsrv::parse_endpoint(ip, 0);
    EXPECT_TRUE(parsed.has_value()) << ip;
    return *parsed;
}

std::vector<IpNet> nets(std::initializer_list<std::string_view> texts) {
    std::vector<IpNet> out;
    for (const std::string_view text : texts) {
        auto net = parse_ip_net(text);
        EXPECT_TRUE(net.has_value()) << text;
        out.push_back(*net);
    }
    return out;
}

/// The answer of a list header (X-Forwarded-For) as text, or "none".
std::string list_answer(const std::vector<IpNet>& trusted, std::vector<std::string_view> lines) {
    const auto client = client_address(trusted, ForwardedStyle::List, lines);
    return client ? wsrv::format_endpoint(*client) : "none";
}

TEST(ClientIpNet, ParsesAddressesAndRanges) {
    EXPECT_TRUE(parse_ip_net("10.0.0.0/8").has_value());
    EXPECT_TRUE(parse_ip_net("192.168.1.5").has_value());  // a single host: /32
    EXPECT_TRUE(parse_ip_net("::1").has_value());
    EXPECT_TRUE(parse_ip_net("fd00::/8").has_value());
    EXPECT_TRUE(
        parse_ip_net("0.0.0.0/0").has_value());  // everyone: allowed, but the operator wrote it
}

TEST(ClientIpNet, RefusesWhatIsNotAnAddressOrRange) {
    for (const std::string_view bad : {"",
                                       "/",
                                       "10.0.0.0/",
                                       "10.0.0.0/33",
                                       "10.0.0.0/-1",
                                       "10.0.0.0/08x",
                                       "::1/129",
                                       "localhost",
                                       "10.0.0.0/8/8",
                                       " 10.0.0.1",
                                       "10.0.0.1 ",
                                       "10.0.0.256",
                                       "[::1]",
                                       "1.2.3.4:80",
                                       "fe80::1%eth0"}) {
        EXPECT_FALSE(parse_ip_net(bad).has_value()) << "'" << bad << "'";
    }
}

TEST(ClientIpNet, MatchesByPrefix) {
    const auto trusted = nets({"10.0.0.0/8", "192.168.1.5", "fd00::/8"});
    EXPECT_TRUE(is_trusted_proxy(trusted, at("10.1.2.3")));
    EXPECT_TRUE(is_trusted_proxy(trusted, at("10.255.255.255")));
    EXPECT_FALSE(is_trusted_proxy(trusted, at("11.0.0.1")));
    EXPECT_TRUE(is_trusted_proxy(trusted, at("192.168.1.5")));
    EXPECT_FALSE(is_trusted_proxy(trusted, at("192.168.1.6")));
    EXPECT_TRUE(is_trusted_proxy(trusted, at("fd12::1")));
    EXPECT_FALSE(is_trusted_proxy(trusted, at("fe80::1")));
    EXPECT_FALSE(is_trusted_proxy({}, at("10.1.2.3"))) << "an empty list trusts nobody";
}

TEST(ClientIpNet, AnIpv4MappedAddressIsTheSameHost) {
    const auto trusted = nets({"10.0.0.0/8"});
    EXPECT_TRUE(is_trusted_proxy(trusted, at("::ffff:10.1.2.3")))
        << "a dual-stack listener shows IPv4 peers like this";
    const auto mapped = nets({"::ffff:10.0.0.0/104"});
    EXPECT_TRUE(is_trusted_proxy(mapped, at("10.9.9.9")));
}

TEST(ClientIpList, TheRightmostUntrustedEntryIsTheClient) {
    const auto trusted = nets({"10.0.0.0/8"});
    EXPECT_EQ("203.0.113.7:0", list_answer(trusted, {"203.0.113.7"}));
    EXPECT_EQ("203.0.113.7:0", list_answer(trusted, {"203.0.113.7, 10.0.0.2"}))
        << "the second hop is ours";
    EXPECT_EQ("203.0.113.7:0", list_answer(trusted, {"203.0.113.7, 10.0.0.2, 10.0.0.3"}));
}

TEST(ClientIpList, WhatLiesLeftOfTheClientIsNeverUsed) {
    const auto trusted = nets({"10.0.0.0/8"});
    // A client may put anything in front of the entry our proxy appended.
    EXPECT_EQ("203.0.113.7:0", list_answer(trusted, {"1.1.1.1, 2.2.2.2, 203.0.113.7"}));
    EXPECT_EQ("203.0.113.7:0", list_answer(trusted, {"10.0.0.99, 203.0.113.7"}))
        << "a forged 'trusted' entry on the left";
}

TEST(ClientIpList, WhenEveryHopIsTrustedTheLeftmostIsTheClient) {
    const auto trusted = nets({"10.0.0.0/8"});
    EXPECT_EQ("10.0.0.5:0", list_answer(trusted, {"10.0.0.5, 10.0.0.2"}));
    EXPECT_EQ("10.0.0.5:0", list_answer(trusted, {"10.0.0.5"}));
}

TEST(ClientIpList, SeveralHeaderLinesAreOneListInOrder) {
    const auto trusted = nets({"10.0.0.0/8"});
    EXPECT_EQ("203.0.113.7:0", list_answer(trusted, {"203.0.113.7", "10.0.0.2"}));
    EXPECT_EQ("10.0.0.2:0", list_answer(trusted, {"10.0.0.2", "10.0.0.3"}));
}

TEST(ClientIpList, AcceptsPortsBracketsAndIpv6) {
    const auto trusted = nets({"10.0.0.0/8"});
    EXPECT_EQ("203.0.113.7:0", list_answer(trusted, {"203.0.113.7:51234"}));
    EXPECT_EQ("[2001:db8::1]:0", list_answer(trusted, {"2001:db8::1"}));
    EXPECT_EQ("[2001:db8::1]:0", list_answer(trusted, {"[2001:db8::1]"}));
    EXPECT_EQ("[2001:db8::1]:0", list_answer(trusted, {"[2001:db8::1]:443"}));
    EXPECT_EQ("203.0.113.7:0", list_answer(trusted, {"  203.0.113.7  ,\t10.0.0.2 "}))
        << "optional whitespace around entries";
}

TEST(ClientIpList, AnythingUnusableGivesNoAnswer) {
    const auto trusted = nets({"10.0.0.0/8"});
    for (const std::string_view bad : {"",
                                       " ",
                                       ",",
                                       "unknown",
                                       "203.0.113.7, unknown",
                                       "203.0.113.256",
                                       "203.0.113.7:",
                                       "203.0.113.7:abc",
                                       "203.0.113.7:99999999",
                                       "[::1",
                                       "[::1]x",
                                       "fe80::1%eth0",
                                       "203.0.113.7;evil",
                                       "_hidden",
                                       "203.0.113.7,,10.0.0.2"}) {
        EXPECT_EQ("none", list_answer(trusted, {bad})) << "'" << bad << "'";
    }
    EXPECT_EQ("none", list_answer(trusted, {})) << "no header at all";
}

TEST(ClientIpList, TheListIsBounded) {
    const auto trusted = nets({"10.0.0.0/8"});
    std::string many;
    for (int i = 0; i < 33; ++i) {
        many += (i == 0 ? "" : ", ") + std::string{"10.0.0."} + std::to_string(i + 1);
    }
    EXPECT_EQ("none", list_answer(trusted, {many})) << "33 entries are too many";
    std::string ok;
    for (int i = 0; i < 32; ++i) {
        ok += (i == 0 ? "" : ", ") + std::string{"10.0.0."} + std::to_string(i + 1);
    }
    EXPECT_EQ("10.0.0.1:0", list_answer(trusted, {ok})) << "32 are the limit";
    EXPECT_EQ("none", list_answer(trusted, {std::string(2000, ' ') + "203.0.113.7"}))
        << "a value over 1 KiB";
    // The byte cap counts every line together: 1024 bytes in all are read, 1025 are not.
    const std::string proxy = "10.0.0.2";
    const std::string at_cap = std::string(1024 - proxy.size() - 11, ' ') + "203.0.113.7";
    const std::string over_cap = " " + at_cap;
    EXPECT_EQ("203.0.113.7:0", list_answer(trusted, {at_cap, proxy})) << "1024 bytes";
    EXPECT_EQ("none", list_answer(trusted, {over_cap, proxy})) << "1025 bytes";
}

TEST(ClientIpSingle, TheOneValueIsTheClient) {
    const auto trusted = nets({"10.0.0.0/8"});
    const std::vector<std::string_view> one{"203.0.113.7"};
    const auto client = client_address(trusted, ForwardedStyle::Single, one);
    ASSERT_TRUE(client.has_value());
    EXPECT_EQ("203.0.113.7:0", wsrv::format_endpoint(*client));
}

TEST(ClientIpSingle, NotOneValueOrNotAnAddressGivesNoAnswer) {
    const auto trusted = nets({"10.0.0.0/8"});
    const std::vector<std::string_view> two{"203.0.113.7", "198.51.100.1"};
    const std::vector<std::string_view> none{};
    const std::vector<std::string_view> list_like{"203.0.113.7, 198.51.100.1"};
    const std::vector<std::string_view> junk{"junk"};
    EXPECT_FALSE(client_address(trusted, ForwardedStyle::Single, two).has_value());
    EXPECT_FALSE(client_address(trusted, ForwardedStyle::Single, none).has_value());
    EXPECT_FALSE(client_address(trusted, ForwardedStyle::Single, list_like).has_value());
    EXPECT_FALSE(client_address(trusted, ForwardedStyle::Single, junk).has_value());
}

TEST(ClientIpHeader, ListSemanticsAreForXForwardedForOnly) {
    EXPECT_EQ(ForwardedStyle::List, wsrv::forwarded_style("X-Forwarded-For"));
    EXPECT_EQ(ForwardedStyle::List, wsrv::forwarded_style("x-forwarded-for"));
    EXPECT_EQ(ForwardedStyle::Single, wsrv::forwarded_style("X-Real-IP"));
    EXPECT_EQ(ForwardedStyle::Single, wsrv::forwarded_style("CF-Connecting-IP"));
    EXPECT_EQ(ForwardedStyle::Forwarded, wsrv::forwarded_style("Forwarded"));
    EXPECT_EQ(ForwardedStyle::Forwarded, wsrv::forwarded_style("forwarded"));
}

// ---- Forwarded (RFC 7239, ADR-0029 amendment A1) ----

std::string forwarded_answer(const std::vector<IpNet>& trusted,
                             std::vector<std::string_view> lines) {
    const auto client = client_address(trusted, ForwardedStyle::Forwarded, lines);
    return client ? wsrv::format_endpoint(*client) : "none";
}

TEST(ClientIpForwarded, TheExamplesOfTheRfc) {
    const std::vector<IpNet> nobody;
    // Section 4.
    EXPECT_EQ("192.0.2.60:0",
              forwarded_answer(nobody, {"for=192.0.2.60;proto=http;by=203.0.113.43"}));
    EXPECT_EQ("[2001:db8:cafe::17]:0",
              forwarded_answer(nobody, {R"(For="[2001:db8:cafe::17]:4711")"}));
    EXPECT_EQ("198.51.100.17:0", forwarded_answer(nobody, {"for=192.0.2.43, for=198.51.100.17"}));
    EXPECT_EQ("192.0.2.43:0",
              forwarded_answer(nets({"198.51.100.17"}), {"for=192.0.2.43, for=198.51.100.17"}));
    // Section 6: an IPv4 address with a port is quoted.
    EXPECT_EQ("192.0.2.43:0", forwarded_answer(nobody, {R"(for="192.0.2.43:47011")"}));
    // Section 7.4: what X-Forwarded-For: 192.0.2.43, 2001:db8:cafe::17 becomes.
    EXPECT_EQ("[2001:db8:cafe::17]:0",
              forwarded_answer(nobody, {R"(for=192.0.2.43, for="[2001:db8:cafe::17]")"}));
    // Section 7.5.
    EXPECT_EQ(
        "198.51.100.17:0",
        forwarded_answer(
            nobody,
            {"for=192.0.2.43, for=198.51.100.17;by=203.0.113.60;proto=http;host=example.com"}));
}

TEST(ClientIpForwarded, ANodeThatNamesNoAddressGivesNoAnswer) {
    const std::vector<IpNet> nobody;
    for (const std::string_view line : {
             R"(for="_gazonk")",                                         // section 4
             "for=_hidden, for=_SEVKISEK",                               // section 6.3
             R"(for=192.0.2.43,for="[2001:db8:cafe::17]",for=unknown)",  // section 7.1
             R"(for="192.0.2.43:_port")",                                // an obfuscated port
             R"(for="192.0.2.43:65536")",
             R"(for="2001:db8::1")",  // IPv6 without brackets
             R"(for=" 192.0.2.43")",  // whitespace is not part of a node
             "for=192.0.2.43:47011",  // a port must be quoted
             "for=[2001:db8::1]",     // IPv6 must be quoted
             R"(for="")",
         }) {
        EXPECT_EQ("none", forwarded_answer(nobody, {line})) << line;
    }
}

TEST(ClientIpForwarded, TheWalkSkipsOurProxiesAndStopsAtTheClient) {
    const auto trusted = nets({"10.0.0.0/8"});
    EXPECT_EQ("203.0.113.7:0",
              forwarded_answer(trusted, {"for=203.0.113.7, for=10.0.0.3, for=10.0.0.2"}));
    EXPECT_EQ("203.0.113.7:0",
              forwarded_answer(trusted, {"for=203.0.113.7", "for=10.0.0.2"}));  // two lines
    EXPECT_EQ("10.0.0.3:0", forwarded_answer(trusted, {"For=10.0.0.3, FOR=10.0.0.2"}))
        << "all trusted: the leftmost";
    // What a client writes left of the client is never read, however broken.
    EXPECT_EQ("203.0.113.7:0", forwarded_answer(trusted, {"junk junk, for=203.0.113.7"}));
    EXPECT_EQ("203.0.113.7:0",
              forwarded_answer(trusted, {R"(for=6.6.6.6;by="a,b", for=203.0.113.7)"}));
    EXPECT_EQ("203.0.113.7:0", forwarded_answer(trusted, {R"(for="x)", "for=203.0.113.7"}))
        << "a quote left open stays on its own line";
}

// The attacks of ADR-0029 amendment A1, point 3 and 4: written to fail first.
TEST(ClientIpForwarded, AnElementTheWalkReachesWithoutAnAddressIsNeverSkipped) {
    const auto trusted = nets({"10.0.0.0/8"});
    // Our proxy wrote an element without `for`: stepping past it would believe the client's own.
    EXPECT_EQ("none", forwarded_answer(trusted, {"for=6.6.6.6, proto=https"}));
    EXPECT_EQ("none", forwarded_answer(trusted, {"for=6.6.6.6,"}));
    EXPECT_EQ("none", forwarded_answer(trusted, {"for=6.6.6.6,,for=10.0.0.2"}));
    EXPECT_EQ("none", forwarded_answer(trusted, {"for=6.6.6.6, for=unknown"}));
    EXPECT_EQ("none", forwarded_answer(trusted, {"for=6.6.6.6, for=10.0.0.2;for=10.0.0.3"}))
        << "for twice in one element";
    EXPECT_EQ("none", forwarded_answer(trusted, {"for=6.6.6.6, for=10.0.0.2; proto=http"}))
        << "whitespace inside an element";
}

TEST(ClientIpForwarded, AQuoteTheClientOpensCannotSteerTheAnswer) {
    const auto trusted = nets({"10.0.0.0/8"});
    // The proxy appended ", for=203.0.113.7" (or a quoted IPv6) to the client's own line.
    EXPECT_EQ("none", forwarded_answer(trusted, {R"(for="x, for=203.0.113.7)"}));
    EXPECT_EQ("none", forwarded_answer(trusted, {R"(for="x, for="[2001:db8::7]")"}));
    EXPECT_EQ("none", forwarded_answer(trusted, {R"(for=6.6.6.6;by="x\, for=203.0.113.7)"}));
}

TEST(ClientIpForwarded, TheCapsCountElements) {
    const auto trusted = nets({"10.0.0.0/8"});
    std::string many;
    for (int i = 0; i < 33; ++i) {
        many += (i == 0 ? "" : ", ") + std::string{"for=10.0.0."} + std::to_string(i + 1);
    }
    EXPECT_EQ("none", forwarded_answer(trusted, {many})) << "33 elements are too many";
    const std::string ok = many.substr(0, many.rfind(','));
    EXPECT_EQ("10.0.0.1:0", forwarded_answer(trusted, {ok})) << "32 are the limit";
    const std::string proxy = "for=10.0.0.2";  // 12 bytes; the client's element is 15
    const std::string at_cap = std::string(1024 - proxy.size() - 15, ' ') + "for=203.0.113.7";
    EXPECT_EQ("203.0.113.7:0", forwarded_answer(trusted, {at_cap, proxy})) << "1024 bytes";
    EXPECT_EQ("none", forwarded_answer(trusted, {" " + at_cap, proxy})) << "1025 bytes";
    EXPECT_EQ("none", forwarded_answer(trusted, {})) << "no header at all";
}

}  // namespace
