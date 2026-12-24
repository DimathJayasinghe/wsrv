// SPDX-License-Identifier: Apache-2.0
// `wsrvd --check-config` (ROADMAP D1): what a start would use, printed for a person, and what a
// start would warn about, before anything is opened. What must hold: the settings come through the
// same layers as a start (environment, files, flags); a secret is never printed, only whether it is
// set; the warnings are the conditions the start-up log events report, so the check and the daemon
// cannot disagree about what is risky.
#include "wsrvd/check_config.hpp"

#include "base/bytes.hpp"
#include "net/syscalls.hpp"
#include "support/fake_syscalls.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <stdlib.h>  // mkdtemp
#include <sys/stat.h>

#include "wsrvd/startup.hpp"
#include "wsrvd/token_format.hpp"

namespace {

namespace fs = std::filesystem;
using wsrv::test::FakeSyscalls;
using wsrv::wsrvd::config_warnings;
using wsrv::wsrvd::describe;
using wsrv::wsrvd::prepare;
using wsrv::wsrvd::refusal;
using wsrv::wsrvd::Startup;

/// A valid generated token whose random part is `fill` repeated (three different ones are needed:
/// the IPC, publish and admin tokens must differ, ADR-0041).
std::string token_of(std::uint8_t fill) {
    std::array<std::byte, wsrv::wsrvd::kGeneratedTokenRandomBytes> bytes{};
    bytes.fill(static_cast<std::byte>(fill));
    return wsrv::wsrvd::format_generated_token(bytes);
}

struct CheckConfigTest : public ::testing::Test {
    FakeSyscalls sys;
    std::string dir;
    void SetUp() override {
        std::string pattern = (fs::temp_directory_path() / "wsrv-check-XXXXXX").string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        dir = pattern;
    }
    void TearDown() override {
        std::error_code ignored;
        fs::remove_all(dir, ignored);
    }
    [[nodiscard]] std::string write(const std::string& name, const std::string& content) const {
        const std::string path = dir + "/" + name;
        {
            std::ofstream file{path, std::ios::binary};
            file << content << '\n';
        }
        EXPECT_EQ(::chmod(path.c_str(), 0600), 0);
        return path;
    }
    [[nodiscard]] Startup run(std::vector<std::string> args,
                              std::vector<std::string> environment = {}) {
        const std::vector<std::string_view> arg_views{args.begin(), args.end()};
        const std::vector<std::string_view> env_views{environment.begin(), environment.end()};
        auto startup = prepare(arg_views, env_views, sys);
        EXPECT_TRUE(startup.has_value());
        return startup ? std::move(*startup) : Startup{};
    }
};

bool any_contains(const std::vector<std::string>& lines, std::string_view text) {
    return std::ranges::any_of(
        lines, [&](const std::string& line) { return line.find(text) != std::string::npos; });
}

TEST_F(CheckConfigTest, TheFlagIsAModeOfItsOwn) {
    const Startup startup = run({"--check-config", "--ipc-socket=/run/x.sock"});
    EXPECT_TRUE(startup.check_config);
    EXPECT_FALSE(startup.healthcheck);
}

TEST_F(CheckConfigTest, TheSettingsComeThroughEveryLayerLikeAStart) {
    const std::string file = write("wsrvd.conf", "listen_port = 7000\nthreads = 2");
    const Startup startup = run({"--config=" + file, "--allow-origin=https://app.example.com"},
                                {"WSRVD_IPC_SOCKET=/run/wsrv/ipc.sock", "WSRVD_LISTEN_PORT=6000"});
    const std::string text = describe(startup);
    EXPECT_NE(text.find(":7000"), std::string::npos) << "the file overrides the environment\n"
                                                     << text;
    EXPECT_NE(text.find("2 threads"), std::string::npos) << text;
    EXPECT_NE(text.find("https://app.example.com"), std::string::npos) << text;
    EXPECT_NE(text.find("/run/wsrv/ipc.sock"), std::string::npos) << text;
}

TEST_F(CheckConfigTest, TheHandshakeTimeoutIsShownAndComesFromTheFlagOrTheEnvironment) {
    const Startup by_flag = run({"--handshake-timeout-ms=12000"}, {"WSRVD_IPC_SOCKET=/run/x.sock"});
    EXPECT_NE(describe(by_flag).find("handshake_timeout_ms 12000"), std::string::npos)
        << describe(by_flag);
    const Startup by_env =
        run({}, {"WSRVD_IPC_SOCKET=/run/x.sock", "WSRVD_HANDSHAKE_TIMEOUT_MS=8000"});
    EXPECT_NE(describe(by_env).find("handshake_timeout_ms 8000"), std::string::npos)
        << describe(by_env);
}

TEST_F(CheckConfigTest, ASecretIsNeverPrintedOnlyWhetherItIsSet) {
    const std::string ipc = token_of(1);
    const std::string publish = token_of(2);
    const std::string admin = token_of(3);
    const Startup startup = run({"--ipc-port=9300",
                                 "--ipc-token-file=" + write("ipc.token", ipc),
                                 "--broker=true",
                                 "--publish-port=9200",
                                 "--publish-token-file=" + write("publish.token", publish),
                                 "--admin-port=9101",
                                 "--admin-token-file=" + write("admin.token", admin),
                                 "--allow-origin=https://app.example.com"});
    const std::string text = describe(startup);
    for (const std::string& secret : {ipc, publish, admin}) {
        EXPECT_EQ(text.find(secret), std::string::npos) << "a token was printed:\n" << text;
        EXPECT_EQ(text.find(secret.substr(6, 16)), std::string::npos) << "part of a token";
    }
    EXPECT_NE(text.find("<set>"), std::string::npos) << text;
    for (const std::string& line : config_warnings(startup)) {
        for (const std::string& secret : {ipc, publish, admin}) {
            EXPECT_EQ(line.find(secret), std::string::npos) << line;
        }
    }
}

TEST_F(CheckConfigTest, AConfigurationNothingCanConnectToIsCalledOut) {
    // No allow_origin and no allow_missing_origin: every upgrade is refused with 403.
    const auto warnings = config_warnings(run({"--ipc-socket=/run/x.sock"}));
    EXPECT_TRUE(any_contains(warnings, "allow_origin")) << warnings.size();
    EXPECT_TRUE(any_contains(warnings, "403"));
}

TEST_F(CheckConfigTest, TheStartUpWarningsAreReportedBeforeTheStart) {
    const Startup exposed = run({"--ipc-socket=/run/x.sock",
                                 "--listen-host=0.0.0.0",
                                 "--allow-origin=https://app.example.com",
                                 "--allow-missing-origin=true",
                                 "--admin-host=0.0.0.0",
                                 "--admin-port=9101"});
    const auto warnings = config_warnings(exposed);
    EXPECT_TRUE(any_contains(warnings, "ipc_token_file")) << "ipc_no_token at start";
    EXPECT_TRUE(any_contains(warnings, "admin")) << "admin_exposed at start";
    EXPECT_TRUE(any_contains(warnings, "allow_missing_origin"));
    EXPECT_TRUE(any_contains(warnings, "TLS")) << "plain ws:// on a public address";
}

TEST_F(CheckConfigTest, ACarefulConfigurationHasNoWarnings) {
    const Startup careful = run({"--ipc-socket=/run/x.sock",
                                 "--ipc-token-file=" + write("ipc.token", token_of(4)),
                                 "--listen-host=127.0.0.1",
                                 "--allow-origin=https://app.example.com",
                                 "--admin-port=9101"});
    const auto warnings = config_warnings(careful);
    EXPECT_TRUE(warnings.empty()) << warnings.front();
}

TEST_F(CheckConfigTest, WhatAStartWouldRefuseIsRefusedHere) {
    wsrv::LinuxSyscalls real;
    const std::string socket_dir = dir + "/sockets";
    ASSERT_EQ(::mkdir(socket_dir.c_str(), 0700), 0);
    const Startup usable =
        run({"--ipc-socket=" + socket_dir + "/ipc.sock",
             "--allow-origin=https://app.example.com",
             "--listen-port=1"});  // binding it would fail; the check does not bind
    EXPECT_FALSE(refusal(usable, real).has_value()) << refusal(usable, real).value_or("");

    { std::ofstream{socket_dir + "/ipc.sock"} << "x"; }  // a file where the socket goes
    const auto file_there = refusal(usable, real);
    ASSERT_TRUE(file_there.has_value());
    EXPECT_NE(file_there->find("not a socket"), std::string::npos) << *file_there;
    ASSERT_EQ(::unlink((socket_dir + "/ipc.sock").c_str()), 0);

    ASSERT_EQ(::chmod(socket_dir.c_str(), 0777), 0);  // a start refuses this directory
    const auto open_dir = refusal(usable, real);
    ASSERT_TRUE(open_dir.has_value());
    EXPECT_NE(open_dir->find("writable by group or others"), std::string::npos) << *open_dir;

    const Startup bad_setting = run({"--ipc-socket=/run/x.sock", "--proxy-protocol=true"});
    const auto setting = refusal(bad_setting, real);
    ASSERT_TRUE(setting.has_value());
    EXPECT_NE(setting->find("proxy_protocol_from"), std::string::npos) << *setting;
}

TEST_F(CheckConfigTest, TheProxyProtocolIsShownWithItsBalancers) {  // ADR-0045
    const Startup startup = run({"--ipc-socket=/run/x.sock",
                                 "--allow-origin=https://app.example.com",
                                 "--proxy-protocol-from=10.0.0.0/16",
                                 "--proxy-protocol-from=2001:db8::/32",
                                 "--trusted-proxy=198.51.100.0/24",
                                 "--proxy-protocol=true"});
    const std::string text = describe(startup);
    EXPECT_NE(text.find("10.0.0.0/16"), std::string::npos) << text;
    EXPECT_NE(text.find("2001:db8::/32"), std::string::npos) << text;
    EXPECT_NE(text.find("proxy_protocol on from 10.0.0.0/16, 2001:db8::/32"), std::string::npos)
        << text;
    EXPECT_NE(text.find("trusted_proxy 198.51.100.0/24"), std::string::npos) << text;
    EXPECT_TRUE(any_contains(config_warnings(startup), "admin_port")) << "the healthcheck caveat";
}

}  // namespace
