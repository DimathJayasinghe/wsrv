// SPDX-License-Identifier: Apache-2.0
#include "server/proxy_header_transport.hpp"

#include "base/assert.hpp"

#include <algorithm>
#include <new>
#include <utility>

namespace wsrv {

std::optional<Endpoint> proxy_source_endpoint(const ProxySource& source) noexcept {
    if (source.kind == ProxySource::Kind::Local) {
        return std::nullopt;
    }
    Endpoint endpoint;
    endpoint.v6 = source.kind == ProxySource::Kind::V6;
    endpoint.address = source.address;
    endpoint.port = source.port;
    return endpoint;
}

ProxyHeaderTransport::ProxyHeaderTransport(std::unique_ptr<ITransport> inner, OnHeader on_header)
    : inner_{std::move(inner)}, on_header_{std::move(on_header)} {
    WSRV_ASSERT(inner_ != nullptr);
}

Result<std::size_t> ProxyHeaderTransport::read(MutableByteView out) {
    if (refused_) {
        return fail(ErrorCode::ConnectionClosed, "PROXY header refused");
    }
    if (done_) {
        trimmed_ = false;
        return inner_->read(out);
    }
    if (out.empty()) {
        return fail(ErrorCode::InvalidArgument, "PROXY header: no room to read into");
    }
    return read_header(out);
}

/// Read into the caller's buffer and judge what has arrived. In the normal case the whole header
/// is in the first read and nothing is copied; a split header is collected in `partial_`.
Result<std::size_t> ProxyHeaderTransport::read_header(MutableByteView out) {
    while (true) {
        const Result<std::size_t> got = inner_->read(out);
        if (!got || *got == 0) {
            return got;  // nothing yet, the stream failed, or the peer left before a header
        }
        if (std::optional<Result<std::size_t>> judged = judge(out, *got)) {
            return std::move(*judged);
        }
    }
}

/// The `got` bytes just read into `out`, judged with whatever an earlier read left in `partial_`.
/// @return what read() hands back, or nullopt when the header needs more bytes.
std::optional<Result<std::size_t>> ProxyHeaderTransport::judge(MutableByteView out,
                                                               std::size_t got) {
    const ByteView fresh = out.first(got);
    if (partial_.empty()) {
        const ProxyHeaderResult result = parse_proxy_header(fresh);
        if (result.status != ProxyHeaderStatus::NeedMore) {
            return conclude(result, out, got, result.length);
        }
    }
    const std::size_t before = partial_.size();
    if (!collect(fresh)) {
        refused_ = true;
        return fail(ErrorCode::ResourceExhausted, "PROXY header: out of memory");
    }
    if (before == 0) {
        return std::nullopt;  // the first part of a split header: wait for the rest
    }
    const ProxyHeaderResult result = parse_proxy_header(partial_);
    if (result.status == ProxyHeaderStatus::NeedMore) {
        return std::nullopt;
    }
    // A prefix that needed more cannot have been a whole header: it ends in this read.
    const bool ends_here = result.status != ProxyHeaderStatus::Complete || result.length > before;
    WSRV_ASSERT(ends_here);
    const std::size_t in_out =
        result.status == ProxyHeaderStatus::Complete ? result.length - before : 0;
    return conclude(result, out, got, in_out);
}

/// Keep `fresh` for the next judgement, never beyond the cap (the parser decides within it).
bool ProxyHeaderTransport::collect(ByteView fresh) noexcept {
    const std::size_t take = std::min(fresh.size(), kMaxProxyHeaderBytes - partial_.size());
    try {
        partial_.insert(
            partial_.end(), fresh.begin(), fresh.begin() + static_cast<std::ptrdiff_t>(take));
    } catch (const std::bad_alloc&) {
        return false;
    }
    return true;
}

Result<std::size_t> ProxyHeaderTransport::conclude(const ProxyHeaderResult& result,
                                                   MutableByteView out,
                                                   std::size_t got,
                                                   std::size_t header_in_out) {
    std::vector<std::byte>{}.swap(partial_);  // judged: the buffer is not needed again
    const Result<void> accepted = on_header_(result);
    if (result.status != ProxyHeaderStatus::Complete || !accepted) {
        refused_ = true;
        return accepted ? fail(ErrorCode::ConnectionClosed, "PROXY header refused")
                        : std::unexpected{accepted.error()};
    }
    done_ = true;
    const std::size_t behind = got - header_in_out;
    if (behind == 0) {
        return inner_->read(out);  // the header ended the read: carry on as a plain stream
    }
    // The bytes behind the header become the start of the buffer (the regions may overlap; the
    // destination comes first, which std::copy allows).
    std::copy(out.begin() + static_cast<std::ptrdiff_t>(header_in_out),
              out.begin() + static_cast<std::ptrdiff_t>(got),
              out.begin());
    trimmed_ = true;
    return behind;
}

Result<std::size_t> ProxyHeaderTransport::write(ByteView data) {
    return inner_->write(data);
}

void ProxyHeaderTransport::shutdown_write() noexcept {
    inner_->shutdown_write();
}

void ProxyHeaderTransport::close() noexcept {
    inner_->close();
}

int ProxyHeaderTransport::fd() const noexcept {
    return inner_->fd();
}

bool ProxyHeaderTransport::wants_write() const noexcept {
    return inner_->wants_write();
}

bool ProxyHeaderTransport::short_read_means_drained() const noexcept {
    return done_ && !trimmed_ && inner_->short_read_means_drained();
}

bool ProxyHeaderTransport::buffered_input() const noexcept {
    return inner_->buffered_input();
}

}  // namespace wsrv
