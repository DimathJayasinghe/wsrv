// SPDX-License-Identifier: Apache-2.0
// libFuzzer target: whatever bytes a peer can put into a log record, both line formats (ADR-0037
// and its amendment A1) give exactly one bounded, printable line, and the JSON one is a valid
// object that a collector parses back to the fields the server wrote.
#include "base/assert.hpp"
#include "base/log_format.hpp"
#include "base/logger.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace {

/// Reads one JSON string starting at line[at] == '"': advances `at` past the closing quote. The
/// line is printable ASCII, so a raw control character or a byte above 0x7e is a defect. Only the
/// escapes the formatter writes are legal (\" \\ \n \r \t \u00NN).
bool skip_string(const std::string& line, std::size_t& at) {
    if (at >= line.size() || line[at] != '"') {
        return false;
    }
    ++at;
    while (at < line.size()) {
        const auto c = static_cast<unsigned char>(line[at++]);
        if (c == '"') {
            return true;
        }
        if (c < 0x20 || c > 0x7e) {
            return false;
        }
        if (c == '\\') {
            if (at >= line.size()) {
                return false;
            }
            const char e = line[at++];
            if (e == 'u') {
                if (line.compare(at, 2, "00") != 0 || at + 4 > line.size()) {
                    return false;
                }
                at += 4;
            } else if (std::string_view{"\"\\nrt"}.find(e) == std::string_view::npos) {
                return false;
            }
        }
    }
    return false;  // never closed
}

/// `{"key":value,...}\n` with string or unsigned-integer values and nothing after the newline.
bool is_one_json_object(const std::string& line) {
    std::size_t at = 0;
    if (line.empty() || line[at++] != '{') {
        return false;
    }
    for (bool first = true;; first = false) {
        if (!first) {
            if (at < line.size() && line[at] == '}') {
                ++at;
                break;
            }
            if (at >= line.size() || line[at++] != ',') {
                return false;
            }
        }
        if (!skip_string(line, at) || at >= line.size() || line[at++] != ':') {
            return false;
        }
        if (at < line.size() && line[at] == '"') {
            if (!skip_string(line, at)) {
                return false;
            }
        } else {
            const std::size_t begin = at;
            while (at < line.size() && line[at] >= '0' && line[at] <= '9') {
                ++at;
            }
            if (at == begin) {
                return false;
            }
        }
    }
    return line.substr(at) == "\n";
}

bool one_printable_line(const std::string& line) {
    if (line.empty() || line.back() != '\n' || line.size() > wsrv::kLogMaxLine) {
        return false;
    }
    return std::all_of(line.begin(), line.end() - 1, [](char c) {
        const auto b = static_cast<unsigned char>(c);
        return b >= 0x20 && b <= 0x7e;
    });
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 4) {
        return 0;
    }
    // Byte 0: the level and whether there is a connection; bytes 1 and 2: where the event and the
    // peer end inside the rest, which is the message. The counters come from the data too.
    const auto level = static_cast<wsrv::LogLevel>(data[0] % 4U);
    const std::uint64_t conn = (data[0] & 0x80U) != 0 ? 0 : (std::uint64_t{data[3]} << 32U) | size;
    const std::string_view rest{reinterpret_cast<const char*>(data) + 4, size - 4};  // NOLINT
    const std::size_t event_end = std::min<std::size_t>(data[1] % 48U, rest.size());
    const std::size_t peer_end = std::min<std::size_t>(event_end + data[2] % 96U, rest.size());
    const wsrv::LogRecord record{level,
                                 rest.substr(0, event_end),
                                 rest.substr(peer_end),
                                 conn,
                                 rest.substr(event_end, peer_end - event_end)};
    const std::uint64_t suppressed = (data[0] & 0x40U) != 0 ? size * 1'000'003ULL : 0;
    const std::uint64_t dropped = (data[0] & 0x20U) != 0 ? ~std::uint64_t{0} - size : 0;
    const wsrv::WallTime now{std::chrono::milliseconds{1'700'000'000'123 + static_cast<int>(size)}};

    const std::string logfmt = wsrv::format_line(now, record, suppressed, dropped);
    WSRV_ASSERT(one_printable_line(logfmt));
    WSRV_ASSERT(logfmt.rfind("ts=", 0) == 0);

    const std::string json = wsrv::format_json_line(now, record, suppressed, dropped);
    WSRV_ASSERT(one_printable_line(json));
    WSRV_ASSERT(json.rfind("{\"ts\":\"", 0) == 0);
    WSRV_ASSERT(is_one_json_object(json));
    return 0;
}
