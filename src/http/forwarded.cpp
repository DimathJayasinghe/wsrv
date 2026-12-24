// SPDX-License-Identifier: Apache-2.0
#include "http/forwarded.hpp"

#include "http/token.hpp"

#include <algorithm>
#include <utility>

namespace wsrv {

namespace {

/// qdtext (RFC 9110 section 5.6.4): HTAB, SP, the visible characters except '"' and '\', and
/// obs-text.
[[nodiscard]] bool is_qdtext(unsigned char c) noexcept {
    return c == '\t' || c == ' ' || c == 0x21 || (c >= 0x23 && c <= 0x5B) ||
           (c >= 0x5D && c <= 0x7E) || c >= 0x80;
}

/// What may follow '\' in a quoted-pair: HTAB, SP, VCHAR, obs-text.
[[nodiscard]] bool is_pair_char(unsigned char c) noexcept {
    return c == '\t' || (c >= 0x20 && c != 0x7F);
}

/// Where the element that starts at `from` ends: the next comma outside quoted-strings, or the
/// end of the line. A '\' inside quotes makes the next character literal (a '"' or a ',' too); a
/// '\' that ends the line escapes nothing and leaves the quote open, so the element runs to the
/// end of the line.
[[nodiscard]] std::size_t element_end(std::string_view line, std::size_t from) noexcept {
    bool quoted = false;
    for (std::size_t i = from; i < line.size(); ++i) {
        const char c = line[i];
        if (quoted && c == '\\') {
            ++i;
        } else if (c == '"') {
            quoted = !quoted;
        } else if (c == ',' && !quoted) {
            return i;
        }
    }
    return line.size();
}

/// A quoted-string at the front of `text`: its unquoted value, and `text` advanced past it.
/// Nothing if it is not one, or does not close.
[[nodiscard]] std::optional<std::string> take_quoted(std::string_view& text) {
    std::string value;
    for (std::size_t i = 1; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c == '"') {
            text.remove_prefix(i + 1);
            return value;
        }
        if (c == '\\') {
            if (i + 1 == text.size() || !is_pair_char(static_cast<unsigned char>(text[i + 1]))) {
                return std::nullopt;
            }
            value.push_back(text[++i]);
        } else if (is_qdtext(c)) {
            value.push_back(text[i]);
        } else {
            return std::nullopt;
        }
    }
    return std::nullopt;  // never closed
}

/// A token at the front of `text`, and `text` advanced past it. Empty if there is none.
[[nodiscard]] std::string_view take_token(std::string_view& text) noexcept {
    std::size_t length = 0;
    while (length < text.size() && is_tchar(text[length])) {
        ++length;
    }
    const std::string_view token{text.data(), length};
    text.remove_prefix(length);
    return token;
}

struct Pair {
    std::string_view name;
    std::string value;  ///< a quoted-string already unquoted
};

/// One `token "=" ( token / quoted-string )` at the front of `element`, and `element` advanced
/// past it. Nothing if the front is not one.
[[nodiscard]] std::optional<Pair> take_pair(std::string_view& element) {
    const std::string_view name = take_token(element);
    if (name.empty() || element.empty() || element.front() != '=') {
        return std::nullopt;
    }
    element.remove_prefix(1);
    if (!element.empty() && element.front() == '"') {
        std::optional<std::string> value = take_quoted(element);
        return value ? std::optional<Pair>{Pair{name, std::move(*value)}} : std::nullopt;
    }
    const std::string_view token = take_token(element);
    return token.empty() ? std::nullopt : std::optional<Pair>{Pair{name, std::string{token}}};
}

[[nodiscard]] bool named_before(const std::vector<std::string_view>& names,
                                std::string_view name) noexcept {
    return std::any_of(
        names.begin(), names.end(), [&](std::string_view seen) { return iequals(seen, name); });
}

}  // namespace

bool split_forwarded_elements(std::string_view line,
                              std::size_t max,
                              std::vector<std::string_view>& out) {
    std::size_t from = 0;
    while (true) {
        const std::size_t end = element_end(line, from);
        if (out.size() == max) {
            return false;
        }
        out.push_back(trim_ows(std::string_view{line.data() + from, end - from}));
        if (end == line.size()) {
            return true;
        }
        from = end + 1;
    }
}

std::optional<std::string> forwarded_for(std::string_view element) {
    std::optional<std::string> found;
    std::vector<std::string_view> names;  // bounded by the element's length
    while (!element.empty()) {
        if (element.front() == ';') {  // an empty pair
            element.remove_prefix(1);
            continue;
        }
        std::optional<Pair> pair = take_pair(element);
        // A pair ends the element or is followed by ';'. RFC 7239 section 4: a parameter MUST NOT
        // occur more than once; names are case-insensitive.
        if (!pair || (!element.empty() && element.front() != ';') ||
            named_before(names, pair->name)) {
            return std::nullopt;
        }
        names.push_back(pair->name);
        if (iequals(pair->name, "for")) {
            found = std::move(pair->value);
        }
    }
    return found;
}

}  // namespace wsrv
