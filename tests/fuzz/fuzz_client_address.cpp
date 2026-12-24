// SPDX-License-Identifier: Apache-2.0
// libFuzzer target: client_address, the walk over a forwarded header (ADR-0029 and its amendment
// A1 for `Forwarded`). The first byte picks a trusted list, a header style and a probe address
// from fixed tables (list = b % 5, style = b / 5 % 3, probe = b / 15 % 3); the rest is the header,
// one value per line (a field value cannot hold a line feed, so it is a safe separator).
//
// The properties are metamorphic: each compares the answer for the input with the answer for an
// edited copy, so the harness never repeats the walk it checks.
//  - an answer has port 0; over a cap (bytes or hops) there is no answer, never a truncated list;
//  - a trusted hop appended on the right changes nothing (our own proxies are skipped);
//  - an untrusted address appended on the right is the answer (the hop nearest the server that is
//    not ours is the client, whatever is to its left);
//  - when the answer is untrusted or absent, a line prepended on the left changes nothing: a client
//    outside the trusted ranges cannot change who it is by what it writes;
//  - an entry that is not an address, appended on the right, leaves no answer (never a guess);
//  - splitting a value at a list comma into two lines changes nothing (RFC 9110 section 5.3);
//  - Single and List agree on one value without a comma; Single gives no answer for a list.
// For `Forwarded` a proxy may append its element to the client's own line (RFC 7239 section 4),
// and the client may have left a quote open there. So an untrusted hop appended to the same line
// is "that hop, or no answer" (never a third address: amendment A1, point 4), while appended as
// a line of its own it is that hop. And an X-Forwarded-For value rewritten as `for=` elements
// (RFC 7239 section 7.4) gives the answer X-Forwarded-For gives.
#include "base/assert.hpp"
#include "base/bytes.hpp"
#include "http/token.hpp"
#include "net/endpoint.hpp"
#include "server/client_ip.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using wsrv::ForwardedStyle;
using Answer = std::optional<wsrv::Endpoint>;
using Values = std::vector<std::string>;

struct TrustedCase {
    std::array<std::string_view, 2> nets;  ///< empty entries are skipped
    std::string_view member;               ///< a hop inside the list, as X-Forwarded-For writes it
};

// No list, one IPv4 range, both families, an IPv4 range written in its mapped form (an IPv4 hop
// must match it), and two wide ranges.
constexpr std::array<TrustedCase, 5> kTrusted{{
    {{"", ""}, ""},
    {{"10.0.0.0/8", ""}, "10.9.9.9"},
    {{"10.0.0.0/8", "fd00::/8"}, "fd00::9"},
    {{"::ffff:192.0.2.0/120", ""}, "192.0.2.9"},
    {{"128.0.0.0/1", "4000::/2"}, "[4000::9]:443"},
}};

// A new style goes at the end, so the seeds keep their meaning only if they are re-encoded.
constexpr std::array<ForwardedStyle, 3> kStyles{
    ForwardedStyle::List, ForwardedStyle::Single, ForwardedStyle::Forwarded};

// Outside every list above, with the address the walk must return for it.
struct Untrusted {
    std::string_view hop;
    std::string_view address;
};
constexpr std::array<Untrusted, 3> kUntrusted{{
    {"100.64.0.9", "100.64.0.9"},
    {"[2001:db8::9]:443", "2001:db8::9"},
    {"100.64.0.10:8080", "100.64.0.10"},
}};

// Not one address each: a port that is not a number or is too big, a token, an unclosed literal,
// an RFC 7239 obfuscated name, two words.
constexpr std::array<std::string_view, 6> kMalformed{
    "10.0.0.5:5abc", "1.2.3.4:65536", "unknown", "[2001:db8::1", "_hidden", "1.2.3.4 5"};

std::string_view spoof(ForwardedStyle style) {
    return style == ForwardedStyle::Forwarded ? R"(for=10.1.1.1, for="203.0.113.66", junk)"
                                              : "10.1.1.1, 203.0.113.66, junk";
}

/// One hop as the style writes it. For `Forwarded`: `for=`, a bare IPv6 address in brackets, and
/// quotes around anything that is not a token (RFC 7239 section 6).
std::string element(ForwardedStyle style, std::string_view address) {
    if (style != ForwardedStyle::Forwarded) {
        return std::string{address};
    }
    std::string node{address};
    if (!node.empty() && node.front() != '[' && std::count(node.begin(), node.end(), ':') > 1) {
        node = "[" + node + "]";
    }
    const bool token = node.find_first_of(":[] ") == std::string::npos;
    return token ? "for=" + node : "for=\"" + node + "\"";
}

/// Where the list commas of one value are: every comma for X-Forwarded-For, the commas outside
/// quoted-strings (with quoted-pairs) for Forwarded.
std::vector<std::size_t> commas(ForwardedStyle style, std::string_view value) {
    std::vector<std::size_t> at;
    bool quoted = false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        if (style == ForwardedStyle::Forwarded && quoted && c == '\\') {
            ++i;
        } else if (style == ForwardedStyle::Forwarded && c == '"') {
            quoted = !quoted;
        } else if (c == ',' && !quoted) {
            at.push_back(i);
        }
    }
    return at;
}

std::size_t hops(ForwardedStyle style, const Values& values) {
    std::size_t total = 0;
    for (const std::string& value : values) {
        total += commas(style, value).size() + 1U;
    }
    return total;
}

std::size_t bytes(const Values& values) {
    std::size_t total = 0;
    for (const std::string& value : values) {
        total += value.size();
    }
    return total;
}

bool within_caps(ForwardedStyle style, const Values& values) {
    return !values.empty() && bytes(values) <= wsrv::kMaxClientIpHeaderBytes &&
           hops(style, values) <= wsrv::kMaxClientIpHops;
}

Answer ask(const std::vector<wsrv::IpNet>& trusted, ForwardedStyle style, const Values& values) {
    const std::vector<std::string_view> views(values.begin(), values.end());
    return wsrv::client_address(trusted, style, views);
}

Values lines(std::string_view text) {
    Values values;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        values.emplace_back(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    }
    return values;
}

Answer address_of(std::string_view address) {
    return *wsrv::parse_endpoint(address, 0);
}

struct Case {
    const std::vector<wsrv::IpNet>& trusted;
    ForwardedStyle style;
    const TrustedCase& trusted_case;
    const Untrusted& untrusted;
};

/// The answer for `edited`, which a correct walk gives `expected` while the edit stays within the
/// caps, and nothing once it does not.
void expect(const Case& c, const Values& edited, const Answer& expected) {
    const Answer answer = ask(c.trusted, c.style, edited);
    WSRV_ASSERT(within_caps(c.style, edited) ? answer == expected : !answer);
}

Values appended(const Values& values, ForwardedStyle style, std::string_view address) {
    Values edited = values;
    edited.back() += ", " + element(style, address);
    return edited;
}

Values with_line(const Values& values, ForwardedStyle style, std::string_view address) {
    Values edited = values;
    edited.push_back(element(style, address));
    return edited;
}

void check_appends(const Case& c, const Values& values, const Answer& answer) {
    const bool forwarded = c.style == ForwardedStyle::Forwarded;
    const Answer probe = address_of(c.untrusted.address);
    if (!c.trusted_case.member.empty()) {
        expect(c, appended(values, c.style, c.trusted_case.member), answer);
        expect(c, with_line(values, c.style, c.trusted_case.member), answer);
    }
    expect(c, with_line(values, c.style, c.untrusted.hop), probe);
    const Values same_line = appended(values, c.style, c.untrusted.hop);
    if (!forwarded || answer) {
        expect(c, same_line, probe);
    } else {  // the client may have left a quote open: the hop, or nothing, never a third
        const Answer got = ask(c.trusted, c.style, same_line);
        WSRV_ASSERT(!got || (within_caps(c.style, same_line) && got == probe));
    }
    for (const std::string_view malformed : kMalformed) {
        expect(c, appended(values, c.style, malformed), std::nullopt);
        expect(c, with_line(values, c.style, malformed), std::nullopt);
    }
}

void check_left_and_split(const Case& c, const Values& values, const Answer& answer) {
    if (!answer || !wsrv::is_trusted_proxy(c.trusted, *answer)) {
        Values edited{std::string{spoof(c.style)}};
        edited.insert(edited.end(), values.begin(), values.end());
        expect(c, edited, answer);
    }
    for (std::size_t at = 0; at < values.size(); ++at) {
        const std::vector<std::size_t> separators = commas(c.style, values[at]);
        if (separators.empty()) {
            continue;
        }
        const std::size_t comma = separators.front();
        Values edited = values;
        edited[at] = values[at].substr(0, comma);
        edited.insert(edited.begin() + static_cast<std::ptrdiff_t>(at) + 1,
                      values[at].substr(comma + 1));
        expect(c, edited, answer);
        return;
    }
}

/// RFC 7239 section 7.4: X-Forwarded-For entries made of address characters, rewritten as
/// `for=` elements, name the same client.
void check_rewrite(const std::vector<wsrv::IpNet>& trusted, const Values& values) {
    for (const std::string& value : values) {
        if (value.find_first_not_of("0123456789abcdefABCDEF.:[], ") != std::string::npos) {
            return;
        }
    }
    Values rewritten;
    for (const std::string& value : values) {
        std::string line;
        std::size_t from = 0;
        for (const std::size_t comma : commas(ForwardedStyle::List, value)) {
            line += element(ForwardedStyle::Forwarded,
                            wsrv::trim_ows(value.substr(from, comma - from))) +
                    ", ";
            from = comma + 1;
        }
        line += element(ForwardedStyle::Forwarded, wsrv::trim_ows(value.substr(from)));
        rewritten.push_back(line);
    }
    if (within_caps(ForwardedStyle::List, values) &&
        within_caps(ForwardedStyle::Forwarded, rewritten)) {
        WSRV_ASSERT(ask(trusted, ForwardedStyle::Forwarded, rewritten) ==
                    ask(trusted, ForwardedStyle::List, values));
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0) {
        return 0;
    }
    const unsigned selector = data[0];
    const TrustedCase& trusted_case = kTrusted[selector % kTrusted.size()];
    const ForwardedStyle style = kStyles[(selector / kTrusted.size()) % kStyles.size()];
    const Untrusted& untrusted =
        kUntrusted[(selector / (kTrusted.size() * kStyles.size())) % kUntrusted.size()];

    std::vector<wsrv::IpNet> trusted;
    for (const std::string_view net : trusted_case.nets) {
        if (!net.empty()) {
            trusted.push_back(*wsrv::parse_ip_net(net));
        }
    }
    const Values values =
        lines(wsrv::as_chars(std::as_bytes(std::span<const std::uint8_t>{data + 1, size - 1})));

    const Answer answer = ask(trusted, style, values);
    WSRV_ASSERT(answer == ask(trusted, style, values));  // pure: same header, same answer
    if (answer) {
        WSRV_ASSERT(answer->port == 0);
    }
    if (values.empty() || bytes(values) > wsrv::kMaxClientIpHeaderBytes) {
        WSRV_ASSERT(!answer);
        return 0;
    }
    if (values.size() == 1 && values.front().find(',') == std::string::npos) {
        WSRV_ASSERT(ask(trusted, ForwardedStyle::List, values) ==
                    ask(trusted, ForwardedStyle::Single, values));
    }
    if (style == ForwardedStyle::Single) {
        WSRV_ASSERT((values.size() == 1 && values.front().find(',') == std::string::npos) ||
                    !answer);
        return 0;
    }
    if (hops(style, values) > wsrv::kMaxClientIpHops) {
        WSRV_ASSERT(!answer);
        return 0;
    }
    const Case c{trusted, style, trusted_case, untrusted};
    check_appends(c, values, answer);
    check_left_and_split(c, values, answer);
    if (style == ForwardedStyle::List) {
        check_rewrite(trusted, values);
    }
    return 0;
}
