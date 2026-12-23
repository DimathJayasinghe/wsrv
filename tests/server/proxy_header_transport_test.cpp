// SPDX-License-Identifier: Apache-2.0
// ADR-0045 section 4: the layer that reads the PROXY header under TLS. What it must guarantee:
// nothing reaches the layer above before a valid header; the bytes behind the header in the same
// read are handed out at once (edge-triggered epoll would never report them again); a header split
// across reads is collected, not refused; a refusal is final; the callback hears about the header
// exactly once.
#include "server/proxy_header_transport.hpp"

#include "base/bytes.hpp"
#include "support/fake_connection_env.hpp"

#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

using wsrv::ErrorCode;
using wsrv::MutableByteView;
using wsrv::ProxyHeaderResult;
using wsrv::ProxyHeaderStatus;
using wsrv::ProxyHeaderTransport;
using wsrv::Result;
using wsrv::test::FakeTransport;

constexpr std::string_view kHeader = "PROXY TCP4 203.0.113.7 192.0.2.10 56324 443\r\n";
constexpr std::string_view kRequest = "GET / HTTP/1.1\r\n";

struct Rig {
    FakeTransport* inner = nullptr;
    std::vector<ProxyHeaderResult> seen;
    Result<void> answer{};
    std::unique_ptr<ProxyHeaderTransport> transport;

    Rig() {
        auto fake = std::make_unique<FakeTransport>();
        inner = fake.get();
        transport = std::make_unique<ProxyHeaderTransport>(std::move(fake),
                                                           [this](const ProxyHeaderResult& r) {
                                                               seen.push_back(r);
                                                               return answer;
                                                           });
    }

    /// One read() into a buffer of `size` bytes; the bytes it returned as text.
    Result<std::string> read(std::size_t size = 4096) {
        std::vector<std::byte> buffer(size);
        const Result<std::size_t> got = transport->read(MutableByteView{buffer});
        if (!got) {
            return std::unexpected{got.error()};
        }
        return std::string{wsrv::as_chars(std::span{buffer}.first(*got))};
    }
};

TEST(ProxyHeaderTransport, HeaderAndRequestInOneReadHandOutTheRequestAtOnce) {
    Rig rig;
    rig.inner->feed(std::string{kHeader} + std::string{kRequest});
    const Result<std::string> got = rig.read();
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(*got, kRequest);
    ASSERT_EQ(rig.seen.size(), 1U);
    EXPECT_EQ(rig.seen[0].status, ProxyHeaderStatus::Complete);
    EXPECT_TRUE(rig.transport->header_done());
    // The read was cut short by the header, not by an empty kernel: the caller must read on.
    EXPECT_FALSE(rig.transport->short_read_means_drained());
}

TEST(ProxyHeaderTransport, AHeaderSplitAcrossReadsIsCollectedNotRefused) {
    Rig rig;
    rig.inner->feed(kHeader.substr(0, 10));
    const Result<std::string> first = rig.read();
    ASSERT_FALSE(first.has_value());
    EXPECT_EQ(first.error().code, ErrorCode::WouldBlock);
    EXPECT_TRUE(rig.seen.empty());

    rig.inner->feed(kHeader.substr(10));
    rig.inner->feed(kRequest);
    const Result<std::string> second = rig.read();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(*second, kRequest);
    EXPECT_EQ(rig.seen.size(), 1U);
}

TEST(ProxyHeaderTransport, ABufferSmallerThanTheHeaderStillWorks) {
    Rig rig;
    rig.inner->feed(std::string{kHeader} + std::string{kRequest});
    std::string handed_out;
    for (int i = 0; i < 64 && handed_out.size() < kRequest.size(); ++i) {
        const Result<std::string> got = rig.read(8);
        if (got) {
            handed_out += *got;
        }
    }
    EXPECT_EQ(handed_out, kRequest);
    EXPECT_EQ(rig.seen.size(), 1U);
}

TEST(ProxyHeaderTransport, AHeaderThatEndsTheReadReadsOnAsAPlainStream) {
    Rig rig;
    rig.inner->feed(kHeader);
    const Result<std::string> first = rig.read();
    ASSERT_FALSE(first.has_value());
    EXPECT_EQ(first.error().code, ErrorCode::WouldBlock);
    EXPECT_TRUE(rig.transport->header_done());

    rig.inner->feed(kRequest);
    const Result<std::string> second = rig.read();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(*second, kRequest);
    EXPECT_EQ(rig.seen.size(), 1U);
}

TEST(ProxyHeaderTransport, AnInvalidHeaderIsFinalAndNothingIsHandedOut) {
    Rig rig;
    rig.inner->feed(kRequest);  // an HTTP client straight on the PROXY port
    const Result<std::string> got = rig.read();
    ASSERT_FALSE(got.has_value());
    EXPECT_EQ(got.error().code, ErrorCode::ConnectionClosed);
    ASSERT_EQ(rig.seen.size(), 1U);
    EXPECT_EQ(rig.seen[0].status, ProxyHeaderStatus::Invalid);

    rig.inner->feed(std::string{kHeader});
    EXPECT_FALSE(rig.read().has_value());  // a refusal is not undone by a later header
    EXPECT_EQ(rig.seen.size(), 1U);
}

TEST(ProxyHeaderTransport, ARefusalFromTheCallbackDropsTheConnection) {
    Rig rig;
    rig.answer = wsrv::fail(ErrorCode::ConnectionClosed, "per-IP limit");
    rig.inner->feed(std::string{kHeader} + std::string{kRequest});
    const Result<std::string> got = rig.read();
    ASSERT_FALSE(got.has_value());
    EXPECT_EQ(got.error().code, ErrorCode::ConnectionClosed);
    EXPECT_FALSE(rig.transport->header_done());
    EXPECT_FALSE(rig.read().has_value());
}

TEST(ProxyHeaderTransport, ThePeerLeavingBeforeAHeaderIsAnEndOfStream) {
    Rig rig;
    rig.inner->feed(kHeader.substr(0, 5));
    rig.inner->feed_eof();
    Result<std::string> got = rig.read();
    if (!got) {
        ASSERT_EQ(got.error().code, ErrorCode::WouldBlock);
        got = rig.read();
    }
    ASSERT_TRUE(got.has_value());
    EXPECT_TRUE(got->empty());  // read() == 0: the connection sees an EOF
    EXPECT_TRUE(rig.seen.empty());
}

TEST(ProxyHeaderTransport, AfterTheHeaderEverythingPassesThrough) {
    Rig rig;
    rig.inner->stream_like(true);
    rig.inner->feed(kHeader);
    static_cast<void>(rig.read());
    rig.inner->feed("abc");
    const Result<std::string> got = rig.read();
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(*got, "abc");
    EXPECT_EQ(rig.transport->short_read_means_drained(), rig.inner->short_read_means_drained());

    const std::string_view reply = "HTTP/1.1 101 Switching Protocols\r\n";
    ASSERT_TRUE(rig.transport->write(wsrv::as_bytes(reply)).has_value());
    EXPECT_EQ(rig.inner->written_text(), reply);
    EXPECT_EQ(rig.transport->fd(), rig.inner->fd());
    rig.transport->close();
    EXPECT_TRUE(rig.inner->closed);
}

TEST(ProxyHeaderTransport, AnEmptyBufferIsRefusedNotSpunOn) {
    Rig rig;
    rig.inner->feed(kHeader);
    std::array<std::byte, 1> none{};
    const Result<std::size_t> got = rig.transport->read(MutableByteView{none}.first(0));
    ASSERT_FALSE(got.has_value());
    EXPECT_EQ(got.error().code, ErrorCode::InvalidArgument);
}

}  // namespace
