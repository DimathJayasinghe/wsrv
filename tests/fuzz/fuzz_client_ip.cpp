// SPDX-License-Identifier: Apache-2.0
// libFuzzer target: the parsers that read what a peer, or a proxy it may be hiding behind, wrote
// into a header: the forwarded-for list (ADR-0029), the Host header (RFC 9112 section 3.2) and the
// trusted-proxy ranges an operator types. Never crash, never hang, never accept a control
// character, and a client address is only ever read from a header, never invented.
#include "base/assert.hpp"
#include "http/host.hpp"
#include "net/endpoint.hpp"
#include "server/client_ip.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

/// Lines of `text`, at most `limit` of them (the formatter of a request would never give more).
std::vector<std::string_view> lines_of(std::string_view text, std::size_t limit) {
    std::vector<std::string_view> out;
    while (out.size() < limit) {
        const std::size_t end = text.find('\n');
        out.push_back(text.substr(0, end));
        if (end == std::string_view::npos) {
            break;
        }
        text.remove_prefix(end + 1);
    }
    return out;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0) {
        return 0;
    }
    // Sections separated by a NUL: the trusted ranges, then the header values (one per line).
    const std::string_view all{reinterpret_cast<const char*>(data) + 1, size - 1};  // NOLINT
    const std::size_t cut = all.find('\0');
    const std::string_view ranges = all.substr(0, cut);
    const std::string_view values =
        cut == std::string_view::npos ? std::string_view{} : all.substr(cut + 1);

    std::vector<wsrv::IpNet> trusted;
    for (const std::string_view range : lines_of(ranges, 8)) {
        if (const auto net = wsrv::parse_ip_net(range)) {
            WSRV_ASSERT(net->prefix <= 128);
            trusted.push_back(*net);
        }
    }
    const std::vector<std::string_view> header = lines_of(values, 8);
    for (const wsrv::ForwardedStyle style :
         {wsrv::ForwardedStyle::List, wsrv::ForwardedStyle::Single}) {
        if (const auto client = wsrv::client_address(trusted, style, header)) {
            WSRV_ASSERT(client->port == 0);  // an address from a header carries no port
        }
    }
    (void)wsrv::forwarded_style(values.substr(0, 64));

    // The Host header: whatever is accepted has no space, control character or byte above 0x7e.
    if (wsrv::is_valid_host_header(values)) {
        WSRV_ASSERT(std::none_of(values.begin(), values.end(), [](char c) {
            const auto b = static_cast<unsigned char>(c);
            return b <= 0x20 || b >= 0x7f;
        }));
    }
    return 0;
}
