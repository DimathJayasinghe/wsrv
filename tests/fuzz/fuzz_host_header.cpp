// SPDX-License-Identifier: Apache-2.0
// libFuzzer target: is_valid_host_header, the Host check of every upgrade request (RFC 9112
// section 3.2). Whatever the value is, the check never crashes, and what it accepts is a host and
// an optional port, nothing more:
//  - only the documented characters, a '[' only at the front, at most one ']';
//  - the answer does not depend on letter case (host names and hex digits are case-insensitive);
//  - a port is 1 to 5 digits and at most 65535, and the host without it is valid on its own; a
//    valid host without a port takes ":65535" and refuses ":65536", ":" and six digits;
//  - a name takes a whole %XX escape and refuses a truncated or non-hex one;
//  - a bracketed literal is accepted exactly when the platform's inet_pton (via parse_endpoint)
//    reads it as an IPv6 address: neither side is looser than the other;
//  - every address the platform can print, IPv4 or IPv6, with a port, is a valid Host.
#include "base/assert.hpp"
#include "base/bytes.hpp"
#include "http/host.hpp"
#include "net/endpoint.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace {

constexpr std::string_view kAlphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~%:[]";

std::string with_case(std::string_view text, bool upper) {
    std::string out{text};
    for (char& c : out) {
        if (upper && c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        } else if (!upper && c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

/// Where the host ends: after the ']' of a literal, else at the first ':'.
std::size_t host_end(std::string_view value) {
    if (value.front() == '[') {
        return value.find(']') + 1;
    }
    return std::min(value.find(':'), value.size());
}

void check_accepted(std::string_view value) {
    WSRV_ASSERT(!value.empty());
    WSRV_ASSERT(std::all_of(value.begin(), value.end(), [](char c) {
        return kAlphabet.find(c) != std::string_view::npos;
    }));
    WSRV_ASSERT(value.find('[', 1) == std::string_view::npos);
    WSRV_ASSERT(std::count(value.begin(), value.end(), ']') <= 1);

    const std::size_t end = host_end(value);
    const std::string_view host = value.substr(0, end);
    if (end < value.size()) {
        WSRV_ASSERT(value[end] == ':');
        const std::string_view port = value.substr(end + 1);
        WSRV_ASSERT(!port.empty() && port.size() <= 5);
        WSRV_ASSERT(
            std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; }));
        unsigned number = 0;
        std::from_chars(port.data(), port.data() + port.size(), number);
        WSRV_ASSERT(number <= 65535);
        WSRV_ASSERT(wsrv::is_valid_host_header(host));
        return;
    }
    const std::string bare{host};
    WSRV_ASSERT(wsrv::is_valid_host_header(bare + ":65535"));
    WSRV_ASSERT(wsrv::is_valid_host_header(bare + ":1"));
    WSRV_ASSERT(!wsrv::is_valid_host_header(bare + ":65536"));
    WSRV_ASSERT(!wsrv::is_valid_host_header(bare + ":"));
    WSRV_ASSERT(!wsrv::is_valid_host_header(bare + ":000001"));
    if (bare.front() != '[') {  // a name takes a whole %XX escape and nothing less
        WSRV_ASSERT(wsrv::is_valid_host_header(bare + "%41"));
        WSRV_ASSERT(!wsrv::is_valid_host_header(bare + "%4"));
        WSRV_ASSERT(!wsrv::is_valid_host_header(bare + "%zz"));
        WSRV_ASSERT(!wsrv::is_valid_host_header(bare + "%"));
    }
}

/// "[" literal "]" is a valid Host exactly when the literal is an IPv6 address.
void check_literal(std::string_view value) {
    const std::size_t close = value.find(']');
    if (value.empty() || value.front() != '[' || close == std::string_view::npos) {
        return;
    }
    const std::string_view literal = value.substr(1, close - 1);
    const bool ipv6 =
        literal.find(':') != std::string_view::npos && wsrv::parse_endpoint(literal, 0).has_value();
    WSRV_ASSERT(wsrv::is_valid_host_header(value.substr(0, close + 1)) == ipv6);
}

/// The platform's own text for an address taken from the input is always a valid Host.
void check_printed(const std::uint8_t* data, std::size_t size) {
    constexpr std::size_t kAddress = 16;
    if (size < kAddress + 2) {
        return;
    }
    wsrv::Endpoint endpoint;
    std::copy_n(data, kAddress, endpoint.address.begin());
    endpoint.port = static_cast<std::uint16_t>((data[kAddress] << 8U) | data[kAddress + 1]);
    endpoint.v6 = true;
    WSRV_ASSERT(wsrv::is_valid_host_header(wsrv::format_endpoint(endpoint)));  // "[x::y]:port"
    endpoint.v6 = false;
    WSRV_ASSERT(wsrv::is_valid_host_header(wsrv::format_endpoint(endpoint)));  // "a.b.c.d:port"
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view value =
        wsrv::as_chars(std::as_bytes(std::span<const std::uint8_t>{data, size}));
    const bool valid = wsrv::is_valid_host_header(value);
    WSRV_ASSERT(valid == wsrv::is_valid_host_header(value));  // pure
    WSRV_ASSERT(valid == wsrv::is_valid_host_header(with_case(value, true)));
    WSRV_ASSERT(valid == wsrv::is_valid_host_header(with_case(value, false)));
    if (valid) {
        check_accepted(value);
    }
    check_literal(value);
    check_printed(data, size);
    return 0;
}
