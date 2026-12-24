// SPDX-License-Identifier: Apache-2.0
// libFuzzer target: client_address, the walk over a forwarded header (ADR-0029). The first byte
// picks a trusted list, a header style and a probe address from fixed tables; the rest is the
// header, one value per line (a field value cannot hold a line feed, so it is a safe separator).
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
//  - splitting a value at a comma into two lines changes nothing (RFC 9110 section 5.3);
//  - Single and List agree on one value without a comma; Single gives no answer for a list.
// A new style (the `Forwarded` header, ROADMAP D3) is one more entry in kStyles and in hop().
#include "base/assert.hpp"
#include "base/bytes.hpp"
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

struct TrustedCase {
    std::array<std::string_view, 2> nets;  ///< empty entries are skipped
    std::string_view member;               ///< a hop inside the list, as a proxy writes it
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

constexpr std::array<ForwardedStyle, 2> kStyles{ForwardedStyle::List, ForwardedStyle::Single};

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

constexpr std::string_view kSpoof = "10.1.1.1, 203.0.113.66, junk";

/// The text one more hop adds to the end of a value.
std::string hop(ForwardedStyle /*style*/, std::string_view address) {
    return ", " + std::string{address};
}

std::size_t hops(const std::vector<std::string>& values) {
    std::size_t total = 0;
    for (const std::string& value : values) {
        total += static_cast<std::size_t>(std::count(value.begin(), value.end(), ',')) + 1U;
    }
    return total;
}

std::size_t bytes(const std::vector<std::string>& values) {
    std::size_t total = 0;
    for (const std::string& value : values) {
        total += value.size();
    }
    return total;
}

bool within_caps(const std::vector<std::string>& values) {
    return !values.empty() && bytes(values) <= wsrv::kMaxClientIpHeaderBytes &&
           hops(values) <= wsrv::kMaxClientIpHops;
}

std::optional<wsrv::Endpoint> ask(const std::vector<wsrv::IpNet>& trusted,
                                  ForwardedStyle style,
                                  const std::vector<std::string>& values) {
    const std::vector<std::string_view> views(values.begin(), values.end());
    return wsrv::client_address(trusted, style, views);
}

std::vector<std::string> lines(std::string_view text) {
    std::vector<std::string> values;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        values.emplace_back(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    }
    return values;
}

/// The answer for `edited`, which a correct walk gives `expected` while the edit stays within the
/// caps, and nothing once it does not.
void expect(const std::vector<wsrv::IpNet>& trusted,
            const std::vector<std::string>& edited,
            const std::optional<wsrv::Endpoint>& expected) {
    const std::optional<wsrv::Endpoint> answer = ask(trusted, ForwardedStyle::List, edited);
    WSRV_ASSERT(within_caps(edited) ? answer == expected : !answer);
}

void check_list(const std::vector<wsrv::IpNet>& trusted,
                const TrustedCase& trusted_case,
                const Untrusted& untrusted,
                const std::vector<std::string>& values,
                const std::optional<wsrv::Endpoint>& answer) {
    if (!trusted_case.member.empty()) {
        std::vector<std::string> edited = values;
        edited.back() += hop(ForwardedStyle::List, trusted_case.member);
        expect(trusted, edited, answer);
    }
    {
        std::vector<std::string> edited = values;
        edited.back() += hop(ForwardedStyle::List, untrusted.hop);
        expect(trusted, edited, *wsrv::parse_endpoint(untrusted.address, 0));
    }
    for (const std::string_view malformed : kMalformed) {
        std::vector<std::string> edited = values;
        edited.back() += hop(ForwardedStyle::List, malformed);
        expect(trusted, edited, std::nullopt);
    }
    if (!answer || !wsrv::is_trusted_proxy(trusted, *answer)) {
        std::vector<std::string> edited{std::string{kSpoof}};
        edited.insert(edited.end(), values.begin(), values.end());
        expect(trusted, edited, answer);
    }
    const auto with_comma = std::find_if(values.begin(), values.end(), [](const std::string& v) {
        return v.find(',') != std::string::npos;
    });
    if (with_comma != values.end()) {
        const auto at = static_cast<std::size_t>(with_comma - values.begin());
        const std::size_t comma = with_comma->find(',');
        std::vector<std::string> edited = values;
        edited[at] = with_comma->substr(0, comma);
        edited.insert(edited.begin() + static_cast<std::ptrdiff_t>(at) + 1,
                      with_comma->substr(comma + 1));
        expect(trusted, edited, answer);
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
    const std::vector<std::string> values =
        lines(wsrv::as_chars(std::as_bytes(std::span<const std::uint8_t>{data + 1, size - 1})));

    const std::optional<wsrv::Endpoint> answer = ask(trusted, style, values);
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
    if (hops(values) > wsrv::kMaxClientIpHops) {
        WSRV_ASSERT(!answer);
        return 0;
    }
    check_list(trusted, trusted_case, untrusted, values, answer);
    return 0;
}
