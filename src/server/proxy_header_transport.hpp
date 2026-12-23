// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "base/bytes.hpp"
#include "base/error.hpp"
#include "http/proxy_header.hpp"
#include "net/endpoint.hpp"
#include "net/transport.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace wsrv {

/// The client a PROXY header named (ADR-0045 sections 5 and 6), shared by the transport that read
/// the header and the connection that uses it. Written once on the loop thread, before any byte
/// reaches TLS or the HTTP parser; read by the connection afterwards.
struct ProxiedClient {
    /// The client the header named; empty when the header said to keep the TCP peer (LOCAL,
    /// UNKNOWN, UNSPEC, AF_UNIX) or no header has been read yet.
    std::optional<Endpoint> source;
    /// The per-IP slot taken for `source` when the header was read (ADR-0045 section 6). Given back
    /// exactly once: the connection takes it over, and releases it when it ends.
    std::optional<Endpoint> slot;
};

/// The endpoint a header's source names, or nullopt for "keep the TCP peer".
[[nodiscard]] std::optional<Endpoint> proxy_source_endpoint(const ProxySource& source) noexcept;

/// Reads the PROXY header at the start of a connection, then passes every byte through (ADR-0045
/// section 4). It sits directly on the plain transport, under TLS: the header comes before the
/// ClientHello, and TlsTransport reads its ciphertext through the transport it wraps.
///
///  - Nothing is handed upward before the header is complete and valid; a refused header makes
///    this and every later read() fail with ConnectionClosed (the connection is dropped, no
///    answer: the stream is not HTTP yet).
///  - Bytes behind the header in the same read (the ClientHello or the `GET`) are moved to the
///    front of the caller's buffer and returned at once: edge-triggered epoll would never report
///    them again.
///  - A header split across reads is kept in a buffer of at most kMaxProxyHeaderBytes, allocated
///    only then and freed once the header is judged. An idle connection holds nothing (NFR-P1).
///  - `on_header` is called exactly once, with the Complete or the Invalid result; an error it
///    returns refuses the connection the same way (the per-IP limits use this).
///
/// Thread-affinity: loop-thread-only, like every transport.
class ProxyHeaderTransport final : public ITransport {
public:
    using OnHeader = std::function<Result<void>(const ProxyHeaderResult&)>;

    ProxyHeaderTransport(std::unique_ptr<ITransport> inner, OnHeader on_header);

    [[nodiscard]] Result<std::size_t> read(MutableByteView out) override;
    [[nodiscard]] Result<std::size_t> write(ByteView data) override;
    void shutdown_write() noexcept override;
    void close() noexcept override;
    [[nodiscard]] int fd() const noexcept override;
    [[nodiscard]] bool wants_write() const noexcept override;
    /// False for the read that handed out bytes from behind the header: that read was cut short by
    /// the header, not by an empty kernel buffer.
    [[nodiscard]] bool short_read_means_drained() const noexcept override;
    [[nodiscard]] bool buffered_input() const noexcept override;

    /// True once a valid header has been read and accepted.
    [[nodiscard]] bool header_done() const noexcept {
        return done_;
    }

private:
    [[nodiscard]] Result<std::size_t> read_header(MutableByteView out);
    [[nodiscard]] std::optional<Result<std::size_t>> judge(MutableByteView out, std::size_t got);
    [[nodiscard]] bool collect(ByteView fresh) noexcept;
    /// One fresh read of `got` bytes in `out` judged; `header_in_out` of them belong to the header.
    [[nodiscard]] Result<std::size_t> conclude(const ProxyHeaderResult& result,
                                               MutableByteView out,
                                               std::size_t got,
                                               std::size_t header_in_out);

    std::unique_ptr<ITransport> inner_;
    OnHeader on_header_;
    std::vector<std::byte> partial_;  ///< a header split across reads, never above the cap
    bool done_ = false;
    bool refused_ = false;
    bool trimmed_ = false;  ///< the last read() returned bytes from behind the header
};

}  // namespace wsrv
