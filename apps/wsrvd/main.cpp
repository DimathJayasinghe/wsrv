// SPDX-License-Identifier: Apache-2.0
// wsrvd: the WebSocket sidecar daemon (ADR-0017). This file is the composition root: it is the one
// place that creates the concrete loop, signal handling and IPC server and wires them together.
#include "base/clock.hpp"
#include "net/endpoint.hpp"
#include "net/event_loop.hpp"
#include "net/signal_watcher.hpp"
#include "net/syscalls.hpp"
#include "net/system_random.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "capi/embedded_server.hpp"
#include "wsrvd/embedded_backend.hpp"
#include "wsrvd/check_config.hpp"
#include "wsrvd/healthcheck.hpp"
#include "wsrvd/ipc_server.hpp"
#include "wsrvd/reload.hpp"
#include "wsrvd/startup.hpp"
#include "wsrvd/token_file.hpp"

namespace {

int fail_with(std::string_view what, const wsrv::Error& error) {
    std::cerr << "wsrvd: " << what << ": " << error.context << '\n';
    return 1;
}

wsrv::wsrvd::IpcServerConfig ipc_config(const wsrv::wsrvd::Startup& startup, wsrv::ILogger& logger) {
    wsrv::wsrvd::IpcServerConfig ipc;
    ipc.logger = &logger;
    if (startup.config.tcp()) {
        ipc.tcp = startup.config.ipc_endpoint();  // ADR-0038; the token is mandatory (checked at start)
    } else {
        ipc.socket_path = startup.config.socket_path();
    }
    ipc.token = startup.token;
    ipc.max_frame = startup.config.max_frame();
    ipc.hello_timeout = startup.config.hello_timeout();
    ipc.stall_timeout = startup.config.stall_timeout();
    ipc.restart_grace = startup.config.embedded().server().shutdown_grace;
    ipc.handshake_hook = startup.config.embedded().handshake_hook();
    return ipc;
}

/// ADR-0043: an `ipc_max_frame` the operator set above what a connection's outbound queue can
/// carry was lowered to it. Say so once at start: the value in the config file is not in use.
void warn_if_frame_lowered(wsrv::ILogger& log, const wsrv::wsrvd::Startup& startup) {
    if (!startup.config.max_frame_lowered()) {
        return;
    }
    log.log(wsrv::LogLevel::Warn,
            "ipc_max_frame_lowered",
            "wsrvd: ipc_max_frame is above 2 * max_message_size - 2 and was lowered to it: "
            "the daemon cannot send a larger message to a browser (raise max_message_size)");
}

/// What the admin pages say about the application (audit finding G1, ADR-0046): gauges on
/// `/metrics`, and with `ready_requires_application` a 503 on `/readyz` while nobody is connected.
/// The atomics are shared, so a scrape that arrives while the daemon shuts down reads "down", never
/// freed memory. `embedded` owns the admin listener that calls this, so it outlives every call.
wsrv::AdminExtension application_extension(const wsrv::EmbeddedServer& embedded,
                                           const wsrv::wsrvd::IpcServer& server,
                                           bool required) {
    wsrv::AdminExtension extension;
    const std::shared_ptr<const std::atomic<bool>> flag = server.application_flag();
    const std::shared_ptr<const std::atomic<std::size_t>> bytes = server.output_bytes();
    extension.metrics_text = [&embedded, flag, bytes] {
        return wsrv::wsrvd::worker_gauges_text(flag->load(std::memory_order_acquire),
                                               embedded.pending_events(),
                                               bytes->load(std::memory_order_relaxed));
    };
    if (required) {
        extension.ready = [flag] { return flag->load(std::memory_order_acquire); };
    }
    return extension;
}

/// The `ipc_ready` line: where the application can connect (the port actually bound for TCP).
void announce_ipc(wsrv::ILogger& log,
                  const wsrv::wsrvd::IpcServer& server,
                  const wsrv::wsrvd::Startup& startup) {
    if (const std::optional<wsrv::Endpoint> bound = server.tcp_endpoint()) {
        log.log(wsrv::LogLevel::Info,
                "ipc_ready",
                "wsrvd: ipc tcp " + wsrv::format_endpoint(*bound) + " ready");
    } else {
        log.log(wsrv::LogLevel::Info,
                "ipc_ready",
                "wsrvd: ipc socket " + startup.config.socket_path() + " ready");
    }
}

/// Give the WebSocket server's admin pages what only the daemon knows: whether an application is
/// connected (audit finding G1). Before start(): the I/O thread reads the extension.
wsrv::Result<void> extend_admin_pages(wsrv::EmbeddedServer& embedded,
                                      const wsrv::wsrvd::IpcServer& server,
                                      const wsrv::wsrvd::Startup& startup) {
    return embedded.set_admin_extension(
        application_extension(embedded, server, startup.config.ready_requires_application()));
}

/// Create the WebSocket server and the IPC server on `loop`, start the WebSocket threads, run the
/// loop until it is stopped, and shut everything down in the right order.
int run_daemon(wsrv::EventLoop& loop,
               wsrv::ISyscalls& sys,
               const wsrv::wsrvd::Startup& startup,
               wsrv::EmbeddedServer*& reloadable) {
    // The WebSocket side. Created (not started) first: the IPC server needs its event descriptor.
    auto embedded = wsrv::EmbeddedServer::create(startup.config.embedded());
    if (!embedded) {
        return fail_with("cannot create the WebSocket server", embedded.error());
    }
    // One logger for the whole process (ADR-0037): the server's, on stderr, at the configured level.
    wsrv::ILogger& log = (*embedded)->logger();
    wsrv::wsrvd::EmbeddedBackend backend{**embedded};
    reloadable = embedded->get();  // SIGHUP may reload TLS from now on (see serve())
    warn_if_frame_lowered(log, startup);
    if (startup.token.empty() && !startup.config.tcp()) {
        log.log(wsrv::LogLevel::Warn,
                "ipc_no_token",
                "wsrvd: no ipc_token_file; only the peer uid check protects the socket");
    }

    auto server = wsrv::wsrvd::IpcServer::create(loop, sys, backend, ipc_config(startup, log));
    if (!server) {
        return fail_with("cannot open the IPC socket", server.error());
    }
    announce_ipc(log, **server, startup);

    if (const wsrv::Result<void> extended = extend_admin_pages(**embedded, **server, startup);
        !extended) {
        return fail_with("cannot extend the admin pages", extended.error());
    }

    // Only now spawn the WebSocket threads: the signal mask is already set (see serve()), the IPC
    // socket is listening, and an application can connect before the first browser does.
    if (const wsrv::Result<void> started = (*embedded)->start(); !started) {
        log.log(wsrv::LogLevel::Error,
                "start_failed",
                "wsrvd: cannot start the WebSocket server: " + (*embedded)->start_error());
        server->reset();
        return 1;
    }
    // `listening` and `publish_listening` were logged by the server itself as each socket opened.

    const wsrv::Result<void> ran = loop.run();
    log.log(wsrv::LogLevel::Info, "shutdown", "wsrvd: stopping");
    reloadable = nullptr;  // the signal handler must not touch a server that is being closed
    // Shutdown order matters: the IPC server uses the backend's descriptor and the loop, so it
    // goes first (and removes the socket file); then the WebSocket server drains and joins.
    server->reset();
    embedded->reset();
    return ran ? 0 : fail_with("event loop failed", ran.error());
}

/// Open everything and serve until SIGINT/SIGTERM. Returns the process exit code.
int serve(const wsrv::wsrvd::Startup& startup, wsrv::ISyscalls& sys) {
    const wsrv::SteadyClock clock;
    auto loop = wsrv::EventLoop::create(sys, clock);
    if (!loop) {
        return fail_with("cannot create the event loop", loop.error());
    }
    // Signals are blocked and read from a descriptor on THIS thread, before any other thread
    // exists: threads inherit the signal mask, so the order matters (net/signal_watcher.hpp).
    // SIGHUP re-reads the TLS certificate (ADR-0019 section 6). The handler runs on this thread, in
    // the loop, so `reloadable` needs no lock: it is set and cleared on the same thread.
    wsrv::EmbeddedServer* reloadable = nullptr;
    const std::array<int, 3> signals{SIGINT, SIGTERM, SIGHUP};
    auto watcher =
        wsrv::SignalWatcher::create(**loop, sys, signals, [&loop, &reloadable](int signo) {
            if (signo == SIGHUP) {
                if (reloadable != nullptr) {
                    // A reload that worked or failed was logged by the TLS context, with the file
                    // and the reason; only "TLS is off" is said here.
                    const wsrv::wsrvd::ReloadOutcome outcome = wsrv::wsrvd::reload_tls_on_hangup(*reloadable);
                    if (outcome.skipped) {
                        reloadable->logger().log(wsrv::LogLevel::Info, "tls_reload_skipped", outcome.line);
                    }
                }
                return;
            }
            (*loop)->stop();  // graceful: the loop returns, destructors run in reverse order
        });
    if (!watcher) {
        return fail_with("cannot watch signals", watcher.error());
    }
    return run_daemon(**loop, sys, startup, reloadable);
}

/// --healthcheck (ADR-0030): one line, exit 0 or 1.
int health(const wsrv::wsrvd::Startup& startup) {
    constexpr std::chrono::milliseconds kDeadline{2000};
    const wsrv::Result<void> result =
        wsrv::wsrvd::check_health(wsrv::wsrvd::health_target(startup.config), kDeadline);
    if (!result) {
        std::cerr << "wsrvd: unhealthy: " << result.error().context << '\n';
        return 1;
    }
    std::cout << "wsrvd: healthy\n";
    return 0;
}

/// --check-config (ROADMAP D1): everything a start would check, nothing opened. The settings in
/// use on stdout, one area per line, then what a start would warn about; exit 0. When a start
/// would fail: the reason on stderr, exit 1, as a failed start does.
int check(const wsrv::wsrvd::Startup& startup, wsrv::ISyscalls& sys) {
    if (const std::optional<std::string> reason = wsrv::wsrvd::refusal(startup, sys)) {
        std::cerr << "wsrvd: the configuration is not usable: " << *reason << '\n';
        return 1;
    }
    std::cout << "wsrvd: the configuration is usable (nothing was opened: ports are bound at start)\n"
              << wsrv::wsrvd::describe(startup);
    const std::vector<std::string> warnings = wsrv::wsrvd::config_warnings(startup);
    if (!warnings.empty()) {
        std::cout << "warnings:\n";
        for (const std::string& warning : warnings) {
            std::cout << "  - " << warning << '\n';
        }
    }
    return 0;
}

/// --generate-token=FILE (ADR-0038 section 3): a new random token in FILE, mode 0600. The token is
/// never printed; the path is, so the operator sees what was done and where.
int generate(const std::string& path, wsrv::ISyscalls& sys) {
    wsrv::SystemRandom random;
    const wsrv::Result<void> done = wsrv::wsrvd::generate_token_file(sys, random, path);
    if (!done) {
        std::cerr << "wsrvd: cannot create the token file " << path << ": " << done.error().context << '\n';
        return 1;
    }
    std::cout << "wsrvd: wrote a new token to " << path << " (mode 0600)\n";
    return 0;
}

int run(const std::vector<std::string_view>& args, const std::vector<std::string_view>& environment) {
    wsrv::LinuxSyscalls sys;
    std::string detail;
    const auto startup = wsrv::wsrvd::prepare(args, environment, sys, &detail);
    if (!startup) {
        const int code = fail_with("cannot start", startup.error());
        if (!detail.empty()) {
            std::cerr << "wsrvd: the setting came from the environment variable " << detail << '\n';
        }
        std::cerr << '\n' << wsrv::wsrvd::usage();
        return code;
    }
    if (startup->help) {
        std::cout << wsrv::wsrvd::usage();
        return 0;
    }
    if (!startup->generate_token.empty()) {
        return generate(startup->generate_token, sys);
    }
    if (startup->healthcheck) {
        return health(*startup);
    }
    if (startup->check_config) {
        return check(*startup, sys);
    }
    return serve(*startup, sys);
}

}  // namespace

int main(int argc, char** argv, char** envp) {
    try {
        const std::vector<std::string_view> args{argv + 1, argv + argc};
        std::vector<std::string_view> environment;
        for (char** entry = envp; entry != nullptr && *entry != nullptr; ++entry) {
            environment.emplace_back(*entry);
        }
        return run(args, environment);
    } catch (const std::exception& error) {
        // Only startup can reach here (allocation while parsing); report it, never swallow it.
        std::cerr << "wsrvd: fatal: " << error.what() << '\n';
        return 1;
    }
}
