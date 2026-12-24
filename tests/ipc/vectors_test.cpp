// SPDX-License-Identifier: Apache-2.0
// The golden frames of tests/conformance/vectors.txt against the daemon's own codec: the
// conformance suite's fake daemon reads the same file, so the fake and the real one cannot drift
// (ADR-0047).
#include "base/byte_buffer.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "ipc/frame_decoder.hpp"
#include "ipc/message.hpp"

namespace {

constexpr std::size_t kLimit = 1U << 21U;

std::vector<std::byte> from_hex(const std::string& hex) {
    std::vector<std::byte> out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<std::byte>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    }
    return out;
}

TEST(IpcVectors, TheCodecAgreesWithEveryGoldenFrame) {
    std::ifstream file{WSRV_IPC_VECTORS};
    ASSERT_TRUE(file.is_open()) << WSRV_IPC_VECTORS;
    std::string line;
    std::size_t seen = 0;
    while (std::getline(file, line)) {
        if (line.empty() || line.front() == '#') {
            continue;
        }
        std::istringstream fields{line};
        std::string verdict;
        std::string name;
        std::string hex;
        fields >> verdict >> name >> hex;
        const std::vector<std::byte> frame = from_hex(hex);
        wsrv::ipc::FrameDecoder decoder{kLimit};
        wsrv::ByteView input{frame};
        const auto message = decoder.next(input);
        ++seen;
        if (verdict == "invalid") {
            // A frame that is too short to be complete yields "need more", never a message.
            EXPECT_TRUE(!message || !message->has_value()) << name;
            continue;
        }
        ASSERT_TRUE(message && message->has_value()) << name;
        EXPECT_TRUE(input.empty()) << name;
        wsrv::ByteBuffer again{kLimit};
        ASSERT_TRUE(wsrv::ipc::encode(**message, kLimit, again)) << name;
        const wsrv::ByteView bytes = again.view();
        EXPECT_EQ(std::vector<std::byte>(bytes.begin(), bytes.end()), frame) << name;
    }
    EXPECT_GE(seen, 27U);
}

}  // namespace
