// SPDX-License-Identifier: Apache-2.0
// ADR-0045: the PROXY protocol header (HAProxy, "The PROXY protocol, Versions 1 & 2", the *spec*).
// The parser decides from the bytes alone whether a connection begins with a valid header, how
// long it is, and which client it names. Each "Invalid" case below is one way a looser reading
// would let a peer choose an address, or make the server wait for bytes that can never complete a
// header; each "NeedMore" case is a header split across TCP segments, which must not be refused.
#include "http/proxy_header.hpp"

#include "base/bytes.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

using wsrv::kMaxProxyHeaderBytes;
using wsrv::kMaxProxyV1Bytes;
using wsrv::parse_proxy_header;
using wsrv::ProxyHeaderResult;
using wsrv::ProxyHeaderStatus;
using wsrv::ProxySource;

using Bytes = std::vector<std::uint8_t>;

ProxyHeaderResult parse(std::string_view text) {
    return parse_proxy_header(wsrv::as_bytes(text));
}

ProxyHeaderResult parse(const Bytes& bytes) {
    return parse_proxy_header(std::as_bytes(std::span{bytes}));
}

std::array<std::uint8_t, 16> v4(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
    return {a, b, c, d};
}

// ---- version 1 (spec section 2.1) ---------------------------------------------------------------

TEST(ProxyHeaderV1, ATcp4LineNamesTheSourceAddressAndPort) {
    const std::string line = "PROXY TCP4 203.0.113.7 192.0.2.10 56324 443\r\n";
    const ProxyHeaderResult r = parse(line);
    ASSERT_EQ(r.status, ProxyHeaderStatus::Complete) << r.reason;
    EXPECT_EQ(r.length, line.size());
    EXPECT_EQ(r.source.kind, ProxySource::Kind::V4);
    EXPECT_EQ(r.source.address, v4(203, 0, 113, 7));
    EXPECT_EQ(r.source.port, 56324);
}

TEST(ProxyHeaderV1, ATcp6LineNamesTheSourceAddressAndPort) {
    const ProxyHeaderResult r = parse("PROXY TCP6 2001:db8::1 2001:db8::2 4000 443\r\n");
    ASSERT_EQ(r.status, ProxyHeaderStatus::Complete) << r.reason;
    EXPECT_EQ(r.source.kind, ProxySource::Kind::V6);
    const std::array<std::uint8_t, 16> expected{
        0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    EXPECT_EQ(r.source.address, expected);
    EXPECT_EQ(r.source.port, 4000);
}

TEST(ProxyHeaderV1, AnIpv4MappedTcp6AddressIsAccepted) {
    // inet_ntop, which senders use, writes a mapped address with a dotted tail.
    const ProxyHeaderResult r = parse("PROXY TCP6 ::ffff:198.51.100.4 ::1 1 2\r\n");
    ASSERT_EQ(r.status, ProxyHeaderStatus::Complete) << r.reason;
    EXPECT_EQ(r.source.kind, ProxySource::Kind::V6);
    const std::array<std::uint8_t, 16> expected{
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 198, 51, 100, 4};
    EXPECT_EQ(r.source.address, expected);
}

TEST(ProxyHeaderV1, FullAndUpperCaseIpv6GroupsAreAccepted) {
    const ProxyHeaderResult r = parse(
        "PROXY TCP6 FFFF:0:0:0:0:0:0:ABCD 0000:0000:0000:0000:0000:0000:0000:0001 65535 0\r\n");
    ASSERT_EQ(r.status, ProxyHeaderStatus::Complete) << r.reason;
    EXPECT_EQ(r.source.address[0], 0xff);
    EXPECT_EQ(r.source.address[15], 0xcd);
    EXPECT_EQ(r.source.port, 65535);
}

TEST(ProxyHeaderV1, UnknownKeepsTheTcpPeerAndIgnoresTheRestOfTheLine) {
    const ProxyHeaderResult shortest = parse("PROXY UNKNOWN\r\n");
    ASSERT_EQ(shortest.status, ProxyHeaderStatus::Complete) << shortest.reason;
    EXPECT_EQ(shortest.length, 15U);
    EXPECT_EQ(shortest.source.kind, ProxySource::Kind::Local);

    const ProxyHeaderResult with_text = parse("PROXY UNKNOWN anything goes here \x01 \r\n");
    ASSERT_EQ(with_text.status, ProxyHeaderStatus::Complete) << with_text.reason;
    EXPECT_EQ(with_text.source.kind, ProxySource::Kind::Local);
}

TEST(ProxyHeaderV1, TheBytesAfterTheLineAreNotPartOfTheHeader) {
    const std::string line = "PROXY TCP4 1.2.3.4 5.6.7.8 1 2\r\n";
    const ProxyHeaderResult r = parse(line + "GET / HTTP/1.1\r\n");
    ASSERT_EQ(r.status, ProxyHeaderStatus::Complete);
    EXPECT_EQ(r.length, line.size());
}

TEST(ProxyHeaderV1, EveryPrefixOfAValidLineNeedsMore) {
    const std::string line = "PROXY TCP6 2001:db8::1 2001:db8::2 4000 443\r\n";
    for (std::size_t n = 0; n < line.size(); ++n) {
        EXPECT_EQ(parse(std::string_view{line}.substr(0, n)).status, ProxyHeaderStatus::NeedMore)
            << "prefix of " << n << " bytes";
    }
}

TEST(ProxyHeaderV1, ALineOfExactlyTheLimitIsAcceptedAndOneByteMoreIsNot) {
    const std::string head = "PROXY UNKNOWN ";
    const std::string at_limit =
        head + std::string(kMaxProxyV1Bytes - head.size() - 2, 'x') + "\r\n";
    ASSERT_EQ(at_limit.size(), kMaxProxyV1Bytes);
    EXPECT_EQ(parse(at_limit).status, ProxyHeaderStatus::Complete);

    const std::string over = head + std::string(kMaxProxyV1Bytes - head.size() - 1, 'x') + "\r\n";
    EXPECT_EQ(parse(over).status, ProxyHeaderStatus::Invalid);
    // ...and it is refused once the limit is reached, without waiting for the CRLF.
    EXPECT_EQ(parse(std::string_view{over}.substr(0, kMaxProxyV1Bytes)).status,
              ProxyHeaderStatus::Invalid);
}

TEST(ProxyHeaderV1, LinesThatDoNotMatchTheGrammarExactlyAreInvalid) {
    const std::vector<std::string> refused = {
        "PROXY TCP4 01.2.3.4 5.6.7.8 1 2\r\n",       // leading zero in an IPv4 number
        "PROXY TCP4 1.2.3.4 5.6.7.08 1 2\r\n",       // in the destination too
        "PROXY TCP4 1.2.3.256 5.6.7.8 1 2\r\n",      // number out of range
        "PROXY TCP4 1.2.3 5.6.7.8 1 2\r\n",          // three numbers
        "PROXY TCP4 1.2.3.4 5.6.7.8 080 2\r\n",      // leading zero in a port
        "PROXY TCP4 1.2.3.4 5.6.7.8 65536 2\r\n",    // port out of range
        "PROXY TCP4 1.2.3.4 5.6.7.8 1 123456\r\n",   // six digits
        "PROXY TCP4 2001:db8::1 5.6.7.8 1 2\r\n",    // TCP4 with an IPv6 source
        "PROXY TCP6 1.2.3.4 ::1 1 2\r\n",            // TCP6 with an IPv4 source
        "PROXY TCP6 fe80::1%eth0 ::1 1 2\r\n",       // zone id
        "PROXY TCP6 1:2:3:4:5:6:7:8:9 ::1 1 2\r\n",  // nine groups
        "PROXY TCP6 1::2::3 ::1 1 2\r\n",            // two "::"
        "PROXY TCP6 12345:: ::1 1 2\r\n",            // five hex digits
        "PROXY TCP6 1:2:3:4:5:6:7 ::1 1 2\r\n",      // seven groups, no "::"
        "PROXY TCP6 :1:2:3:4:5:6:7 ::1 1 2\r\n",     // a single leading colon
        "PROXY TCP4  1.2.3.4 5.6.7.8 1 2\r\n",       // two spaces
        "PROXY TCP4 1.2.3.4 5.6.7.8 1 2 \r\n",       // trailing space
        "PROXY TCP4 1.2.3.4 5.6.7.8 1\r\n",          // missing field
        "PROXY TCP4 1.2.3.4 5.6.7.8 1 2 3\r\n",      // extra field
        "PROXY TCP5 1.2.3.4 5.6.7.8 1 2\r\n",        // unknown token
        "PROXY tcp4 1.2.3.4 5.6.7.8 1 2\r\n",        // tokens are upper case
        "proxy TCP4 1.2.3.4 5.6.7.8 1 2\r\n",        // so is the keyword
        "PROXY TCP4 1.2.3.4 5.6.7.8 1 2\n",          // a bare LF does not end the line
        "PROXY TCP4 1.2.3.4 5.6.7.8 1 2\r\r\n",      // a bare CR inside the line
        "PROXY UNKNOWNX\r\n",                        // UNKNOWN must be a whole token
        "PROXY\r\n",                                 // no protocol at all
    };
    for (const std::string& line : refused) {
        EXPECT_EQ(parse(line).status, ProxyHeaderStatus::Invalid) << line;
    }
}

TEST(ProxyHeaderV1, AWrongPrefixIsRefusedAtOnce) {
    EXPECT_EQ(parse("G").status, ProxyHeaderStatus::Invalid);  // an HTTP client on a PROXY port
    EXPECT_EQ(parse("PROXZ").status, ProxyHeaderStatus::Invalid);
    EXPECT_EQ(parse("PROXY_").status, ProxyHeaderStatus::Invalid);
    EXPECT_EQ(parse("PROXY TCP4 1.2.x").status, ProxyHeaderStatus::Invalid);
}

TEST(ProxyHeaderV1, NothingYetNeedsMore) {
    EXPECT_EQ(parse(std::string_view{}).status, ProxyHeaderStatus::NeedMore);
}

// ---- version 2 (spec section 2.2) ---------------------------------------------------------------

constexpr std::array<std::uint8_t, 12> kSignature{
    0x0D, 0x0A, 0x0D, 0x0A, 0x00, 0x0D, 0x0A, 0x51, 0x55, 0x49, 0x54, 0x0A};

Bytes v2(std::uint8_t ver_cmd, std::uint8_t fam, const Bytes& body) {
    Bytes out(kSignature.begin(), kSignature.end());
    out.push_back(ver_cmd);
    out.push_back(fam);
    out.push_back(static_cast<std::uint8_t>(body.size() >> 8U));
    out.push_back(static_cast<std::uint8_t>(body.size() & 0xFFU));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

/// 203.0.113.7:4321 -> 192.0.2.10:443
Bytes inet_block() {
    return {203, 0, 113, 7, 192, 0, 2, 10, 0x10, 0xE1, 0x01, 0xBB};
}

Bytes inet6_block() {
    Bytes block(36, 0);
    block[0] = 0x20;
    block[1] = 0x01;
    block[2] = 0x0d;
    block[3] = 0xb8;
    block[15] = 0x07;  // 2001:db8::7
    block[31] = 0x01;
    block[32] = 0x00;  // source port 80
    block[33] = 0x50;
    block[34] = 0x01;
    block[35] = 0xBB;
    return block;
}

TEST(ProxyHeaderV2, AProxyTcp4HeaderNamesTheSourceAddressAndPort) {
    const Bytes header = v2(0x21, 0x11, inet_block());
    const ProxyHeaderResult r = parse(header);
    ASSERT_EQ(r.status, ProxyHeaderStatus::Complete) << r.reason;
    EXPECT_EQ(r.length, 28U);
    EXPECT_EQ(r.source.kind, ProxySource::Kind::V4);
    EXPECT_EQ(r.source.address, v4(203, 0, 113, 7));
    EXPECT_EQ(r.source.port, 4321);
}

TEST(ProxyHeaderV2, AProxyTcp6HeaderNamesTheSourceAddressAndPort) {
    const ProxyHeaderResult r = parse(v2(0x21, 0x21, inet6_block()));
    ASSERT_EQ(r.status, ProxyHeaderStatus::Complete) << r.reason;
    EXPECT_EQ(r.length, 52U);
    EXPECT_EQ(r.source.kind, ProxySource::Kind::V6);
    EXPECT_EQ(r.source.address[0], 0x20);
    EXPECT_EQ(r.source.address[15], 0x07);
    EXPECT_EQ(r.source.port, 80);
}

TEST(ProxyHeaderV2, LocalKeepsTheTcpPeerWhateverTheBlockSays) {
    // spec: "must use the real connection endpoints and discard the protocol block including the
    // family which is ignored"
    const ProxyHeaderResult empty = parse(v2(0x20, 0x00, {}));
    ASSERT_EQ(empty.status, ProxyHeaderStatus::Complete) << empty.reason;
    EXPECT_EQ(empty.length, 16U);
    EXPECT_EQ(empty.source.kind, ProxySource::Kind::Local);

    const ProxyHeaderResult with_block = parse(v2(0x20, 0x11, inet_block()));
    ASSERT_EQ(with_block.status, ProxyHeaderStatus::Complete) << with_block.reason;
    EXPECT_EQ(with_block.source.kind, ProxySource::Kind::Local);
    EXPECT_EQ(with_block.length, 28U);
}

TEST(ProxyHeaderV2, UnspecAndUnixFamiliesKeepTheTcpPeer) {
    const ProxyHeaderResult unspec = parse(v2(0x21, 0x00, {}));
    ASSERT_EQ(unspec.status, ProxyHeaderStatus::Complete) << unspec.reason;
    EXPECT_EQ(unspec.source.kind, ProxySource::Kind::Local);

    const ProxyHeaderResult unix_stream = parse(v2(0x21, 0x31, Bytes(216, 0x61)));
    ASSERT_EQ(unix_stream.status, ProxyHeaderStatus::Complete) << unix_stream.reason;
    EXPECT_EQ(unix_stream.source.kind, ProxySource::Kind::Local);
    EXPECT_EQ(unix_stream.length, 16U + 216U);
}

TEST(ProxyHeaderV2, ADatagramHeaderFallsBackToTheTcpPeer) {
    // spec 2.2: a receiver that does not support a protocol "automatically falls back to the
    // UNSPEC mode"; this is a stream listener, so a datagram source is never believed.
    for (const std::uint8_t fam : {std::uint8_t{0x12}, std::uint8_t{0x22}}) {
        const ProxyHeaderResult r =
            parse(v2(0x21, fam, fam == 0x12 ? inet_block() : inet6_block()));
        ASSERT_EQ(r.status, ProxyHeaderStatus::Complete) << r.reason;
        EXPECT_EQ(r.source.kind, ProxySource::Kind::Local);
    }
}

TEST(ProxyHeaderV2, UnexpectedVersionCommandFamilyOrTransportIsInvalid) {
    EXPECT_EQ(parse(v2(0x11, 0x11, inet_block())).status, ProxyHeaderStatus::Invalid);  // version 1
    EXPECT_EQ(parse(v2(0x31, 0x11, inet_block())).status, ProxyHeaderStatus::Invalid);  // version 3
    EXPECT_EQ(parse(v2(0x22, 0x11, inet_block())).status, ProxyHeaderStatus::Invalid);  // command 2
    EXPECT_EQ(parse(v2(0x2F, 0x11, inet_block())).status, ProxyHeaderStatus::Invalid);
    EXPECT_EQ(parse(v2(0x21, 0x41, inet_block())).status, ProxyHeaderStatus::Invalid);  // family 4
    EXPECT_EQ(parse(v2(0x21, 0x13, inet_block())).status,
              ProxyHeaderStatus::Invalid);  // transport 3
}

TEST(ProxyHeaderV2, AnAddressBlockShorterThanItsFamilyIsInvalid) {
    Bytes short_inet = inet_block();
    short_inet.pop_back();
    EXPECT_EQ(parse(v2(0x21, 0x11, short_inet)).status, ProxyHeaderStatus::Invalid);
    Bytes short_inet6 = inet6_block();
    short_inet6.pop_back();
    EXPECT_EQ(parse(v2(0x21, 0x21, short_inet6)).status, ProxyHeaderStatus::Invalid);
}

TEST(ProxyHeaderV2, TlvsAreWalkedAndMustFitInsideTheHeader) {
    Bytes body = inet_block();
    const Bytes noop{0x04, 0x00, 0x03, 0xAA, 0xBB, 0xCC};         // NOOP, three bytes of value
    const Bytes aws{0xEA, 0x00, 0x05, 0x01, 'v', 'p', 'c', 'e'};  // a vendor TLV
    body.insert(body.end(), noop.begin(), noop.end());
    body.insert(body.end(), aws.begin(), aws.end());
    const ProxyHeaderResult r = parse(v2(0x21, 0x11, body));
    ASSERT_EQ(r.status, ProxyHeaderStatus::Complete) << r.reason;
    EXPECT_EQ(r.length, 16U + body.size());
    EXPECT_EQ(r.source.address, v4(203, 0, 113, 7));

    Bytes truncated_tlv = inet_block();
    truncated_tlv.push_back(0x04);
    truncated_tlv.push_back(0x00);  // two of the three type-and-length bytes
    EXPECT_EQ(parse(v2(0x21, 0x11, truncated_tlv)).status, ProxyHeaderStatus::Invalid);

    Bytes overlong_tlv = inet_block();
    const Bytes claims_ten{0x04, 0x00, 0x0A, 0x01, 0x02};  // says 10 bytes, carries 2
    overlong_tlv.insert(overlong_tlv.end(), claims_ten.begin(), claims_ten.end());
    EXPECT_EQ(parse(v2(0x21, 0x11, overlong_tlv)).status, ProxyHeaderStatus::Invalid);
}

TEST(ProxyHeaderV2, AHeaderOfExactlyTheLimitIsAcceptedAndOneByteMoreIsRefusedEarly) {
    Bytes body = inet_block();
    const std::size_t value = kMaxProxyHeaderBytes - 16 - body.size() - 3;
    body.push_back(0x04);
    body.push_back(static_cast<std::uint8_t>(value >> 8U));
    body.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    body.resize(body.size() + value, 0);
    const Bytes at_limit = v2(0x21, 0x11, body);
    ASSERT_EQ(at_limit.size(), kMaxProxyHeaderBytes);
    EXPECT_EQ(parse(at_limit).status, ProxyHeaderStatus::Complete);

    body.push_back(0);
    const Bytes over = v2(0x21, 0x11, body);
    // Refused as soon as the declared length is known: the 16 fixed bytes are enough.
    EXPECT_EQ(parse(Bytes(over.begin(), over.begin() + 16)).status, ProxyHeaderStatus::Invalid);
    const Bytes huge = v2(0x21, 0x11, Bytes(65535, 0));
    EXPECT_EQ(parse(Bytes(huge.begin(), huge.begin() + 16)).status, ProxyHeaderStatus::Invalid);
}

TEST(ProxyHeaderV2, EveryPrefixOfAValidHeaderNeedsMore) {
    const Bytes header = v2(0x21, 0x21, inet6_block());
    for (std::size_t n = 0; n < header.size(); ++n) {
        EXPECT_EQ(
            parse(Bytes(header.begin(), header.begin() + static_cast<std::ptrdiff_t>(n))).status,
            ProxyHeaderStatus::NeedMore)
            << "prefix of " << n << " bytes";
    }
}

TEST(ProxyHeaderV2, ASignatureMismatchIsRefusedAtOnce) {
    Bytes broken(kSignature.begin(), kSignature.begin() + 6);
    broken[5] = 0x00;
    EXPECT_EQ(parse(broken).status, ProxyHeaderStatus::Invalid);
    EXPECT_EQ(parse(Bytes{0x0D, 0x0A, 0x0D, 0x0A, 0x01}).status, ProxyHeaderStatus::Invalid);
}

TEST(ProxyHeaderV2, TheBytesAfterTheHeaderAreNotPartOfIt) {
    Bytes stream = v2(0x21, 0x11, inet_block());
    stream.push_back(0x16);  // the first byte of a TLS ClientHello
    stream.push_back(0x03);
    const ProxyHeaderResult r = parse(stream);
    ASSERT_EQ(r.status, ProxyHeaderStatus::Complete);
    EXPECT_EQ(r.length, 28U);
}

TEST(ProxyHeaderInvalid, TheReasonIsAFixedTextNotPeerData) {
    const ProxyHeaderResult r = parse("PROXY TCP4 1.2.3.4 5.6.7.8 1 99999\r\n");
    ASSERT_EQ(r.status, ProxyHeaderStatus::Invalid);
    EXPECT_FALSE(r.reason.empty());
    EXPECT_EQ(r.reason.find("99999"), std::string_view::npos);
}

}  // namespace
