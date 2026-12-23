// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "base/error.hpp"
#include "net/syscalls.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include "wsrvd/config.hpp"

namespace wsrv::wsrvd {

/// A config file is a few lines; anything bigger is a mistake (or an attack on startup memory).
inline constexpr std::size_t kMaxConfigFileSize = std::size_t{64} << 10U;

/// Everything the daemon needs before it opens a single socket, validated.
struct Startup {
    DaemonConfig config;
    std::string token;  ///< empty = no token configured
    bool help = false;  ///< --help was given: print usage() and exit, config is incomplete
    /// --healthcheck was given: probe the running daemon and exit; no token file is read.
    bool healthcheck = false;
    /// --check-config was given: everything a start reads is read and checked (token files
    /// included), then the effective settings are printed and the daemon exits (ROADMAP D1).
    bool check_config = false;
    /// --generate-token=FILE was given: write a new token to FILE and exit. No configuration, no
    /// other argument, no secret is read (ADR-0038 section 3).
    std::string generate_token;
};

/// Turn the environment and the command line into a Startup (ADR-0017, ADR-0030). The environment
/// is the base layer: every `WSRVD_<KEY>` variable is that key (an empty one counts as unset, a
/// comma list gives a repeatable key several values, an unknown one is an error). Then the
/// arguments are applied in order, so a flag after `--config=FILE` overrides the file, and both
/// override the environment:
///   --help                 print usage
///   --healthcheck          probe the running daemon (see healthcheck.hpp)
///   --check-config         read and check everything a start would, print it, exit
///   --generate-token=FILE  write a new IPC token to FILE (mode 0600, never overwritten); alone
///   --config=FILE          read key = value lines from FILE
///   --key=value            any config key; dashes mean underscores
/// The token is read from `ipc_token_file` (never from an argument), with the permission checks of
/// read_token_file. Everything is checked before anything starts.
/// `environment` holds `NAME=value` entries (what `environ` lists). On an error from a variable,
/// `*detail` (when given) is set to that variable's name, so the message can say which one.
/// @return Error{InvalidConfig} for any bad argument, file, variable or setting; Error{Io} if a
/// file cannot be read.
[[nodiscard]] Result<Startup> prepare(std::span<const std::string_view> args,
                                      std::span<const std::string_view> environment,
                                      ISyscalls& sys,
                                      std::string* detail = nullptr);

/// The same without an environment (tests, embedders).
[[nodiscard]] Result<Startup> prepare(std::span<const std::string_view> args, ISyscalls& sys);

/// The text printed for --help and after a usage error.
[[nodiscard]] std::string_view usage() noexcept;

}  // namespace wsrv::wsrvd
