// SPDX-License-Identifier: Apache-2.0
// libFuzzer target: parse_ip_net, the text of `trusted_proxy` and `proxy_protocol_from` (ADR-0029,
// ADR-0045). Whatever the text is, the parser never crashes, and a range it accepts behaves as a
// range must:
//  - it was written only with address characters (a NUL or a space never slips through), and its
//    prefix in its one canonical spelling;
//  - its canonical text parses back to the same range (IPv4 and its ::ffff: form are one range);
//  - it contains its own address, and for an IPv4 range both the IPv4 and the mapped IPv6 form
//    (a dual-stack listener cannot be used to dodge the list);
//  - flipping the last bit inside the prefix leaves the range, flipping the first bit after it
//    does not (no off-by-one in the mask);
//  - covers_every_address is true exactly when the range holds the lowest and the highest IPv4
//    address (the catch-all refusal of ADR-0045 means what it says).
#include "base/assert.hpp"
#include "base/bytes.hpp"
#include "net/endpoint.hpp"
#include "server/client_ip.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr unsigned kMappedBits = 96;  // ::ffff:0:0/96 holds every IPv4 address

bool is_ipv4_range(const wsrv::IpNet& net) {
    const auto& a = net.address;
    return net.prefix >= kMappedBits &&
           std::all_of(a.begin(), a.begin() + 10, [](std::uint8_t b) { return b == 0; }) &&
           a[10] == 0xFF && a[11] == 0xFF;
}

wsrv::Endpoint v6(const std::array<std::uint8_t, 16>& address) {
    wsrv::Endpoint endpoint;
    endpoint.v6 = true;
    endpoint.address = address;
    return endpoint;
}

wsrv::Endpoint v4(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
    wsrv::Endpoint endpoint;
    endpoint.address[0] = a;
    endpoint.address[1] = b;
    endpoint.address[2] = c;
    endpoint.address[3] = d;
    return endpoint;
}

/// "a.b.c.d/n" for an IPv4 range, "x::y/n" for the others.
std::string canonical(const wsrv::IpNet& net) {
    if (is_ipv4_range(net)) {
        const auto& a = net.address;
        std::string text = wsrv::format_endpoint(v4(a[12], a[13], a[14], a[15]));  // "a.b.c.d:0"
        text.resize(text.size() - 2);
        return text + "/" + std::to_string(net.prefix - kMappedBits);
    }
    const std::string text = wsrv::format_endpoint(v6(net.address));  // "[x::y]:0"
    return text.substr(1, text.size() - 4) + "/" + std::to_string(net.prefix);
}

bool same(const wsrv::Result<wsrv::IpNet>& a, const wsrv::Result<wsrv::IpNet>& b) {
    return a.has_value() == b.has_value() && (!a || *a == *b);
}

bool inside(const wsrv::IpNet& net, const wsrv::Endpoint& endpoint) {
    return wsrv::is_trusted_proxy(std::vector<wsrv::IpNet>{net}, endpoint);
}

std::array<std::uint8_t, 16> flip(std::array<std::uint8_t, 16> address, unsigned bit) {
    address[bit / 8U] ^= static_cast<std::uint8_t>(0x80U >> (bit % 8U));
    return address;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view text =
        wsrv::as_chars(std::as_bytes(std::span<const std::uint8_t>{data, size}));
    const wsrv::Result<wsrv::IpNet> parsed = wsrv::parse_ip_net(text);
    WSRV_ASSERT(same(parsed, wsrv::parse_ip_net(text)));  // pure: same text, same answer
    if (!parsed) {
        return 0;
    }
    const wsrv::IpNet& net = *parsed;
    WSRV_ASSERT(std::all_of(text.begin(), text.end(), [](char c) {
        return std::string_view{"0123456789abcdefABCDEF.:/"}.find(c) != std::string_view::npos;
    }));
    WSRV_ASSERT(net.prefix <= 128);
    // The prefix was written in its one canonical spelling: "/8", never "/08" or "/+8".
    const std::size_t slash = text.find('/');
    if (slash == std::string_view::npos) {
        WSRV_ASSERT(net.prefix == 128);
    } else {
        const bool ipv6 = text.find(':') != std::string_view::npos;
        WSRV_ASSERT(text.substr(slash + 1) ==
                    std::to_string(ipv6 ? net.prefix : net.prefix - kMappedBits));
    }

    const wsrv::Result<wsrv::IpNet> again = wsrv::parse_ip_net(canonical(net));
    WSRV_ASSERT(again && *again == net);

    WSRV_ASSERT(inside(net, v6(net.address)));
    if (is_ipv4_range(net)) {
        const auto& a = net.address;
        WSRV_ASSERT(inside(net, v4(a[12], a[13], a[14], a[15])));
    }
    if (net.prefix > 0) {
        WSRV_ASSERT(!inside(net, v6(flip(net.address, net.prefix - 1U))));
    }
    if (net.prefix < 128) {
        WSRV_ASSERT(inside(net, v6(flip(net.address, net.prefix))));
    }

    const bool lowest = inside(net, v4(0, 0, 0, 0));
    const bool highest = inside(net, v4(255, 255, 255, 255));
    WSRV_ASSERT(wsrv::covers_every_address(net) == (lowest && highest));
    return 0;
}
