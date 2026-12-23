// SPDX-License-Identifier: Apache-2.0
// libFuzzer target: the PROXY protocol header (ADR-0045). Whatever the bytes are, the parser never
// crashes and never reads past them, and its answers are consistent with how the transport uses
// them: a header is at most kMaxProxyHeaderBytes and at least the shortest valid one, every
// shorter prefix of a complete header needs more (so a split header is collected, never judged
// early), and the bytes after a header never change the decision about it.
#include "base/assert.hpp"
#include "base/bytes.hpp"
#include "http/proxy_header.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace {

constexpr std::size_t kShortestHeader = 15;  // "PROXY UNKNOWN\r\n"; a v2 header is 16

bool same(const wsrv::ProxyHeaderResult& a, const wsrv::ProxyHeaderResult& b) {
    return a.status == b.status && a.length == b.length && a.source.kind == b.source.kind &&
           a.source.address == b.source.address && a.source.port == b.source.port;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const wsrv::ByteView all = std::as_bytes(std::span<const std::uint8_t>{data, size});
    const wsrv::ProxyHeaderResult result = wsrv::parse_proxy_header(all);
    WSRV_ASSERT(same(result, wsrv::parse_proxy_header(all)));  // pure: same bytes, same answer

    if (result.status == wsrv::ProxyHeaderStatus::NeedMore) {
        WSRV_ASSERT(size < wsrv::kMaxProxyHeaderBytes);  // decided within the cap, never later
        return 0;
    }
    if (result.status == wsrv::ProxyHeaderStatus::Invalid) {
        WSRV_ASSERT(!result.reason.empty());
        return 0;
    }
    WSRV_ASSERT(result.length >= kShortestHeader);
    WSRV_ASSERT(result.length <= size);
    WSRV_ASSERT(result.length <= wsrv::kMaxProxyHeaderBytes);
    if (result.source.kind == wsrv::ProxySource::Kind::V4) {
        WSRV_ASSERT(std::all_of(result.source.address.begin() + 4,
                                result.source.address.end(),
                                [](std::uint8_t b) { return b == 0; }));
    }
    // The header alone gives the same answer: what follows it is application data.
    WSRV_ASSERT(same(result, wsrv::parse_proxy_header(all.first(result.length))));
    // Every shorter prefix needs more: the transport collects a split header and never judges a
    // prefix of a valid header as complete or invalid.
    for (std::size_t n = 0; n < result.length; ++n) {
        WSRV_ASSERT(wsrv::parse_proxy_header(all.first(n)).status ==
                    wsrv::ProxyHeaderStatus::NeedMore);
    }
    return 0;
}
