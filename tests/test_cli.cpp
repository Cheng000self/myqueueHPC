/**
 * @file test_cli.cpp
 * @brief CLI integration tests for config reset and log argument parsing
 */

#include <gtest/gtest.h>

#include "myqueue/cluster_config.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace myqueue {
namespace testing {

namespace {

struct CommandResult {
    int exit_code = -1;
    std::string output;
};

std::string shellQuote(const std::string& input) {
    std::string quoted = "'";
    for (char c : input) {
        if (c == '\'') {
            quoted += "'\\''";
        } else {
            quoted += c;
        }
    }
    quoted += "'";
    return quoted;
}

CommandResult runCommand(const std::string& command) {
    CommandResult result;
    FILE* pipe = popen(command.c_str(), "r");
    if (pipe == nullptr) {
        result.output = "failed to spawn command";
        return result;
    }

    std::array<char, 4096> buffer{};
    while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) {
        result.output += buffer.data();
    }

    const int rc = pclose(pipe);
    if (rc >= 0 && WIFEXITED(rc)) {
        result.exit_code = WEXITSTATUS(rc);
    }
    return result;
}

std::string executableDirectory() {
    char path[PATH_MAX] = {0};
    const ssize_t len = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (len <= 0) {
        return ".";
    }
    path[len] = '\0';
    std::string full_path(path);
    const std::size_t slash = full_path.find_last_of('/');
    return slash == std::string::npos ? "." : full_path.substr(0, slash);
}

std::string readFile(const std::string& path) {
    std::ifstream file(path);
    std::stringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

class CliTest : public ::testing::Test {
protected:
    void SetUp() override {
        char dir_template[] = "/tmp/myqueue_cli_test_XXXXXX";
        char* created = mkdtemp(dir_template);
        ASSERT_NE(created, nullptr);
        temp_dir_ = created;
        myqueue_path_ = executableDirectory() + "/myqueue";
        ASSERT_EQ(access(myqueue_path_.c_str(), X_OK), 0);
    }

    void TearDown() override {
        const std::string cleanup = "rm -rf " + shellQuote(temp_dir_);
        (void)std::system(cleanup.c_str());
    }

    std::string writeConfigTemplate() const {
        const std::string config_path = temp_dir_ + "/config.json";
        ClusterConfig::defaultConfig().saveToFile(config_path);
        return config_path;
    }

    std::string commandPrefix() const {
        return shellQuote(myqueue_path_);
    }

    std::string temp_dir_;
    std::string myqueue_path_;
};

TEST_F(CliTest, ConfigResetWritesBuiltInDefaultTemplate) {
    const std::string config_path = temp_dir_ + "/config.json";
    const auto result = runCommand(
        commandPrefix() + " config reset --config " + shellQuote(config_path) + " 2>&1");

    ASSERT_EQ(result.exit_code, 0) << result.output;

    const ClusterConfig loaded = ClusterConfig::loadFromFile(config_path);
    EXPECT_EQ(loaded.central_socket_path, "~/.myqueue/run/central.sock");
    EXPECT_EQ(loaded.control_plane.mode, "auto");
    EXPECT_EQ(loaded.status_sync.mode, "control_plane_push");

    const std::string content = readFile(config_path);
    EXPECT_NE(content.find("\"_comment\""), std::string::npos);
    EXPECT_NE(content.find("\"socket_path\": \"~/.myqueue/run/central.sock\""), std::string::npos);
}

TEST_F(CliTest, ConfigResetRequiresForceToOverwrite) {
    const std::string config_path = temp_dir_ + "/config.json";

    auto result = runCommand(
        commandPrefix() + " config reset --config " + shellQuote(config_path) + " 2>&1");
    ASSERT_EQ(result.exit_code, 0) << result.output;

    result = runCommand(
        commandPrefix() + " config reset --config " + shellQuote(config_path) + " 2>&1");
    ASSERT_NE(result.exit_code, 0);
    EXPECT_NE(result.output.find("use --force to overwrite"), std::string::npos);

    result = runCommand(
        commandPrefix() + " config reset --config " + shellQuote(config_path) + " --force 2>&1");
    EXPECT_EQ(result.exit_code, 0) << result.output;
}

TEST_F(CliTest, LogCommandAcceptsConfigOptionAfterTaskId) {
    const std::string config_path = writeConfigTemplate();
    const auto result = runCommand(
        commandPrefix() + " log 1 --config " + shellQuote(config_path) + " 2>&1");

    ASSERT_NE(result.exit_code, 0);
    EXPECT_NE(result.output.find("Cannot connect to server"), std::string::npos);
    EXPECT_EQ(result.output.find("Unexpected extra argument"), std::string::npos);
    EXPECT_EQ(result.output.find("Task ID cannot be combined with --system"), std::string::npos);
}

TEST_F(CliTest, SystemLogCommandAcceptsGlobalClusterOptions) {
    const std::string config_path = writeConfigTemplate();
    const auto result = runCommand(
        commandPrefix() +
        " log --system central --config " + shellQuote(config_path) +
        " --control-plane-mode auto --status-sync-mode control_plane_push --tail 10 2>&1");

    ASSERT_NE(result.exit_code, 0);
    EXPECT_NE(result.output.find("Cannot connect to server"), std::string::npos);
    EXPECT_EQ(result.output.find("Unexpected extra argument"), std::string::npos);
}

TEST_F(CliTest, WorkerctlLogAcceptsConfigOptionForSystemLogs) {
    const std::string config_path = writeConfigTemplate();
    const auto result = runCommand(
        commandPrefix() + " workerctl log --system server --config " +
        shellQuote(config_path) + " --json 2>&1");

    ASSERT_NE(result.exit_code, 0);
    EXPECT_NE(result.output.find("Worker is not running"), std::string::npos);
    EXPECT_EQ(result.output.find("Unexpected extra argument"), std::string::npos);
}

TEST_F(CliTest, WorkerctlTaskLogAcceptsConfigOptionAfterTaskId) {
    const std::string config_path = writeConfigTemplate();
    const auto result = runCommand(
        commandPrefix() + " workerctl log 7 --config " + shellQuote(config_path) + " 2>&1");

    ASSERT_NE(result.exit_code, 0);
    EXPECT_NE(result.output.find("Worker is not running"), std::string::npos);
    EXPECT_EQ(result.output.find("Unexpected extra argument"), std::string::npos);
}

} // namespace

} // namespace testing
} // namespace myqueue
