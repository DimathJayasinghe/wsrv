// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "net/syscalls.hpp"
#include "wsrvd/startup.hpp"

namespace wsrv::wsrvd {

/// `wsrvd --check-config` (ROADMAP D1): what a start of `startup` would refuse before it serves,
/// found without opening anything. The server's settings, TLS files and publish settings
/// (EmbeddedServer::check) and, for a Unix socket, its path and directory (UnixListener::check).
/// Not judged, because only a start can: binding the ports, a live socket already at the path,
/// the descriptor limit. @return the reason a start would give, or nothing.
[[nodiscard]] std::optional<std::string> refusal(const Startup& startup, ISyscalls& sys);

/// `wsrvd --check-config` (ROADMAP D1): the settings a start would use, one area per line, for a
/// person. Built from the same Startup a start uses, so the environment, `--config` files and flags
/// are already layered. A secret is never printed: a token shows as `<set>` or `none`, a token
/// file by its path. Thread-affinity: pure, any-thread.
[[nodiscard]] std::string describe(const Startup& startup);

/// What a start of this configuration would warn about, as sentences: the conditions of the
/// start-up log events (`ipc_no_token`, `ipc_plaintext`, `admin_exposed`, `publish_exposed`,
/// `ipc_max_frame_lowered`) and the policy choices that most often surprise a first deployment
/// (nothing can pass the Origin check, plain `ws://` on a public address, per-IP limits off). Empty
/// for a configuration with nothing to say. Never contains a secret. Thread-affinity: pure.
[[nodiscard]] std::vector<std::string> config_warnings(const Startup& startup);

}  // namespace wsrv::wsrvd
