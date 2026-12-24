// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wsrv {

/// The elements of one `Forwarded` field line (RFC 7239 section 4), split at the commas that are
/// outside quoted-strings (the list rule of RFC 9110 section 5.6.1; quoted-strings and
/// quoted-pairs, section 5.6.4), each without the whitespace around it. A quoted-string left open
/// runs to the end of the line, and that tail is the last element. Empty elements are kept: the
/// caller decides what an element that names nobody means (ADR-0029 amendment A1).
/// Appends to `out`. @return false once `out` would hold more than `max` elements (`out` is then
/// partly filled and must not be used). The views point into `line`. Pure, any-thread.
[[nodiscard]] bool split_forwarded_elements(std::string_view line,
                                            std::size_t max,
                                            std::vector<std::string_view>& out);

/// The value of the `for` parameter of one element, a quoted-string unquoted. Nothing when the
/// element is not exactly `pair *( ";" pair )` with `pair = token "=" ( token / quoted-string )`
/// (empty pairs allowed, no whitespace), names a parameter twice (names are case-insensitive), or
/// has no `for`. The value itself is not checked here. Pure, any-thread.
[[nodiscard]] std::optional<std::string> forwarded_for(std::string_view element);

}  // namespace wsrv
