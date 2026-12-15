// SPDX-License-Identifier: Apache-2.0
#include "base/log_format.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>

// ADR-0037: the one-line key=value format. The properties that matter are the safety ones (a peer
// cannot forge or split a line, SECURITY_DESIGN T14) and the bounds (a line has a maximum size).

namespace {

using wsrv::LogLevel;
using wsrv::LogRecord;

wsrv::WallTime at_ms(std::int64_t since_epoch_ms) {
    return wsrv::WallTime{std::chrono::duration_cast<wsrv::WallTime::duration>(
        std::chrono::milliseconds{since_epoch_ms})};
}

std::size_t count_of(const std::string& text, char c) {
    return static_cast<std::size_t>(std::count(text.begin(), text.end(), c));
}

}  // namespace

TEST(LogTimestamp, IsRfc3339UtcWithMilliseconds) {
    EXPECT_EQ(wsrv::format_timestamp(at_ms(0)), "1970-01-01T00:00:00.000Z");
    EXPECT_EQ(wsrv::format_timestamp(at_ms(1'000'000'000'000)), "2001-09-09T01:46:40.000Z");
    EXPECT_EQ(wsrv::format_timestamp(at_ms(1'700'000'000'123)), "2023-11-14T22:13:20.123Z");
    EXPECT_EQ(wsrv::format_timestamp(at_ms(1'767'225'599'999)), "2025-12-31T23:59:59.999Z");
    EXPECT_EQ(wsrv::format_timestamp(at_ms(1'767'225'600'000)), "2026-01-01T00:00:00.000Z");
}

TEST(LogTimestamp, KnowsLeapDays) {
    EXPECT_EQ(wsrv::format_timestamp(at_ms(951'782'400'000)), "2000-02-29T00:00:00.000Z");
    EXPECT_EQ(wsrv::format_timestamp(at_ms(951'868'800'000)), "2000-03-01T00:00:00.000Z");
    EXPECT_EQ(wsrv::format_timestamp(at_ms(1'709'164'800'000)), "2024-02-29T00:00:00.000Z");
}

TEST(LogTimestamp, AClockBeforeTheEpochIsShownAsTheEpochNotGarbage) {
    EXPECT_EQ(wsrv::format_timestamp(at_ms(-5'000)), "1970-01-01T00:00:00.000Z");
}

TEST(LogEscape, PrintableAsciiPassesThrough) {
    std::string out;
    EXPECT_FALSE(wsrv::append_escaped(out, "per-IP limit reached: 100 (x/y) ~!", 256));
    EXPECT_EQ(out, "per-IP limit reached: 100 (x/y) ~!");
}

TEST(LogEscape, QuoteBackslashAndTheWhitespaceControlsGetShortEscapes) {
    std::string out;
    wsrv::append_escaped(out, "a\"b\\c\nd\re\tf", 256);
    EXPECT_EQ(out, "a\\\"b\\\\c\\nd\\re\\tf");
}

TEST(LogEscape, OtherControlsDeleteAndEveryByteAboveSevenBitsBecomeHexEscapes) {
    std::string out;
    wsrv::append_escaped(out, std::string{"\x01\x1b\x7f", 3} + "\xc3\xa9\xff", 256);
    EXPECT_EQ(out, "\\x01\\x1b\\x7f\\xc3\\xa9\\xff")
        << "invalid UTF-8 must not reach a terminal either";
}

TEST(LogEscape, AnEmbeddedNulIsEscapedNotAnEndOfString) {
    std::string out;
    wsrv::append_escaped(out, std::string{"a\0b", 3}, 256);
    EXPECT_EQ(out, "a\\x00b");
}

TEST(LogEscape, TheCapIsOnEscapedCharactersAndNeverSplitsAnEscapeSequence) {
    std::string out;
    EXPECT_TRUE(wsrv::append_escaped(out, std::string(300, 'a'), 256));
    EXPECT_EQ(out.size(), 256U);

    out.clear();
    // 255 plain characters leave room for one more character, but "\n" needs two.
    EXPECT_TRUE(wsrv::append_escaped(out, std::string(255, 'a') + "\n", 256));
    EXPECT_EQ(out, std::string(255, 'a'));

    out.clear();
    EXPECT_FALSE(wsrv::append_escaped(out, std::string(254, 'a') + "\n", 256));
    EXPECT_EQ(out.size(), 256U) << "exactly at the cap is not truncated";
}

TEST(LogEscape, AHostileBodyEscapingToFourTimesItsSizeStaysUnderTheCap) {
    std::string out;
    EXPECT_TRUE(wsrv::append_escaped(out, std::string(10'000, '\xff'), 256));
    EXPECT_LE(out.size(), 256U);
}

TEST(LogToken, KeepsOnlyCharactersAnAddressOrNameNeeds) {
    std::string out;
    wsrv::append_token(out, "[2001:db8::1%eth0]:443", 64);
    EXPECT_EQ(out, "[2001:db8::1%eth0]:443");
    out.clear();
    wsrv::append_token(out, "1.2.3.4\" msg=\"forged\n", 64);
    EXPECT_EQ(out,
              "1.2.3.4?"
              "?msg?"
              "?forged?")
        << "quote, equals sign, space and newline are replaced";
    out.clear();
    wsrv::append_token(out, std::string(200, 'x'), 64);
    EXPECT_EQ(out.size(), 64U);
}

TEST(LogLine, ShowsEveryFieldInTheFixedOrder) {
    const LogRecord record{
        LogLevel::Warn, "ip_limit", "per-IP limit reached, refusing", 17, "203.0.113.9:51234"};
    EXPECT_EQ(
        wsrv::format_line(at_ms(1'700'000'000'123), record, 412, 3),
        "ts=2023-11-14T22:13:20.123Z level=warn event=ip_limit conn=17 peer=203.0.113.9:51234 "
        "suppressed=412 dropped=3 msg=\"per-IP limit reached, refusing\"\n");
}

TEST(LogLine, OmitsWhatIsAbsent) {
    const LogRecord record{LogLevel::Info, "listening", "websocket server listening"};
    EXPECT_EQ(wsrv::format_line(at_ms(0), record, 0, 0),
              "ts=1970-01-01T00:00:00.000Z level=info event=listening "
              "msg=\"websocket server listening\"\n");
}

TEST(LogLine, NamesEveryLevel) {
    for (const auto& [level, name] : {std::pair{LogLevel::Debug, "debug"},
                                      std::pair{LogLevel::Info, "info"},
                                      std::pair{LogLevel::Warn, "warn"},
                                      std::pair{LogLevel::Error, "error"}}) {
        const std::string line = wsrv::format_line(at_ms(0), LogRecord{level, "e", "m"}, 0, 0);
        EXPECT_NE(line.find(std::string{" level="} + name + " "), std::string::npos) << line;
    }
}

// SECURITY_DESIGN T14.
TEST(LogLine, APeerCannotEndTheLineOrAddFields) {
    const LogRecord record{
        LogLevel::Warn,
        "origin_refused",
        "origin \"x\"\nts=1999-01-01T00:00:00.000Z level=error event=forged msg=\"pwned\"",
        5,
        ""};
    const std::string line = wsrv::format_line(at_ms(0), record, 0, 0);
    EXPECT_EQ(count_of(line, '\n'), 1U) << "exactly the terminating newline";
    EXPECT_EQ(line.back(), '\n');
    EXPECT_EQ(count_of(line.substr(0, line.size() - 1), '"'), 2U + 4U)
        << "the only raw quotes are the two around msg; the four inside are escaped";
    EXPECT_NE(line.find("\\nts=1999"), std::string::npos)
        << "the forged field is inert text inside msg";
}

TEST(LogLine, AMissingEventNameStillGivesAWellFormedLine) {
    const std::string line = wsrv::format_line(at_ms(0), LogRecord{LogLevel::Error, "", "x"}, 0, 0);
    EXPECT_NE(line.find(" event=unknown "), std::string::npos) << line;
}

TEST(LogLine, TheWorstCaseLineIsBounded) {
    const std::string huge(10'000, '\xff');
    const LogRecord record{
        LogLevel::Error, huge, huge, std::numeric_limits<std::uint64_t>::max(), huge};
    const std::string line = wsrv::format_line(at_ms(1'700'000'000'123),
                                               record,
                                               std::numeric_limits<std::uint64_t>::max(),
                                               std::numeric_limits<std::uint64_t>::max());
    EXPECT_LE(line.size(), wsrv::kLogMaxLine);
    EXPECT_EQ(line.back(), '\n');
    EXPECT_NE(line.find("...\"\n"), std::string::npos) << "a cut message says so and stays quoted";
    EXPECT_EQ(count_of(line, '\n'), 1U);
}

// ---- ADR-0037 amendment A1: the same event as one JSON object per line
// ------------------------------ What log shippers (Fluent Bit, Vector, Promtail, the Docker and
// Kubernetes collectors) parse without a custom pattern. The properties that matter are the same
// safety ones as for the key=value line.

namespace {

using wsrv::LogFormat;

/// A strict reader for exactly what the JSON line promises: one object, members in any order, each
/// a string or an unsigned integer, nothing outside printable ASCII (so no raw control character,
/// no raw byte of an unknown encoding), one newline at the very end. Strings may use only \" \\ \n
/// \r \t and \u00XX (a byte), and are decoded to the bytes they stand for. Returns nothing if the
/// line is not exactly that.
std::optional<std::map<std::string, std::string>> read_json_line(const std::string& line) {
    std::map<std::string, std::string> fields;
    std::size_t at = 0;
    const auto peek = [&]() -> int {
        return at < line.size() ? static_cast<unsigned char>(line[at]) : -1;
    };
    const auto read_string = [&]() -> std::optional<std::string> {
        if (peek() != '"') {
            return std::nullopt;
        }
        ++at;
        std::string out;
        for (;;) {
            const int c = peek();
            if (c < 0x20 || c > 0x7e) {
                return std::nullopt;  // end of input, a raw control character or a raw high byte
            }
            ++at;
            if (c == '"') {
                return out;
            }
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            const int e = peek();
            ++at;
            switch (e) {
            case '"':
                out.push_back('"');
                break;
            case '\\':
                out.push_back('\\');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            case 'u': {
                if (line.compare(at, 2, "00") != 0 || at + 4 > line.size()) {
                    return std::nullopt;
                }
                const std::string hex = line.substr(at + 2, 2);
                if (hex.find_first_not_of("0123456789abcdef") != std::string::npos) {
                    return std::nullopt;
                }
                out.push_back(static_cast<char>(std::stoi(hex, nullptr, 16)));
                at += 4;
                break;
            }
            default:
                return std::nullopt;
            }
        }
    };
    if (peek() != '{') {
        return std::nullopt;
    }
    ++at;
    for (bool first = true;; first = false) {
        if (peek() == '}' && first) {
            return std::nullopt;  // an event always has fields
        }
        if (!first) {
            if (peek() == '}') {
                ++at;
                break;
            }
            if (peek() != ',') {
                return std::nullopt;
            }
            ++at;
        }
        const auto key = read_string();
        if (!key || peek() != ':' || fields.contains(*key)) {
            return std::nullopt;
        }
        ++at;
        if (peek() == '"') {
            const auto value = read_string();
            if (!value) {
                return std::nullopt;
            }
            fields[*key] = "s:" + *value;
        } else {
            const std::size_t begin = at;
            while (peek() >= '0' && peek() <= '9') {
                ++at;
            }
            if (at == begin || (at - begin > 1 && line[begin] == '0')) {
                return std::nullopt;
            }
            fields[*key] = "n:" + line.substr(begin, at - begin);
        }
    }
    if (line.substr(at) != "\n") {
        return std::nullopt;  // exactly one newline, at the end
    }
    return fields;
}

std::string json(const LogRecord& record, std::uint64_t suppressed = 0, std::uint64_t dropped = 0) {
    return wsrv::format_json_line(at_ms(1'700'000'000'123), record, suppressed, dropped);
}

}  // namespace

TEST(LogJson, ShowsEveryFieldInTheSameFixedOrderAsTheKeyValueLine) {
    const LogRecord record{
        LogLevel::Warn, "ip_limit", "per-IP limit reached, refusing", 17, "203.0.113.9:51234"};
    EXPECT_EQ(json(record, 412, 3),
              "{\"ts\":\"2023-11-14T22:13:20.123Z\",\"level\":\"warn\",\"event\":\"ip_limit\","
              "\"conn\":17,\"peer\":\"203.0.113.9:51234\",\"suppressed\":412,\"dropped\":3,"
              "\"msg\":\"per-IP limit reached, refusing\"}\n");
}

TEST(LogJson, OmitsWhatIsAbsent) {
    EXPECT_EQ(
        wsrv::format_json_line(
            at_ms(0), LogRecord{LogLevel::Info, "listening", "websocket server listening"}, 0, 0),
        "{\"ts\":\"1970-01-01T00:00:00.000Z\",\"level\":\"info\",\"event\":\"listening\","
        "\"msg\":\"websocket server listening\"}\n");
}

TEST(LogJson, TheDefaultFormatIsStillTheKeyValueLine) {
    const std::string line = wsrv::format_line(at_ms(0), LogRecord{LogLevel::Info, "e", "m"}, 0, 0);
    EXPECT_EQ(line, "ts=1970-01-01T00:00:00.000Z level=info event=e msg=\"m\"\n");
}

TEST(LogJson, EveryByteThatCouldBreakAStringOrABrowserIsEscaped) {
    const std::string message =
        "a\"b\\c\n\r\t\x01\x1f\x7f\xe9\xff z";  // no NUL: the length is the text
    const std::string line = json(LogRecord{LogLevel::Info, "e", message});
    EXPECT_NE(line.find("\"msg\":\"a\\\"b\\\\c\\n\\r\\t\\u0001\\u001f\\u007f\\u00e9\\u00ff z\"}"),
              std::string::npos)
        << line;
    const auto fields = read_json_line(line);
    ASSERT_TRUE(fields.has_value()) << line;
    EXPECT_EQ(fields->at("msg"), "s:" + message) << "decoding gives back the exact bytes";
}

TEST(LogJson, AnEmbeddedNulIsEscapedNotAnEndOfString) {
    const std::string message{"a\0b", 3};
    const std::string line = json(LogRecord{LogLevel::Info, "e", message});
    EXPECT_NE(line.find("a\\u0000b"), std::string::npos) << line;
    ASSERT_TRUE(read_json_line(line).has_value());
}

// SECURITY_DESIGN T14, for the JSON line: a peer cannot close the string, end the object, add a
// field or start a second line.
TEST(LogJson, APeerCannotEndTheObjectOrAddFields) {
    const std::string forged =
        "x\",\"level\":\"error\",\"event\":\"forged\"}\n{\"ts\":\"1999\",\"msg\":\"pwned";
    const std::string line = json(LogRecord{LogLevel::Warn, "origin_refused", forged, 5, ""});
    const auto fields = read_json_line(line);
    ASSERT_TRUE(fields.has_value()) << line;
    EXPECT_EQ(count_of(line, '\n'), 1U);
    EXPECT_EQ(fields->size(), 5U) << "ts, level, event, conn, msg and nothing the peer added";
    EXPECT_EQ(fields->at("level"), "s:warn");
    EXPECT_EQ(fields->at("event"), "s:origin_refused");
    EXPECT_EQ(fields->at("msg"), "s:" + forged) << "the forgery is inert text inside msg";
}

TEST(LogJson, AnEventNameAndAPeerAreTokensSoTheyNeedNoEscapingAndCannotInjectEither) {
    const std::string line =
        json(LogRecord{LogLevel::Warn, "ev\"il\\\n}", "m", 1, "1.2.3.4\",\"x\":\""});
    const auto fields = read_json_line(line);
    ASSERT_TRUE(fields.has_value()) << line;
    EXPECT_EQ(fields->at("event"), "s:ev?il???")
        << "quote, backslash, newline and brace are not token characters";
    EXPECT_EQ(fields->at("peer"), "s:1.2.3.4???x?:?");
}

TEST(LogJson, NamesEveryLevel) {
    for (const auto& [level, name] : {std::pair{LogLevel::Debug, "debug"},
                                      std::pair{LogLevel::Info, "info"},
                                      std::pair{LogLevel::Warn, "warn"},
                                      std::pair{LogLevel::Error, "error"}}) {
        const std::string line = json(LogRecord{level, "e", "m"});
        EXPECT_NE(line.find(std::string{"\"level\":\""} + name + "\""), std::string::npos) << line;
    }
}

TEST(LogJson, AMissingEventNameStillGivesAWellFormedLine) {
    const auto fields = read_json_line(json(LogRecord{LogLevel::Error, "", "x"}));
    ASSERT_TRUE(fields.has_value());
    EXPECT_EQ(fields->at("event"), "s:unknown");
}

TEST(LogJson, TheWorstCaseLineIsBoundedAndStillValidJson) {
    const std::string huge(10'000, '\xff');
    const LogRecord record{
        LogLevel::Error, huge, huge, std::numeric_limits<std::uint64_t>::max(), huge};
    const std::string line = json(record,
                                  std::numeric_limits<std::uint64_t>::max(),
                                  std::numeric_limits<std::uint64_t>::max());
    EXPECT_LE(line.size(), wsrv::kLogMaxLine) << "below PIPE_BUF: one write, never interleaved";
    EXPECT_EQ(line.substr(line.size() - 6), "...\"}\n")
        << "a cut message says so and the object closes";
    ASSERT_TRUE(read_json_line(line).has_value()) << line;
}

// Not a fixed list of hostile strings but a lot of arbitrary ones: whatever bytes arrive, the line
// is one valid, bounded object, and msg decodes to a prefix of what was sent.
TEST(LogJson, ArbitraryBytesAlwaysMakeOneValidBoundedLine) {
    std::uint64_t state = 0x9E3779B97F4A7C15ULL;  // a fixed seed: the test is the same every run
    const auto next = [&state] {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return static_cast<std::uint32_t>(state >> 33U);
    };
    for (int round = 0; round < 20'000; ++round) {
        std::string message(next() % 700U, '\0');
        for (char& c : message) {
            c = static_cast<char>(next() % 4U == 0 ? next() % 0x20U : next() % 0x100U);
        }
        std::string event(next() % 40U, '\0');
        for (char& c : event) {
            c = static_cast<char>(next() % 0x100U);
        }
        std::string peer(next() % 80U, '\0');
        for (char& c : peer) {
            c = static_cast<char>(next() % 0x100U);
        }
        const std::uint64_t conn =
            next() % 3U == 0 ? 0 : (static_cast<std::uint64_t>(next()) << 20U);
        const std::string line =
            json(LogRecord{static_cast<LogLevel>(next() % 4U), event, message, conn, peer},
                 next() % 5U == 0 ? next() : 0,
                 next() % 7U == 0 ? next() : 0);
        ASSERT_LE(line.size(), wsrv::kLogMaxLine) << round;
        const auto fields = read_json_line(line);
        ASSERT_TRUE(fields.has_value()) << "round " << round << ": " << line;
        std::string decoded = fields->at("msg").substr(2);
        const bool cut = decoded.size() >= 3 && decoded.compare(decoded.size() - 3, 3, "...") == 0;
        if (cut) {
            decoded.resize(decoded.size() - 3);
        }
        EXPECT_EQ(message.compare(0, decoded.size(), decoded), 0) << "round " << round;
    }
}
