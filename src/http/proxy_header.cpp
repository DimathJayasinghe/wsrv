// SPDX-License-Identifier: Apache-2.0
#include "http/proxy_header.hpp"

#include <algorithm>
#include <optional>

namespace wsrv {

namespace {

using Address = std::array<std::uint8_t, 16>;

/// Spec section 2.2: "\x0D \x0A \x0D \x0A \x00 \x0D \x0A \x51 \x55 \x49 \x54 \x0A". It contains a
/// NUL, so it is compared byte by byte, never as a C string.
constexpr std::array<std::uint8_t, 12> kV2Signature{
    0x0D, 0x0A, 0x0D, 0x0A, 0x00, 0x0D, 0x0A, 0x51, 0x55, 0x49, 0x54, 0x0A};
constexpr std::size_t kV2FixedBytes = 16;  // signature, ver_cmd, fam, len
constexpr unsigned kV2Version = 2;
constexpr unsigned kCommandLocal = 0;
constexpr unsigned kCommandProxy = 1;
constexpr unsigned kHighestFamily = 3;     // AF_UNIX
constexpr unsigned kHighestTransport = 2;  // DGRAM
constexpr unsigned kFamilyInet = 1;
constexpr unsigned kFamilyInet6 = 2;
constexpr unsigned kTransportStream = 1;
constexpr unsigned kTransportDgram = 2;
constexpr std::size_t kInetBlock = 12;   // 4 + 4 + 2 + 2
constexpr std::size_t kInet6Block = 36;  // 16 + 16 + 2 + 2
constexpr std::size_t kTlvHead = 3;      // type, then a 16-bit length

constexpr std::string_view kV1Prefix = "PROXY ";
constexpr std::string_view kTcp4 = "TCP4";
constexpr std::string_view kTcp6 = "TCP6";
constexpr std::string_view kUnknown = "UNKNOWN";
constexpr std::size_t kV1Fields = 5;  // protocol, source, destination, source port, dest port

constexpr std::string_view kNotAHeader = "not a PROXY protocol header";

[[nodiscard]] ProxyHeaderResult need_more() noexcept {
    return ProxyHeaderResult{};
}

[[nodiscard]] ProxyHeaderResult invalid(std::string_view reason) noexcept {
    ProxyHeaderResult result;
    result.status = ProxyHeaderStatus::Invalid;
    result.reason = reason;
    return result;
}

[[nodiscard]] ProxyHeaderResult complete(std::size_t length, const ProxySource& source) noexcept {
    ProxyHeaderResult result;
    result.status = ProxyHeaderStatus::Complete;
    result.length = length;
    result.source = source;
    return result;
}

/// `text.substr(pos, count)` without the out_of_range exception: `pos` is clamped to the end.
[[nodiscard]] std::string_view
slice(std::string_view text, std::size_t pos, std::size_t count = std::string_view::npos) noexcept {
    pos = std::min(pos, text.size());
    return {text.data() + pos, std::min(count, text.size() - pos)};
}

[[nodiscard]] unsigned at(ByteView data, std::size_t index) noexcept {
    return std::to_integer<unsigned>(data[index]);
}

// ---- version 1: the text line (spec section 2.1) ------------------------------------------------

[[nodiscard]] bool is_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] int hex_value(char c) noexcept {
    if (is_digit(c)) {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/// Decimal digits only, at most `max_digits`, no leading zero ("Heading zeroes are not
/// permitted"), at most `max`.
[[nodiscard]] std::optional<unsigned>
decimal(std::string_view text, std::size_t max_digits, unsigned max) noexcept {
    if (text.empty() || text.size() > max_digits || (text.size() > 1 && text.front() == '0') ||
        !std::ranges::all_of(text, is_digit)) {
        return std::nullopt;
    }
    unsigned value = 0;
    for (const char c : text) {
        value = (value * 10U) + static_cast<unsigned>(c - '0');
    }
    return value <= max ? std::optional<unsigned>{value} : std::nullopt;
}

/// "exactly 4 integers in the range [0..255] inclusive", one dot between each.
[[nodiscard]] std::optional<std::array<std::uint8_t, 4>>
parse_ipv4(std::string_view text) noexcept {
    std::array<std::uint8_t, 4> out{};
    std::size_t parts = 0;
    while (true) {
        const std::size_t dot = text.find('.');
        const std::optional<unsigned> number = decimal(slice(text, 0, dot), 3, 255);
        if (!number || parts == out.size()) {
            return std::nullopt;
        }
        out[parts++] = static_cast<std::uint8_t>(*number);
        if (dot == std::string_view::npos) {
            break;
        }
        text.remove_prefix(dot + 1);
    }
    return parts == out.size() ? std::optional{out} : std::nullopt;
}

/// The groups of an IPv6 literal, in order, and where "::" stood (RFC 4291 section 2.2 text forms:
/// one to four hex digits a group, at most one "::", an optional dotted IPv4 tail).
struct Ipv6Groups {
    std::array<std::uint16_t, 8> groups{};
    std::size_t count = 0;
    std::optional<std::size_t> gap;
};

[[nodiscard]] std::uint16_t combine(std::uint8_t high, std::uint8_t low) noexcept {
    return static_cast<std::uint16_t>((static_cast<unsigned>(high) << 8U) | low);
}

/// One group (or the IPv4 tail, which is two groups) appended to `out`. `last` is true when the
/// piece ends the literal; only the last piece may be a dotted tail.
[[nodiscard]] bool add_ipv6_piece(Ipv6Groups& out, std::string_view piece, bool last) noexcept {
    if (piece.find('.') != std::string_view::npos) {
        const auto tail = parse_ipv4(piece);
        if (!last || !tail || out.count + 2 > out.groups.size()) {
            return false;
        }
        out.groups[out.count++] = combine((*tail)[0], (*tail)[1]);
        out.groups[out.count++] = combine((*tail)[2], (*tail)[3]);
        return true;
    }
    if (piece.empty() || piece.size() > 4 || out.count == out.groups.size()) {
        return false;
    }
    unsigned value = 0;
    for (const char c : piece) {
        const int digit = hex_value(c);
        if (digit < 0) {
            return false;
        }
        value = (value << 4U) | static_cast<unsigned>(digit);
    }
    out.groups[out.count++] = static_cast<std::uint16_t>(value);
    return true;
}

/// Split an IPv6 literal into its groups. No zone id ("%eth0"), no brackets, no port.
[[nodiscard]] std::optional<Ipv6Groups> split_ipv6(std::string_view text) noexcept {
    Ipv6Groups out;
    std::size_t i = 0;
    if (text.starts_with("::")) {
        out.gap = 0;
        i = 2;
    } else if (text.starts_with(':')) {
        return std::nullopt;  // a single leading colon
    }
    while (i < text.size()) {
        const std::size_t colon = std::min(text.find(':', i), text.size());
        const bool last = colon == text.size();
        if (!add_ipv6_piece(out, slice(text, i, colon - i), last)) {
            return std::nullopt;
        }
        if (last) {
            break;
        }
        if (colon + 1 < text.size() && text[colon + 1] == ':') {
            if (out.gap) {
                return std::nullopt;  // a second "::"
            }
            out.gap = out.count;
            i = colon + 2;
        } else if (colon + 1 == text.size()) {
            return std::nullopt;  // a single trailing colon
        } else {
            i = colon + 1;
        }
    }
    return out;
}

[[nodiscard]] std::optional<Address> parse_ipv6(std::string_view text) noexcept {
    const std::optional<Ipv6Groups> split = split_ipv6(text);
    // Without "::" there must be eight groups; with it, at most seven ("::" stands for >= 1).
    if (!split || (!split->gap && split->count != 8) || (split->gap && split->count > 7)) {
        return std::nullopt;
    }
    std::array<std::uint16_t, 8> groups{};
    const std::size_t before = split->gap.value_or(split->count);
    const std::size_t zeros = 8 - split->count;
    for (std::size_t g = 0; g < split->count; ++g) {
        groups[g < before ? g : g + zeros] = split->groups[g];
    }
    Address address{};
    for (std::size_t g = 0; g < groups.size(); ++g) {
        address[2 * g] = static_cast<std::uint8_t>(static_cast<unsigned>(groups[g]) >> 8U);
        address[(2 * g) + 1] = static_cast<std::uint8_t>(static_cast<unsigned>(groups[g]) & 0xFFU);
    }
    return address;
}

/// Exactly kV1Fields fields separated by single spaces, none empty.
[[nodiscard]] std::optional<std::array<std::string_view, kV1Fields>>
split_fields(std::string_view text) noexcept {
    std::array<std::string_view, kV1Fields> fields{};
    for (std::size_t n = 0; n < kV1Fields; ++n) {
        const std::size_t space = text.find(' ');
        const bool last = n + 1 == kV1Fields;
        if (last != (space == std::string_view::npos)) {
            return std::nullopt;  // too few or too many fields
        }
        fields[n] = slice(text, 0, space);
        if (fields[n].empty()) {
            return std::nullopt;  // two spaces in a row, or a leading or trailing space
        }
        text = last ? std::string_view{} : slice(text, space + 1);
    }
    return fields;
}

/// The whole line, CRLF removed. `length` is the size of the header, CRLF included.
[[nodiscard]] ProxyHeaderResult parse_v1_line(std::string_view line, std::size_t length) noexcept {
    const std::string_view rest = slice(line, kV1Prefix.size());
    if (rest == kUnknown || rest.starts_with("UNKNOWN ")) {
        // spec: "the receiver must ignore anything presented before the CRLF is found" and use the
        // real connection's parameters.
        return complete(length, ProxySource{});
    }
    const auto fields = split_fields(rest);
    if (!fields || ((*fields)[0] != kTcp4 && (*fields)[0] != kTcp6)) {
        return invalid("malformed PROXY v1 line");
    }
    ProxySource source;
    if ((*fields)[0] == kTcp6) {
        const std::optional<Address> from = parse_ipv6((*fields)[1]);
        if (!from || !parse_ipv6((*fields)[2])) {
            return invalid("PROXY v1 address is not an IPv6 literal");
        }
        source.kind = ProxySource::Kind::V6;
        source.address = *from;
    } else {
        const auto from = parse_ipv4((*fields)[1]);
        if (!from || !parse_ipv4((*fields)[2])) {
            return invalid("PROXY v1 address is not an IPv4 literal");
        }
        source.kind = ProxySource::Kind::V4;
        std::ranges::copy(*from, source.address.begin());
    }
    const std::optional<unsigned> source_port = decimal((*fields)[3], 5, 65535);
    if (!source_port || !decimal((*fields)[4], 5, 65535)) {
        return invalid("PROXY v1 port is not a number from 0 to 65535");
    }
    source.port = static_cast<std::uint16_t>(*source_port);
    return complete(length, source);
}

/// A character that can appear after the protocol token of a TCP4 or TCP6 line: digits, hex
/// letters, '.', ':' and the separating spaces. Anything else can never become a valid line.
[[nodiscard]] bool tcp_line_char(char c) noexcept {
    return hex_value(c) >= 0 || c == '.' || c == ':' || c == ' ';
}

/// What a line that has not reached its CRLF yet can still become. Refusing a hopeless prefix at
/// once means a stray client (an HTTP request on a PROXY port) is dropped without the timeout.
[[nodiscard]] bool v1_prefix_is_viable(std::string_view text) noexcept {
    const std::size_t prefix = std::min(text.size(), kV1Prefix.size());
    if (slice(text, 0, prefix) != slice(kV1Prefix, 0, prefix)) {
        return false;
    }
    if (text.size() <= kV1Prefix.size()) {
        return true;
    }
    const std::string_view rest = slice(text, kV1Prefix.size());
    const std::size_t end = std::min(rest.find_first_of(" \r"), rest.size());
    const std::string_view token = slice(rest, 0, end);
    if (end == rest.size()) {  // the token itself is still arriving
        return kTcp4.starts_with(token) || kTcp6.starts_with(token) || kUnknown.starts_with(token);
    }
    if (token == kUnknown) {
        return true;  // anything may follow, up to the CRLF
    }
    if (token != kTcp4 && token != kTcp6) {
        return false;
    }
    const std::string_view after = slice(rest, end);
    return std::ranges::all_of(after, [](char c) { return tcp_line_char(c) || c == '\r'; });
}

[[nodiscard]] ProxyHeaderResult parse_v1(ByteView data) noexcept {
    const std::string_view text = as_chars(data.first(std::min(data.size(), kMaxProxyV1Bytes)));
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') {
            if (i == 0 || text[i - 1] != '\r') {
                return invalid("bare LF in a PROXY v1 line");
            }
            const std::string_view line = slice(text, 0, i - 1);
            if (!line.starts_with(kV1Prefix)) {
                return invalid(kNotAHeader);
            }
            return parse_v1_line(line, i + 1);
        }
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] != '\n') {
            return invalid("bare CR in a PROXY v1 line");
        }
    }
    if (text.size() == kMaxProxyV1Bytes) {
        return invalid("PROXY v1 line longer than 107 bytes");
    }
    return v1_prefix_is_viable(text) ? need_more() : invalid("malformed PROXY v1 line");
}

// ---- version 2: the binary block (spec section 2.2) ---------------------------------------------

/// TLVs fill the rest of the block: each is a type byte, a 16-bit length and that many bytes, and
/// must end inside the block. They are skipped, not interpreted (ADR-0045 section 3).
[[nodiscard]] bool tlvs_fit(ByteView tlvs) noexcept {
    while (!tlvs.empty()) {
        if (tlvs.size() < kTlvHead) {
            return false;
        }
        const std::size_t value = load_be16(tlvs.subspan(1));
        if (value > tlvs.size() - kTlvHead) {
            return false;
        }
        tlvs = tlvs.subspan(kTlvHead + value);
    }
    return true;
}

/// The signature and the two fields after it, judged as soon as each byte is in.
[[nodiscard]] std::optional<ProxyHeaderResult> v2_fixed_part_refused(ByteView data) noexcept {
    const std::size_t have = std::min(data.size(), kV2Signature.size());
    for (std::size_t i = 0; i < have; ++i) {
        if (at(data, i) != static_cast<unsigned>(kV2Signature[i])) {
            return invalid(kNotAHeader);
        }
    }
    if (data.size() > 12) {
        const unsigned version = at(data, 12) >> 4U;
        const unsigned command = at(data, 12) & 0x0FU;
        if (version != kV2Version || (command != kCommandLocal && command != kCommandProxy)) {
            return invalid("unsupported PROXY v2 version or command");
        }
    }
    if (data.size() > 13 &&
        ((at(data, 13) >> 4U) > kHighestFamily || (at(data, 13) & 0x0FU) > kHighestTransport)) {
        return invalid("PROXY v2 address family or transport not valid");
    }
    return std::nullopt;
}

[[nodiscard]] ProxyHeaderResult parse_v2(ByteView data) noexcept {
    if (const std::optional<ProxyHeaderResult> refused = v2_fixed_part_refused(data)) {
        return *refused;
    }
    if (data.size() < kV2FixedBytes) {
        return need_more();
    }
    const std::size_t total = kV2FixedBytes + load_be16(data.subspan(14));
    if (total > kMaxProxyHeaderBytes) {
        return invalid("PROXY v2 header longer than 536 bytes");  // refused, not waited for
    }
    if (data.size() < total) {
        return need_more();
    }
    if ((at(data, 12) & 0x0FU) == kCommandLocal) {
        return complete(total, ProxySource{});  // the block, family included, is ignored
    }
    const unsigned family = at(data, 13) >> 4U;
    const unsigned transport = at(data, 13) & 0x0FU;
    if (transport == kTransportDgram) {
        return complete(total, ProxySource{});  // spec 2.2: unsupported, so UNSPEC: the real peer
    }
    const ByteView block = data.subspan(kV2FixedBytes, total - kV2FixedBytes);
    ProxySource source;
    std::size_t address_bytes = 0;
    if (family == kFamilyInet && transport == kTransportStream) {
        source.kind = ProxySource::Kind::V4;
        address_bytes = 4;
    } else if (family == kFamilyInet6 && transport == kTransportStream) {
        source.kind = ProxySource::Kind::V6;
        address_bytes = 16;
    } else {
        return complete(total, ProxySource{});  // UNSPEC or AF_UNIX: the real endpoints
    }
    const std::size_t block_bytes = source.kind == ProxySource::Kind::V4 ? kInetBlock : kInet6Block;
    if (block.size() < block_bytes) {
        return invalid("PROXY v2 address block too short for its family");
    }
    if (!tlvs_fit(block.subspan(block_bytes))) {
        return invalid("PROXY v2 TLV runs past the header");
    }
    for (std::size_t i = 0; i < address_bytes; ++i) {
        source.address[i] = static_cast<std::uint8_t>(at(block, i));
    }
    source.port = load_be16(block.subspan(2 * address_bytes));
    return complete(total, source);
}

}  // namespace

ProxyHeaderResult parse_proxy_header(ByteView data) noexcept {
    if (data.empty()) {
        return need_more();
    }
    // Spec section 2.2: the two versions are told apart by their first bytes.
    const unsigned first = at(data, 0);
    if (first == static_cast<unsigned>(kV2Signature[0])) {
        return parse_v2(data);
    }
    if (first == static_cast<unsigned char>(kV1Prefix.front())) {
        return parse_v1(data);
    }
    return invalid(kNotAHeader);
}

}  // namespace wsrv
