// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "base/bytes.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace wsrv {

/// The PROXY protocol header a TCP load balancer sends before any application byte (ADR-0045;
/// HAProxy, "The PROXY protocol, Versions 1 & 2", cited as *spec*). Sans-I/O: this file only
/// judges bytes; who may send a header, and what the server does with the address, is decided by
/// the server (`server/proxy_header_transport`).

/// The longest version 1 line, CRLF included (spec section 2.1: "If the CRLF sequence is not found
/// in the first 107 characters, the receiver should declare the line invalid").
inline constexpr std::size_t kMaxProxyV1Bytes = 107;
/// The longest header accepted of either version. Spec section 2 designs both formats to fit "the
/// smallest TCP segment that any TCP/IP host is required to support (576 - 40 = 536 bytes)"; a
/// version 2 header may declare up to 16 + 65535 bytes, which is refused, not waited for.
inline constexpr std::size_t kMaxProxyHeaderBytes = 536;

/// Who the header says the client is.
struct ProxySource {
    enum class Kind : std::uint8_t {
        /// Keep the TCP peer's address: v2 LOCAL (the balancer's own health check), v1 UNKNOWN, and
        /// v2 PROXY with the UNSPEC or AF_UNIX family (spec: use "the real connection endpoints").
        Local,
        V4,  ///< `address[0..4)` and `port` hold the original source
        V6,  ///< `address[0..16)` and `port` hold the original source
    };
    Kind kind = Kind::Local;
    std::array<std::uint8_t, 16> address{};  ///< network order
    std::uint16_t port = 0;
};

enum class ProxyHeaderStatus : std::uint8_t {
    NeedMore,  ///< every byte so far fits a header; call again with more
    Complete,  ///< `length` bytes are a valid header; what follows is application data
    Invalid,  ///< not a valid header: the connection must be dropped (spec: "abort the connection")
};

struct ProxyHeaderResult {
    ProxyHeaderStatus status = ProxyHeaderStatus::NeedMore;
    std::size_t length = 0;   ///< Complete: the size of the header in bytes
    ProxySource source;       ///< Complete: the client it names
    std::string_view reason;  ///< Invalid: a fixed text naming the rule, never peer data (T14)
};

/// Judge the bytes at the start of a connection. `data` is everything received so far, from the
/// first byte: the caller keeps a NeedMore prefix and calls again with it and the bytes that came
/// next. The decision never needs more than kMaxProxyHeaderBytes, and a prefix that can no longer
/// become a header is Invalid at once (no waiting for the timeout to find out).
///
/// Version 1 or 2 is told from the first byte, as spec section 2.2 allows on one port. Version 1
/// is checked character by character against the grammar of section 2.1 (single spaces, address
/// literals of the token's family, IPv4 without leading zeros, ports 0..65535 without leading
/// zeros, a bare CR or LF is invalid). Version 2: version nibble 2, command LOCAL or PROXY, family
/// 0..3, transport 0..2, `16 + len` at most kMaxProxyHeaderBytes, an address block long enough for
/// the family, and TLVs that each fit inside `len` (walked, not interpreted; CRC32c not verified).
/// A PROXY header with the DGRAM transport falls back to the TCP peer (spec 2.2, "UNSPEC mode").
///
/// Thread-affinity: pure, any-thread. Never allocates, never throws.
[[nodiscard]] ProxyHeaderResult parse_proxy_header(ByteView data) noexcept;

}  // namespace wsrv
