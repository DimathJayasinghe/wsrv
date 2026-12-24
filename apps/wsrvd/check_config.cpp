// SPDX-License-Identifier: Apache-2.0
#include "wsrvd/check_config.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string_view>

#include "base/log_format.hpp"
#include "base/logger.hpp"
#include "capi/embedded_config.hpp"
#include "capi/embedded_server.hpp"
#include "net/endpoint.hpp"
#include "net/unix_listener.hpp"

namespace wsrv::wsrvd {

namespace {

constexpr std::size_t kLabelWidth = 18;

/// Whether a secret is set, never the secret itself.
[[nodiscard]] std::string_view secret(const std::string& value) noexcept {
    return value.empty() ? "none" : "<set>";
}

[[nodiscard]] std::string_view level_text(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Trace:
        return "trace";
    case LogLevel::Debug:
        return "debug";
    case LogLevel::Info:
        return "info";
    case LogLevel::Warn:
        return "warn";
    case LogLevel::Error:
        return "error";
    }
    return "info";
}

/// The address the server would parse, or nothing for a host the check refuses anyway.
[[nodiscard]] std::optional<Endpoint> literal(const std::string& host, std::uint16_t port) {
    const Result<Endpoint> parsed = parse_endpoint(host, port);
    return parsed ? std::optional<Endpoint>{*parsed} : std::nullopt;
}

/// Not loopback, so reachable from other machines (what the exposure warnings mean).
[[nodiscard]] bool reachable_from_outside(const std::string& host) {
    const std::optional<Endpoint> endpoint = literal(host, 0);
    return endpoint && !is_loopback(*endpoint);
}

[[nodiscard]] std::string host_port(const std::string& host, std::uint16_t port) {
    const std::optional<Endpoint> endpoint = literal(host, port);
    return endpoint ? format_endpoint(*endpoint) : host + ":" + std::to_string(port);
}

/// A trusted_proxy entry as one writes it: `10.0.0.0/8`, `2001:db8::/32`. IPv4 ranges are kept as
/// IPv4-mapped IPv6 inside the server (ADR-0029), so they are turned back here.
template <class Net> [[nodiscard]] std::string format_net(const Net& net) {
    const auto& wide = net.address;
    const bool mapped = std::all_of(wide.begin(), wide.begin() + 10, [](auto b) { return b == 0; }) &&
                        wide[10] == 0xFF && wide[11] == 0xFF && net.prefix >= 96;
    Endpoint endpoint;
    unsigned prefix = net.prefix;
    if (mapped) {
        std::copy_n(wide.begin() + 12, 4, endpoint.address.begin());
        prefix -= 96;
    } else {
        endpoint.v6 = true;
        endpoint.address = wide;
    }
    std::string text = format_endpoint(endpoint);  // "10.0.0.0:0" or "[2001:db8::]:0"
    text.erase(text.rfind(':'));
    if (endpoint.v6) {
        text = text.substr(1, text.size() - 2);
    }
    return text + "/" + std::to_string(prefix);
}

void line(std::string& out, std::string_view label, const std::string& value) {
    out += "  ";
    out += label;
    out.append(kLabelWidth > label.size() ? kLabelWidth - label.size() : 1, ' ');
    out += value;
    out += '\n';
}

[[nodiscard]] std::string join(const std::vector<std::string>& items) {
    std::string out;
    for (const std::string& item : items) {
        out += out.empty() ? "" : ", ";
        out += item;
    }
    return out.empty() ? "none" : out;
}

[[nodiscard]] std::string websocket_line(const EmbeddedConfig& embedded) {
    const std::size_t threads = embedded.server().threads;
    const std::string text = host_port(embedded.host(), embedded.port()) +
                       (embedded.port() == 0 ? " (port 0: the kernel picks one at start)" : "") +
                       ", " + std::to_string(threads) + (threads == 1 ? " thread" : " threads");
    return text + (embedded.tls_requested() ? ", TLS (certificate " + embedded.tls_cert() + ")"
                                            : ", plain ws:// (no TLS)");
}

[[nodiscard]] std::string origins_line(const ServerConfig& server) {
    const HandshakeConfig& handshake = server.handshake;
    if (handshake.allow_any_origin) {
        return "any (the Origin check is off)";
    }
    return "allow_origin " + join(handshake.allowed_origins) + "; without an Origin header: " +
           (handshake.allow_missing_origin ? "accepted" : "refused");
}

[[nodiscard]] std::string application_line(const Startup& startup) {
    const std::string transport = startup.config.tcp()
                                      ? "tcp " + format_endpoint(startup.config.ipc_endpoint())
                                      : "unix socket " + startup.config.socket_path();
    return transport + ", token " + std::string{secret(startup.token)};
}

[[nodiscard]] std::string admin_line(const EmbeddedConfig& embedded) {
    if (!embedded.admin_requested()) {
        return "off";
    }
    return host_port(embedded.admin_host(), embedded.admin_port()) + ", /metrics token " +
           std::string{secret(embedded.admin_token())};
}

[[nodiscard]] std::string publish_line(const EmbeddedConfig& embedded) {
    const std::string broker = embedded.broker_enabled() ? "broker on" : "broker off";
    if (!embedded.publish_requested()) {
        return "off (" + broker + ")";
    }
    return host_port(embedded.publish_host(), embedded.publish_port()) + ", token " +
           std::string{secret(embedded.publish_token())} + " (" + broker + ")";
}

[[nodiscard]] std::string limits_line(const ServerConfig& server) {
    return "max_connections " + std::to_string(server.max_connections) + ", per IP " +
           std::to_string(server.max_connections_per_ip) + " (" +
           std::to_string(server.max_new_connections_per_ip_per_second) + " new/s), " +
           "max_message_size " + std::to_string(server.session.assembler.max_message_size) +
           ", max_buffered_bytes " + std::to_string(server.max_buffered_bytes) +
           ", handshake_timeout_ms " + std::to_string(server.handshake_timeout.count());
}

[[nodiscard]] std::string client_line(const ServerConfig& server) {
    const auto nets = [](const auto& list) {
        std::vector<std::string> out;
        out.reserve(list.size());
        for (const auto& net : list) {
            out.push_back(format_net(net));
        }
        return join(out);
    };
    const std::string text = "trusted_proxy " + nets(server.trusted_proxies) + " (header " +
                       server.client_ip_header + "); proxy_protocol ";
    return text + (server.proxy_protocol
                       ? "on from " + nets(server.proxy_protocol_from)
                       : std::string{"off"});
}

[[nodiscard]] std::string logging_line(const EmbeddedConfig& embedded) {
    return std::string{level_text(embedded.log_level())} + ", " +
           (embedded.log_format() == LogFormat::Json ? "json" : "logfmt") + ", " +
           (embedded.log_stream() == LogStream::Stdout ? "stdout" : "stderr");
}

void origin_warnings(const HandshakeConfig& handshake, std::vector<std::string>& out) {
    if (handshake.allow_any_origin) {
        out.emplace_back("the Origin check is off: any web page can open a connection with your "
                         "users' cookies (cross-site WebSocket hijacking)");
    } else if (handshake.allowed_origins.empty() && !handshake.allow_missing_origin) {
        out.emplace_back("no allow_origin: every upgrade will be refused with 403; set "
                         "allow_origin to the origin of your page, for example "
                         "https://app.example.com");
    } else if (handshake.allowed_origins.empty()) {
        out.emplace_back("no allow_origin: browsers are refused with 403; only clients that send "
                         "no Origin header (scripts, curl) can connect");
    } else if (handshake.allow_missing_origin) {
        out.emplace_back("allow_missing_origin=true: clients that send no Origin header (scripts, "
                         "curl) are accepted; remove it for a browser-only site");
    }
}

void ipc_warnings(const Startup& startup, std::vector<std::string>& out) {
    if (!startup.config.tcp() && startup.token.empty()) {
        out.emplace_back("no ipc_token_file: only the peer uid check protects the IPC socket "
                         "(ipc_no_token at start)");
    }
    if (startup.config.tcp() && !is_loopback(startup.config.ipc_endpoint())) {
        out.emplace_back("the TCP IPC link is not on loopback and is not encrypted: reach it only "
                         "over a private network or a tunnel (ipc_plaintext at start)");
    }
    if (startup.config.max_frame_lowered()) {
        out.emplace_back("ipc_max_frame is above 2 * max_message_size - 2 and will be lowered to "
                         "it (ipc_max_frame_lowered at start)");
    }
}

void listener_warnings(const EmbeddedConfig& embedded, std::vector<std::string>& out) {
    if (reachable_from_outside(embedded.host()) && !embedded.tls_requested()) {
        out.emplace_back("the WebSocket port is reachable from other machines in plain ws://: put "
                         "TLS in front (a reverse proxy) or set tls_cert and tls_key");
    }
    if (embedded.admin_requested() && reachable_from_outside(embedded.admin_host())) {
        out.emplace_back(embedded.admin_token().empty()
                             ? "the admin port is not on loopback and has no authentication: set "
                               "admin_token_file or keep it on loopback (admin_exposed at start)"
                             : "the admin port is not on loopback: its token travels in clear "
                               "text");
    }
    if (embedded.publish_requested() && reachable_from_outside(embedded.publish_host())) {
        out.emplace_back("the publish port is not on loopback: its token travels in clear text "
                         "unless a TLS proxy or a private network protects it (publish_exposed at "
                         "start)");
    }
}

void proxy_warnings(const EmbeddedConfig& embedded, std::vector<std::string>& out) {
    if (embedded.server().proxy_protocol && !embedded.admin_requested()) {
        out.emplace_back("proxy_protocol without admin_port: wsrvd --healthcheck then probes the "
                         "WebSocket port from loopback, which is not a balancer, so every probe is "
                         "counted as rejected_proxy_untrusted; set admin_port");
    }
}

void limit_warnings(const ServerConfig& server, std::vector<std::string>& out) {
    if (server.max_connections_per_ip == 0 && server.max_new_connections_per_ip_per_second == 0) {
        out.emplace_back("the per-IP limits are off: one address can open max_connections "
                         "connections; behind a proxy, list it in trusted_proxy instead");
    }
}

}  // namespace

std::optional<std::string> refusal(const Startup& startup, ISyscalls& sys) {
    auto embedded = EmbeddedServer::create(startup.config.embedded());
    if (!embedded) {
        return std::string{embedded.error().context};
    }
    if (const Result<void> checked = (*embedded)->check(); !checked) {
        const std::string& reason = (*embedded)->start_error();
        return reason.empty() ? std::string{checked.error().context} : reason;
    }
    if (!startup.config.tcp()) {
        if (const Result<void> socket = UnixListener::check(sys, startup.config.socket_path());
            !socket) {
            return std::string{socket.error().context};
        }
    }
    return std::nullopt;
}

std::string describe(const Startup& startup) {
    const EmbeddedConfig& embedded = startup.config.embedded();
    std::string out;
    line(out, "websocket", websocket_line(embedded));
    line(out, "origins", origins_line(embedded.server()));
    line(out, "application", application_line(startup));
    line(out, "admin", admin_line(embedded));
    line(out, "publish", publish_line(embedded));
    line(out, "limits", limits_line(embedded.server()));
    line(out, "client address", client_line(embedded.server()));
    line(out, "compression", embedded.permessage_deflate() ? "permessage-deflate on" : "off");
    line(out, "logging", logging_line(embedded));
    return out;
}

std::vector<std::string> config_warnings(const Startup& startup) {
    const EmbeddedConfig& embedded = startup.config.embedded();
    std::vector<std::string> out;
    origin_warnings(embedded.server().handshake, out);
    ipc_warnings(startup, out);
    listener_warnings(embedded, out);
    proxy_warnings(embedded, out);
    limit_warnings(embedded.server(), out);
    return out;
}

}  // namespace wsrv::wsrvd
