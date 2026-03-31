/**
 * @file main.cpp
 * @brief myqueue - GPU Task Queue System CLI Entry Point
 *
 * 用户级别的GPU计算任务队列系统命令行入口
 *
 * 命令:
 *   myqueue server [--log <path>] [--gpumemory <MB>] [--cpuusage <percent>] [--init]
 *   myqueue sb <script> [--ncpu N] [--ngpu M] [--cpus "x,y"] [--gpus "x,y"] [-w <dir>] [-ws <file>]
 *   myqueue sq [all]
 *   myqueue del <id> | <start>-<end> | all
 *   myqueue init
 */

#include "myqueue/config.h"
#include "myqueue/cluster_config.h"
#include "myqueue/cluster_server.h"
#include "myqueue/base64.h"
#include "myqueue/server.h"
#include "myqueue/errors.h"
#include "myqueue/ipc_client.h"
#include "myqueue/protocol.h"
#include "myqueue/task_queue.h"
#include "myqueue/resource_monitor.h"
#include "myqueue/service_runtime.h"
#include "json.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <limits.h>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <signal.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>
#include <sys/stat.h>
#include <sys/wait.h>

namespace myqueue {

// Version information
const char* VERSION = "1.0.1";
const char* AUTHOR = "rcz";

// ANSI color codes
namespace Color {
    inline bool isTerminal() {
        const char* myqueue_color = std::getenv("MYQUEUE_COLOR");
        if (myqueue_color != nullptr && std::string(myqueue_color) == "never") {
            return false;
        }
        if (myqueue_color != nullptr && std::string(myqueue_color) == "always") {
            return true;
        }

        const char* force_color = std::getenv("CLICOLOR_FORCE");
        if (force_color != nullptr && std::string(force_color) != "0") {
            return true;
        }
        force_color = std::getenv("FORCE_COLOR");
        if (force_color != nullptr && std::string(force_color) != "0") {
            return true;
        }

        if (isatty(fileno(stdout)) != 0 || isatty(fileno(stderr)) != 0) {
            return true;
        }

        const char* term = std::getenv("TERM");
        if (term != nullptr && std::string(term) == "dumb") {
            return false;
        }

        return true;
    }

    inline std::string green() { return isTerminal() ? "\033[32m" : ""; }
    inline std::string yellow() { return isTerminal() ? "\033[33m" : ""; }
    inline std::string red() { return isTerminal() ? "\033[31m" : ""; }
    inline std::string cyan() { return isTerminal() ? "\033[36m" : ""; }
    inline std::string blue() { return isTerminal() ? "\033[34m" : ""; }
    inline std::string magenta() { return isTerminal() ? "\033[35m" : ""; }
    inline std::string gray() { return isTerminal() ? "\033[90m" : ""; }
    inline std::string white() { return isTerminal() ? "\033[37m" : ""; }
    inline std::string dim() { return isTerminal() ? "\033[2m" : ""; }
    inline std::string bold() { return isTerminal() ? "\033[1m" : ""; }
    inline std::string reset() { return isTerminal() ? "\033[0m" : ""; }
}

void printVersion() {
    std::cout << "myqueue version " << VERSION << "\n"
              << "Author: " << AUTHOR << "\n"
              << "A central/worker task queue system for GPU and CPU workloads.\n";
}

void printUsage(const char* program) {
    std::cout << "Usage: " << program << " <command> [options]\n"
              << "\n"
              << "Commands:\n"
              << "  server    Start the management-node central server\n"
              << "  worker    Start the compute-node worker daemon (or remote via --node)\n"
              << "  worker-stop Stop the compute-node worker daemon (or remote via --node)\n"
              << "  workerctl Internal worker control commands (used via SSH)\n"
              << "  status    Show central/worker service status\n"
              << "  config    Manage cluster configuration templates\n"
              << "  restart   Restart central/worker services\n"
              << "  stop      Stop the running server\n"
              << "  init      Initialize/reset myqueue data (clear all tasks)\n"
              << "  sb        Submit a task to the queue\n"
              << "  sq        Query the task queue (sq all: show all including completed)\n"
              << "            Options: -s, --summary (show only summary line)\n"
              << "                     -d, --detail (show full WORKDIR path)\n"
              << "  pause     Pause task(s) while keeping them in the queue\n"
              << "  resume    Resume paused task(s) back into scheduling\n"
              << "  del       Delete task(s) from the queue (del all: delete all tasks)\n"
              << "  info      Show detailed task information\n"
              << "  log       Show task or system log output\n"
              << "  res       Show current resource status (default: concise summary)\n"
              << "\n"
              << "Server options:\n"
              << "  --log <path>         Write logs to the specified directory\n"
              << "  --joblog             Enable job log output to workdir (default: off)\n"
              << "  --gpumemory <MB>     GPU busy threshold (default: 2000MB)\n"
              << "  --gpubusymethod <m>  GPU busy policy: memory_threshold | process_count | memory_or_process\n"
              << "  --gputasks <N>       GPU task/process threshold for process-based policies (default: 1)\n"
              << "  --cpuusage <percent> CPU idle threshold (default: 40%)\n"
              << "  --excpus \"x,y,z\"     Exclude specific CPU cores from scheduling\n"
              << "  --exgpus \"x,y,z\"     Exclude specific GPU devices from scheduling\n"
              << "  --foreground         Run in foreground (don't daemonize)\n"
              << "  --init               Initialize queue data before starting\n"
              << "\n"
              << "Submit options:\n"
              << "  --ncpu N             Number of CPU cores (default: 1)\n"
              << "  --ngpu N             Number of GPU devices (default: 1)\n"
              << "  --cpus \"x,y,z\"       Specific CPU cores to use\n"
              << "  --gpus \"x,y,z\"       Specific GPU devices to use\n"
              << "  -w, --workdir <path> Working directory for the task\n"
              << "  -ws, --workdirs <file> File containing list of working directories\n"
              << "  --logfile <name>     Job log file name (default: job.log when enabled)\n"
              << "\n"
              << "Cluster options:\n"
              << "  --config <path>      Override cluster config JSON (default: ~/.myqueue/config.json)\n"
              << "  --control-plane-mode Override control-plane mode for this command: ssh | persistent_tcp | auto\n"
              << "  --status-sync-mode   Override status-sync mode for this command: ssh_polling | shared_file | control_plane_push\n"
              << "  --node <name>        Pin a task or batch strictly to a specific node in cluster mode\n"
              << "                       worker/worker-stop also accept --node <name|all>\n"
              << "  -d, --detail         Show detailed per-node/per-GPU output\n"
              << "  --force              Force stop/restart even if tasks are active\n"
              << "\n"
              << "Delete options:\n"
              << "  <id>                 Delete task with specific ID\n"
              << "  <start>-<end>        Delete tasks in ID range\n"
              << "  all                  Delete all tasks (running, pending, completed)\n"
              << "\n"
              << "Log options:\n"
              << "  -n, --tail <lines>   Show last N lines only\n"
              << "  --system <scope>     Show system logs: central | worker | server\n"
              << "  --node <name>        Required for worker/server system logs via central\n"
              << "\n"
              << "Config options:\n"
              << "  config reset [--config <path>] [--force]\n"
              << "                       Rewrite the cluster config with the built-in default template\n"
              << "\n"
              << "  " << program << " --version\n";
}

// Parse comma-separated integers
std::vector<int> parseIntList(const std::string& str) {
    std::vector<int> result;
    std::stringstream ss(str);
    std::string item;
    while (std::getline(ss, item, ',')) {
        try {
            result.push_back(std::stoi(item));
        } catch (...) {
            // Skip invalid entries
        }
    }
    return result;
}

std::vector<std::string> parseStringList(const std::string& str) {
    std::vector<std::string> result;
    std::stringstream ss(str);
    std::string item;
    while (std::getline(ss, item, ',')) {
        size_t start = item.find_first_not_of(" \t");
        if (start == std::string::npos) {
            continue;
        }
        size_t end = item.find_last_not_of(" \t");
        result.push_back(item.substr(start, end - start + 1));
    }
    return result;
}

int parseIntegerOptionOrThrow(const std::string& raw_value, const std::string& option_name) {
    try {
        size_t pos = 0;
        int value = std::stoi(raw_value, &pos);
        if (pos != raw_value.size()) {
            throw std::invalid_argument("trailing characters");
        }
        return value;
    } catch (const std::exception&) {
        throw MyQueueException(ErrorCode::RESOURCE_INVALID_SPEC,
                               "Invalid integer for " + option_name + ": " + raw_value);
    }
}

std::vector<int> parseIntListStrictOrThrow(const std::string& raw_value,
                                           const std::string& option_name) {
    std::vector<int> values;
    for (const auto& token : parseStringList(raw_value)) {
        values.push_back(parseIntegerOptionOrThrow(token, option_name));
    }
    return values;
}

// Get absolute path
std::string getAbsolutePath(const std::string& path) {
    if (path.empty()) {
        return path;
    }
    if (path[0] == '/') {
        return path;
    }
    if (path[0] == '~') {
        const char* home = getenv("HOME");
        if (home) {
            return std::string(home) + path.substr(1);
        }
    }
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd))) {
        return std::string(cwd) + "/" + path;
    }
    return path;
}

std::optional<std::string> getOptionValue(int argc, char* argv[], const std::string& option) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] == option && i + 1 < argc) {
            return std::string(argv[i + 1]);
        }
    }
    return std::nullopt;
}

std::optional<std::string> getPathOptionValue(int argc, char* argv[], const std::string& option) {
    auto value = getOptionValue(argc, argv, option);
    if (!value.has_value()) {
        return std::nullopt;
    }
    return getAbsolutePath(*value);
}

bool hasOption(int argc, char* argv[], const std::string& option) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] == option) {
            return true;
        }
    }
    return false;
}

std::string normalizeGpuBusyMethodOption(const std::string& method) {
    if (method == "memory_threshold" ||
        method == "process_count" ||
        method == "memory_or_process") {
        return method;
    }
    if (method == "task_count") {
        return "process_count";
    }
    if (method == "memory_or_task") {
        return "memory_or_process";
    }
    return "";
}

std::string normalizeSystemLogScopeOption(const std::string& scope) {
    if (scope == "central" || scope == "worker" || scope == "server") {
        return scope;
    }
    return "";
}

int consumeGlobalCliOption(int argc, char* argv[], int& index, std::string& error_message) {
    const std::string arg = argv[index];
    if (arg != "--config" &&
        arg != "--control-plane-mode" &&
        arg != "--status-sync-mode") {
        return 0;
    }

    if (index + 1 >= argc) {
        error_message = "Error: Missing value for " + arg;
        return -1;
    }

    ++index;
    return 1;
}

struct ParsedLogArguments {
    int tail_lines = 0;
    bool active_only = false;
    std::optional<uint64_t> task_id;
    std::string system_scope;
    std::string node_name;
};

bool parseLogArguments(int argc,
                       char* argv[],
                       int start_index,
                       ParsedLogArguments& parsed,
                       std::string& error_message) {
    for (int i = start_index; i < argc; ++i) {
        const int consume_result = consumeGlobalCliOption(argc, argv, i, error_message);
        if (consume_result < 0) {
            return false;
        }
        if (consume_result > 0) {
            continue;
        }

        std::string arg = argv[i];
        if (arg == "--system" && i + 1 < argc) {
            parsed.system_scope = normalizeSystemLogScopeOption(argv[++i]);
            if (parsed.system_scope.empty()) {
                error_message = "Error: Invalid system log scope: " + std::string(argv[i]);
                return false;
            }
        } else if (arg == "--node" && i + 1 < argc) {
            parsed.node_name = argv[++i];
        } else if ((arg == "-n" || arg == "--tail") && i + 1 < argc) {
            try {
                parsed.tail_lines = std::stoi(argv[++i]);
            } catch (...) {
                error_message = "Error: Invalid line count: " + std::string(argv[i]);
                return false;
            }
        } else if (arg == "--active-only") {
            parsed.active_only = true;
        } else if (!arg.empty() && arg[0] != '-') {
            if (!parsed.system_scope.empty()) {
                error_message = "Error: Task ID cannot be combined with --system";
                return false;
            }
            if (parsed.task_id.has_value()) {
                error_message = "Error: Unexpected extra argument: " + arg;
                return false;
            }
            try {
                parsed.task_id = std::stoull(arg);
            } catch (...) {
                error_message = "Error: Invalid task ID: " + arg;
                return false;
            }
        }
    }

    return true;
}

std::string getCurrentExecutablePath() {
    char buffer[PATH_MAX] = {0};
    ssize_t len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (len > 0) {
        buffer[len] = '\0';
        return std::string(buffer);
    }
    return "myqueue";
}

std::string getPreferredRemoteExecutablePath() {
    const std::string current = getCurrentExecutablePath();

    auto fileExists = [](const std::string& path) {
        return !path.empty() && access(path.c_str(), X_OK) == 0;
    };

    std::vector<std::string> candidates;
    candidates.push_back(current);

    auto addRewrittenCandidate = [&candidates, &current](const std::string& from, const std::string& to) {
        const size_t pos = current.find(from);
        if (pos == std::string::npos) {
            return;
        }
        std::string rewritten = current;
        rewritten.replace(pos, from.size(), to);
        candidates.push_back(rewritten);
    };

    addRewrittenCandidate("/build/", "/build_static/");
    addRewrittenCandidate("/build_tests/", "/build_static/");
    addRewrittenCandidate("/build_cluster/", "/build_cluster_static/");

    for (const auto& candidate : candidates) {
        if (candidate.find("/build_static/") != std::string::npos ||
            candidate.find("/build_cluster_static/") != std::string::npos) {
            if (fileExists(candidate)) {
                return candidate;
            }
        }
    }

    for (const auto& candidate : candidates) {
        if (fileExists(candidate)) {
            return candidate;
        }
    }

    return current;
}

std::string getLocalHostname() {
    char hostname[256] = {0};
    if (gethostname(hostname, sizeof(hostname)) == 0) {
        return std::string(hostname);
    }
    return "localhost";
}

struct RemoteCommandResult {
    int exit_code = -1;
    std::string output;
    std::string json_payload;
    bool has_json = false;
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

RemoteCommandResult runSshCommand(const ClusterNodeConfig& node,
                                  int connect_timeout_sec,
                                  const std::string& remote_command) {
    RemoteCommandResult result;

    std::ostringstream command;
    command << "env -u LC_ALL -u LANG LC_ALL=C LANG=C ssh "
            << "-o BatchMode=yes "
            << "-o LogLevel=ERROR "
            << "-o StrictHostKeyChecking=no "
            << "-o UserKnownHostsFile=/dev/null "
            << "-o ConnectTimeout=" << connect_timeout_sec << " "
            << shellQuote(node.ssh_host) << " "
            << shellQuote(remote_command) << " 2>&1";

    FILE* pipe = popen(command.str().c_str(), "r");
    if (pipe == nullptr) {
        result.output = "Failed to start ssh command";
        return result;
    }

    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        result.output += buffer;
    }

    int rc = pclose(pipe);
    if (rc >= 0 && WIFEXITED(rc)) {
        result.exit_code = WEXITSTATUS(rc);
    }

    while (!result.output.empty() &&
           (result.output.back() == '\n' || result.output.back() == '\r')) {
        result.output.pop_back();
    }

    static const std::string kMarker = "MYQUEUE_JSON_BEGIN\n";
    std::size_t marker_pos = result.output.rfind(kMarker);
    if (marker_pos != std::string::npos) {
        result.has_json = true;
        result.json_payload = result.output.substr(marker_pos + kMarker.size());
        while (!result.json_payload.empty() &&
               (result.json_payload.back() == '\n' || result.json_payload.back() == '\r')) {
            result.json_payload.pop_back();
        }
    }

    return result;
}

RemoteCommandResult runStatusSyncSshCommand(const ClusterNodeConfig& node,
                                            const ClusterStatusSyncConfig::SSHConfig& ssh_config,
                                            const std::string& remote_command);
std::string extractJsonErrorMessage(const std::string& payload);

std::optional<ResourceStatusResponse> queryClusterResourcesLive(
    const ClusterConfig& cluster,
    const std::string& cluster_config_path,
    std::map<std::string, std::string>& query_source_by_node,
    std::map<std::string, long long>& latency_ms_by_node) {
    ResourceStatusResponse resp;
    resp.mode = "central";
    const std::string executable_path = getPreferredRemoteExecutablePath();

    for (const auto& node : cluster.nodes) {
        NodeResourceSnapshot snapshot;
        snapshot.node_name = node.name;
        snapshot.hostname = node.hostname;
        snapshot.maintenance = node.maintenance;
        snapshot.total_cpus = node.total_cpus;
        snapshot.total_gpus = cluster.totalGpusForNode(node);
        snapshot.driver_version = node.driver_version;
        snapshot.cuda_version = node.cuda_version;

        if (!node.enabled) {
            snapshot.online = false;
            snapshot.error = "Node disabled in cluster config";
            resp.nodes.push_back(snapshot);
            continue;
        }

        std::ostringstream remote_cmd;
        remote_cmd << shellQuote(executable_path) << " workerctl resources "
                   << "--config " << shellQuote(cluster_config_path) << " --json";
        const auto query_start = std::chrono::steady_clock::now();
        auto result = runStatusSyncSshCommand(node, cluster.status_sync.ssh, remote_cmd.str());
        const auto query_end = std::chrono::steady_clock::now();
        const auto latency_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            query_end - query_start).count();
        query_source_by_node[node.name] = "live";
        latency_ms_by_node[node.name] = latency_ms;

        if (!result.has_json) {
            snapshot.online = false;
            if (result.exit_code == 124) {
                snapshot.error = "SSH status query timed out";
            } else {
                snapshot.error = result.output.empty() ? "Worker unreachable" : result.output;
            }
            resp.nodes.push_back(snapshot);
            if (!cluster.status_sync.ssh.continue_on_error) {
                break;
            }
            continue;
        }

        try {
            auto node_resp = ResourceStatusResponse::fromJson(result.json_payload);
            if (!node_resp.nodes.empty()) {
                snapshot = node_resp.nodes.front();
                snapshot.node_name = node.name;
                snapshot.hostname = node.hostname;
                snapshot.maintenance = node.maintenance;
                if (snapshot.driver_version.empty()) {
                    snapshot.driver_version = node.driver_version;
                }
                if (snapshot.cuda_version.empty()) {
                    snapshot.cuda_version = node.cuda_version;
                }
                snapshot.online = true;
            } else {
                snapshot.online = false;
                const std::string json_error = extractJsonErrorMessage(result.json_payload);
                snapshot.error = json_error.empty()
                    ? "Worker returned empty resource snapshot"
                    : json_error;
            }
        } catch (const std::exception& e) {
            snapshot.online = false;
            snapshot.error = e.what();
        }

        resp.nodes.push_back(snapshot);
    }

    return resp;
}

std::optional<NodeResourceSnapshot> readSharedSnapshotFileForCli(
    const ClusterConfig& cluster,
    const ClusterNodeConfig& node,
    std::string& error_message) {
    const std::string path = cluster.workerStatusFileForHost(node.hostname);

    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        error_message = "Shared status file not found";
        return std::nullopt;
    }

    const auto now = std::chrono::system_clock::now();
    const auto mtime = std::chrono::system_clock::from_time_t(st.st_mtime);
    const auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - mtime).count();
    if (age_ms > cluster.status_sync.shared_file.stale_after_ms) {
        error_message = "Shared status file is stale";
        return std::nullopt;
    }

    std::ifstream file(path);
    if (!file.is_open()) {
        error_message = "Failed to open shared status file";
        return std::nullopt;
    }

    std::stringstream buffer;
    buffer << file.rdbuf();
    if (!file.good() && !file.eof()) {
        error_message = "Failed to read shared status file";
        return std::nullopt;
    }

    try {
        return NodeResourceSnapshot::fromJson(buffer.str());
    } catch (const std::exception& e) {
        error_message = e.what();
        return std::nullopt;
    }
}

std::optional<ResourceStatusResponse> queryClusterResourcesSharedFile(
    const ClusterConfig& cluster,
    std::map<std::string, std::string>& query_source_by_node,
    std::map<std::string, long long>& latency_ms_by_node) {
    ResourceStatusResponse resp;
    resp.mode = "central";

    for (const auto& node : cluster.nodes) {
        NodeResourceSnapshot snapshot;
        snapshot.node_name = node.name;
        snapshot.hostname = node.hostname;
        snapshot.maintenance = node.maintenance;
        snapshot.total_cpus = node.total_cpus;
        snapshot.total_gpus = cluster.totalGpusForNode(node);
        snapshot.driver_version = node.driver_version;
        snapshot.cuda_version = node.cuda_version;
        query_source_by_node[node.name] = "shared_file";
        latency_ms_by_node[node.name] = 0;

        if (!node.enabled) {
            snapshot.online = false;
            snapshot.error = "Node disabled in cluster config";
            resp.nodes.push_back(snapshot);
            continue;
        }

        std::string error_message;
        auto shared_snapshot = readSharedSnapshotFileForCli(cluster, node, error_message);
        if (!shared_snapshot.has_value()) {
            snapshot.online = false;
            snapshot.error = error_message;
            resp.nodes.push_back(snapshot);
            continue;
        }

        snapshot = *shared_snapshot;
        snapshot.node_name = node.name;
        snapshot.hostname = node.hostname;
        snapshot.maintenance = node.maintenance;
        if (snapshot.driver_version.empty()) {
            snapshot.driver_version = node.driver_version;
        }
        if (snapshot.cuda_version.empty()) {
            snapshot.cuda_version = node.cuda_version;
        }
        snapshot.online = true;
        resp.nodes.push_back(snapshot);
    }

    return resp;
}

RemoteCommandResult runStatusSyncSshCommand(const ClusterNodeConfig& node,
                                            const ClusterStatusSyncConfig::SSHConfig& ssh_config,
                                            const std::string& remote_command) {
    RemoteCommandResult result;

    std::ostringstream command;
    command << "env -u LC_ALL -u LANG LC_ALL=C LANG=C ";
    if (ssh_config.command_timeout_sec > 0) {
        command << "timeout --signal=TERM " << ssh_config.command_timeout_sec << "s ";
    }
    command << "ssh "
            << "-o BatchMode=yes "
            << "-o LogLevel=ERROR "
            << "-o StrictHostKeyChecking=no "
            << "-o UserKnownHostsFile=/dev/null "
            << "-o ConnectTimeout=" << ssh_config.connect_timeout_sec << " "
            << shellQuote(node.ssh_host) << " "
            << shellQuote(remote_command) << " 2>&1";

    FILE* pipe = popen(command.str().c_str(), "r");
    if (pipe == nullptr) {
        result.output = "Failed to start ssh command";
        return result;
    }

    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        result.output += buffer;
    }

    int rc = pclose(pipe);
    if (rc >= 0 && WIFEXITED(rc)) {
        result.exit_code = WEXITSTATUS(rc);
    }

    while (!result.output.empty() &&
           (result.output.back() == '\n' || result.output.back() == '\r')) {
        result.output.pop_back();
    }

    static const std::string kMarker = "MYQUEUE_JSON_BEGIN\n";
    std::size_t marker_pos = result.output.rfind(kMarker);
    if (marker_pos != std::string::npos) {
        result.has_json = true;
        result.json_payload = result.output.substr(marker_pos + kMarker.size());
        while (!result.json_payload.empty() &&
               (result.json_payload.back() == '\n' || result.json_payload.back() == '\r')) {
            result.json_payload.pop_back();
        }
    }

    return result;
}

std::string extractJsonErrorMessage(const std::string& payload) {
    try {
        nlohmann::json j = nlohmann::json::parse(payload);
        if (j.contains("error") && j["error"].is_string()) {
            return j["error"].get<std::string>();
        }
        if (j.contains("message") && j["message"].is_string()) {
            return j["message"].get<std::string>();
        }
    } catch (...) {
    }
    return "";
}

const ClusterNodeConfig* findNodeBySpecifier(const ClusterConfig& cluster, const std::string& spec) {
    for (const auto& node : cluster.nodes) {
        if (node.name == spec || node.hostname == spec || node.ssh_host == spec) {
            return &node;
        }
    }
    return nullptr;
}

bool isSameClusterNode(const ClusterNodeConfig& lhs, const ClusterNodeConfig& rhs) {
    return lhs.name == rhs.name;
}

RemoteCommandResult runStatusSyncSshCommand(const ClusterNodeConfig& node,
                                            const ClusterStatusSyncConfig::SSHConfig& ssh_config,
                                            const std::string& remote_command);
std::string extractJsonErrorMessage(const std::string& payload);

Config buildCentralConfig(int argc, char* argv[], const ClusterConfig& cluster);
Config buildWorkerConfig(int argc, char* argv[], const ClusterConfig& cluster);
std::string getResolvedClusterConfigPath(int argc, char* argv[]);

std::vector<const ClusterNodeConfig*> resolveTargetNodes(const ClusterConfig& cluster,
                                                         const std::string& node_spec) {
    std::vector<const ClusterNodeConfig*> targets;

    if (node_spec == "all") {
        for (const auto& node : cluster.nodes) {
            if (node.enabled) {
                targets.push_back(&node);
            }
        }
        return targets;
    }

    for (const auto& token : parseStringList(node_spec)) {
        const ClusterNodeConfig* node = findNodeBySpecifier(cluster, token);
        if (node != nullptr) {
            targets.push_back(node);
        }
    }

    return targets;
}

volatile sig_atomic_t g_worker_supervisor_stop = 0;
volatile sig_atomic_t g_worker_supervisor_child = 0;

void workerSupervisorSignalHandler(int /* signum */) {
    g_worker_supervisor_stop = 1;
    const pid_t child_pid = static_cast<pid_t>(g_worker_supervisor_child);
    if (child_pid > 0) {
        kill(child_pid, SIGTERM);
    }
}

bool daemonizeSelf() {
    pid_t pid = fork();
    if (pid < 0) {
        return false;
    }
    if (pid > 0) {
        _exit(0);
    }

    if (setsid() < 0) {
        return false;
    }

    pid = fork();
    if (pid < 0) {
        return false;
    }
    if (pid > 0) {
        _exit(0);
    }

    (void)chdir("/");
    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);

    int null_fd = open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
        dup2(null_fd, STDIN_FILENO);
        dup2(null_fd, STDOUT_FILENO);
        dup2(null_fd, STDERR_FILENO);
        if (null_fd > 2) {
            close(null_fd);
        }
    }

    return true;
}

nlohmann::json loadJsonFileIfExists(const std::string& path) {
    std::ifstream file(path);
    if (!file.is_open()) {
        return nlohmann::json::object();
    }

    try {
        nlohmann::json j;
        file >> j;
        return j;
    } catch (...) {
        return nlohmann::json::object();
    }
}

bool waitForProcessExit(pid_t pid, int timeout_ms) {
    if (pid <= 0) {
        return true;
    }

    const int poll_interval_ms = 100;
    int elapsed_ms = 0;
    while (elapsed_ms < timeout_ms) {
        if (!isProcessAlive(pid)) {
            return true;
        }
        usleep(static_cast<useconds_t>(poll_interval_ms * 1000));
        elapsed_ms += poll_interval_ms;
    }

    return !isProcessAlive(pid);
}

std::string describeWaitStatus(int wait_status) {
    if (WIFEXITED(wait_status)) {
        return "exit_code=" + std::to_string(WEXITSTATUS(wait_status));
    }
    if (WIFSIGNALED(wait_status)) {
        return "signal=" + std::to_string(WTERMSIG(wait_status));
    }
    return "unknown";
}

void writeSupervisorStatus(const Config& config,
                          pid_t supervisor_pid,
                          pid_t worker_pid,
                          bool supervisor_running,
                          bool worker_running,
                          int restart_count,
                          const std::string& detail) {
    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config.socket_path);
    if (runtime_paths.runtime_dir.empty()) {
        return;
    }
    if (!createDirectoryRecursive(runtime_paths.runtime_dir, 0700)) {
        return;
    }

    nlohmann::json j;
    j["hostname"] = getLocalHostname();
    j["socket_path"] = config.socket_path;
    j["data_dir"] = config.data_dir;
    j["log_dir"] = config.log_dir;
    j["supervisor_pid"] = supervisor_pid;
    j["worker_pid"] = worker_pid;
    j["supervisor_running"] = supervisor_running;
    j["worker_running"] = worker_running;
    j["restart_count"] = restart_count;
    j["updated_at"] = currentTimestamp();
    j["detail"] = detail;

    (void)writeFileAtomically(runtime_paths.supervisor_status_file, j.dump(2));
}

nlohmann::json buildLocalServiceStatusJson(const Config& config,
                                          const std::string& role,
                                          bool include_supervisor) {
    return nlohmann::json::parse(
        buildLocalServiceStatus(config, role, include_supervisor).toJson());
}

bool centralHasActiveTasks(const Config& config, std::string& reason) {
    IPCClient client(config.socket_path);
    if (!client.connect()) {
        return false;
    }

    auto response = client.queryQueue(false);
    if (!response.has_value()) {
        reason = client.lastError();
        return true;
    }

    if (!response->running.empty() || !response->pending.empty()) {
        reason = std::to_string(response->running.size()) + " running, " +
                 std::to_string(response->pending.size()) + " pending";
        return true;
    }

    return false;
}

bool localWorkerHasActiveTasks(const Config& config, std::string& reason) {
    IPCClient client(config.socket_path);
    if (!client.connect()) {
        const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config.socket_path);
        auto service_pid = readPidFile(runtime_paths.pid_file);
        if (service_pid.has_value() && isProcessAlive(*service_pid)) {
            reason = "worker process is alive but queue is not connectable";
            return true;
        }
        return false;
    }

    auto response = client.queryQueue(false);
    if (!response.has_value()) {
        reason = client.lastError();
        return true;
    }

    if (!response->running.empty() || !response->pending.empty()) {
        reason = std::to_string(response->running.size()) + " running, " +
                 std::to_string(response->pending.size()) + " pending";
        return true;
    }

    return false;
}

void terminateTrackedTasksFromQueue(const std::string& data_dir) {
    TaskQueue queue(data_dir);
    queue.load();

    for (const auto& task : queue.getRunningTasks()) {
        if (task.pid <= 0) {
            continue;
        }

        if (kill(-task.pid, SIGTERM) != 0) {
            (void)kill(task.pid, SIGTERM);
        }
    }

    usleep(500000);

    for (const auto& task : queue.getRunningTasks()) {
        if (task.pid <= 0 || !isProcessAlive(task.pid)) {
            continue;
        }

        if (kill(-task.pid, SIGKILL) != 0) {
            (void)kill(task.pid, SIGKILL);
        }
    }
}

int runWorkerSupervisor(const ClusterConfig& cluster,
                        const Config& config,
                        const std::string& cluster_config_path) {
    (void)cluster;
    const std::string executable_path = getPreferredRemoteExecutablePath();
    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config.socket_path);

    if (!runtime_paths.runtime_dir.empty()) {
        (void)createDirectoryRecursive(runtime_paths.runtime_dir, 0700);
        (void)writePidFile(runtime_paths.supervisor_pid_file, getpid());
    }

    struct sigaction sa;
    sa.sa_handler = workerSupervisorSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    int restart_count = 0;
    writeSupervisorStatus(config, getpid(), 0, true, false, restart_count, "starting");

    while (!g_worker_supervisor_stop) {
        pid_t child_pid = fork();
        if (child_pid < 0) {
            writeSupervisorStatus(config, getpid(), 0, true, false, restart_count,
                                  "fork failed: " + std::string(strerror(errno)));
            ++restart_count;
            sleep(1);
            continue;
        }

        if (child_pid == 0) {
            execl(executable_path.c_str(),
                  executable_path.c_str(),
                  "worker-service",
                  "--config",
                  cluster_config_path.c_str(),
                  static_cast<char*>(nullptr));
            _exit(127);
        }

        g_worker_supervisor_child = child_pid;
        writeSupervisorStatus(config, getpid(), child_pid, true, true, restart_count, "running");

        int wait_status = 0;
        while (waitpid(child_pid, &wait_status, 0) < 0) {
            if (errno == EINTR) {
                continue;
            }
            wait_status = 0;
            break;
        }
        g_worker_supervisor_child = 0;

        if (g_worker_supervisor_stop) {
            break;
        }

        ++restart_count;
        writeSupervisorStatus(config, getpid(), 0, true, false, restart_count,
                              "worker exited: " + describeWaitStatus(wait_status));

        const int backoff_sec = restart_count < 5 ? restart_count : 5;
        sleep(backoff_sec > 0 ? backoff_sec : 1);
    }

    writeSupervisorStatus(config, getpid(), 0, false, false, restart_count, "stopped");
    (void)removeFileIfExists(runtime_paths.supervisor_pid_file);
    return 0;
}

int startLocalWorker(const ClusterConfig& cluster, int argc, char* argv[]) {
    Config config = buildWorkerConfig(argc, argv, cluster);
    const std::string cluster_config_path = getResolvedClusterConfigPath(argc, argv);
    bool foreground = false;
    bool init_queue = false;

    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--foreground" || arg == "-f") {
            foreground = true;
        } else if (arg == "--init") {
            init_queue = true;
        }
    }

    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config.socket_path);
    auto supervisor_pid = readPidFile(runtime_paths.supervisor_pid_file);
    if (supervisor_pid.has_value() && isProcessAlive(*supervisor_pid)) {
        std::cerr << "Error: Worker supervisor is already running\n";
        return 1;
    }

    auto service_pid = readPidFile(runtime_paths.pid_file);
    if (service_pid.has_value() && isProcessAlive(*service_pid)) {
        std::cerr << "Error: Worker is already running\n";
        return 1;
    }

    if (init_queue) {
        std::string tasks_file = config.data_dir + "/tasks.json";
        std::remove(tasks_file.c_str());
    }

    if (!foreground) {
        if (!daemonizeSelf()) {
            std::cerr << "Error: Failed to daemonize worker supervisor\n";
            return 1;
        }
    }

    g_worker_supervisor_stop = 0;
    g_worker_supervisor_child = 0;
    return runWorkerSupervisor(cluster, config, cluster_config_path);
}

int stopLocalWorker(const ClusterConfig& cluster, int argc, char* argv[]) {
    const bool force = hasOption(argc, argv, "--force");
    Config config = buildWorkerConfig(argc, argv, cluster);
    if (!force) {
        std::string reason;
        if (localWorkerHasActiveTasks(config, reason)) {
            std::cerr << "Error: Refusing to stop worker because tasks are active: "
                      << reason << "\n";
            return 1;
        }
    }

    if (force) {
        IPCClient force_client(config.socket_path);
        if (force_client.connect()) {
            (void)force_client.deleteAll();
        } else {
            terminateTrackedTasksFromQueue(config.data_dir);
        }
    }

    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config.socket_path);
    bool stopped = false;

    auto supervisor_pid = readPidFile(runtime_paths.supervisor_pid_file);
    if (supervisor_pid.has_value() && isProcessAlive(*supervisor_pid)) {
        if (kill(*supervisor_pid, SIGTERM) == 0) {
            stopped = true;
            (void)waitForProcessExit(*supervisor_pid, 5000);
        }
    }

    auto service_pid = readPidFile(runtime_paths.pid_file);
    if (!stopped && service_pid.has_value() && isProcessAlive(*service_pid)) {
        IPCClient client(config.socket_path);
        if (client.connect()) {
            (void)client.shutdown();
            stopped = true;
        } else if (kill(*service_pid, SIGTERM) == 0) {
            stopped = true;
            (void)waitForProcessExit(*service_pid, 5000);
        }
    }

    if (!stopped) {
        std::cerr << "Error: Worker is not running\n";
        return 1;
    }

    (void)removeFileIfExists(runtime_paths.supervisor_pid_file);
    std::cout << "Worker stopped\n";
    return 0;
}

int runRemoteWorkerCommand(const ClusterConfig& cluster,
                           const std::string& cluster_config_path,
                           const std::vector<const ClusterNodeConfig*>& targets,
                           const std::string& action,
                           bool foreground,
                           bool init_queue,
                           bool force = false) {
    if (targets.empty()) {
        std::cerr << "Error: No valid target nodes specified\n";
        return 1;
    }

    if (foreground && targets.size() > 1) {
        std::cerr << "Error: --foreground only supports a single target node\n";
        return 1;
    }

    int failures = 0;
    const std::string executable_path = getCurrentExecutablePath();

    for (const auto* node : targets) {
        std::ostringstream remote_cmd;
        remote_cmd << "env -u LC_ALL -u LANG -u LD_LIBRARY_PATH LC_ALL=C LANG=C "
                   << shellQuote(executable_path) << " " << action
                   << " --config " << shellQuote(cluster_config_path);
        if (action == "worker") {
            if (foreground) {
                remote_cmd << " --foreground";
            }
            if (init_queue) {
                remote_cmd << " --init";
            }
        } else if (action == "worker-stop" && force) {
            remote_cmd << " --force";
        }

        auto result = runSshCommand(*node, cluster.ssh_connect_timeout_sec, remote_cmd.str());
        if (result.exit_code == 0) {
            std::cout << node->name << ": " << (action == "worker" ? "worker started" : "worker stopped") << "\n";
        } else {
            std::cerr << node->name << ": "
                      << (result.output.empty() ? "remote command failed" : result.output) << "\n";
            failures++;
        }
    }

    return failures == 0 ? 0 : 1;
}

Config buildCentralConfig(int argc, char* argv[], const ClusterConfig& cluster) {
    Config config = Config::fromArgs(argc, argv);
    const ClusterLogManagementConfig log_management = cluster.centralLogManagement();
    config.socket_path = cluster.centralSocketPath();
    config.data_dir = cluster.centralDataDir();
    config.log_dir = cluster.centralLogDir();
    config.enable_logging = true;
    config.log_management.enabled = log_management.enabled;
    config.log_management.rotate_on_start = log_management.rotate_on_start;
    config.log_management.check_interval_sec = log_management.check_interval_sec;
    config.log_management.max_active_size_mb = log_management.max_active_size_mb;
    config.log_management.rotate_daily = log_management.rotate_daily;
    config.log_management.compress_archives = log_management.compress_archives;
    config.log_management.retention_days = log_management.retention_days;
    config.log_management.max_archives = log_management.max_archives;
    config.log_management.max_total_size_mb = log_management.max_total_size_mb;
    config.log_management.archive_dir_name = log_management.archive_dir_name;
    config.log_management.keep_failed_compression_file =
        log_management.keep_failed_compression_file;
    return config;
}

Config buildWorkerConfig(int argc, char* argv[], const ClusterConfig& cluster) {
    Config config = Config::fromArgs(argc, argv);
    const ClusterLogManagementConfig log_management = cluster.workerLogManagement();
    const std::string hostname = getLocalHostname();
    const ClusterNodeConfig* node = cluster.findNodeForLocalHost(hostname);
    if (node == nullptr) {
        throw std::runtime_error("Local host " + hostname + " not found in cluster config");
    }
    const int total_gpus = cluster.totalGpusForNode(*node);

    config.socket_path = cluster.workerSocketPathForHost(hostname);
    config.data_dir = cluster.workerDataDirForHost(hostname);
    config.log_dir = cluster.workerLogDirForHost(hostname);
    config.enable_logging = true;
    config.enable_job_log = true;
    config.log_management.enabled = log_management.enabled;
    config.log_management.rotate_on_start = log_management.rotate_on_start;
    config.log_management.check_interval_sec = log_management.check_interval_sec;
    config.log_management.max_active_size_mb = log_management.max_active_size_mb;
    config.log_management.rotate_daily = log_management.rotate_daily;
    config.log_management.compress_archives = log_management.compress_archives;
    config.log_management.retention_days = log_management.retention_days;
    config.log_management.max_archives = log_management.max_archives;
    config.log_management.max_total_size_mb = log_management.max_total_size_mb;
    config.log_management.archive_dir_name = log_management.archive_dir_name;
    config.log_management.keep_failed_compression_file =
        log_management.keep_failed_compression_file;
    if (node->total_cpus > 0) {
        config.total_cpus = node->total_cpus;
    }
    config.total_gpus = total_gpus;
    config.cluster_node_name = node->name;
    config.schedulable_cpu_ids = buildSchedulableCpuIds(*node);
    config.gpu_cpu_affinity_map = buildGpuCpuAffinityMap(*node, config.schedulable_cpu_ids, total_gpus);
    config.gpu_memory_threshold_mb = static_cast<size_t>(cluster.monitoring.gpu.memory_threshold_mb);
    config.gpu_busy_method = cluster.monitoring.gpu.busy_method;
    config.gpu_process_threshold = cluster.monitoring.gpu.process_threshold;
    config.auto_pause_on_foreign_process =
        cluster.monitoring.gpu.auto_pause_on_foreign_process;
    config.auto_resume_policy = cluster.monitoring.gpu.auto_resume_policy;
    config.auto_resume_check_interval_ms =
        cluster.monitoring.gpu.auto_resume_check_interval_ms;
    config.foreign_process_confirm_samples =
        cluster.monitoring.gpu.foreign_process_confirm_samples;
    config.foreign_process_confirm_interval_ms =
        cluster.monitoring.gpu.foreign_process_confirm_interval_ms;
    config.ignored_gpu_users = cluster.monitoring.gpu.ignored_gpu_users;
    config.cpu_util_threshold = cluster.monitoring.cpu.utilization_threshold;
    config.cpu_busy_method = cluster.monitoring.cpu.busy_method;
    config.cpu_check_duration_ms = cluster.monitoring.cpu.check_duration_ms;
    config.cpu_check_interval_ms = cluster.monitoring.cpu.check_interval_ms;

    if (auto value = getOptionValue(argc, argv, "--gpumemory")) {
        try {
            config.gpu_memory_threshold_mb = static_cast<size_t>(std::stoul(*value));
        } catch (const std::exception&) {
        }
    }
    if (auto value = getOptionValue(argc, argv, "--gpubusymethod")) {
        const std::string normalized = normalizeGpuBusyMethodOption(*value);
        if (!normalized.empty()) {
            config.gpu_busy_method = normalized;
        }
    }
    if (auto value = getOptionValue(argc, argv, "--gputasks")) {
        try {
            config.gpu_process_threshold = std::stoi(*value);
            if (config.gpu_process_threshold < 1) {
                config.gpu_process_threshold = 1;
            }
        } catch (const std::exception&) {
        }
    }
    if (auto value = getOptionValue(argc, argv, "--cpuusage")) {
        try {
            config.cpu_util_threshold = std::stod(*value);
        } catch (const std::exception&) {
        }
    }

    if (cluster.status_sync.mode == "shared_file") {
        config.status_snapshot_file = cluster.workerStatusFileForHost(hostname);
        config.status_snapshot_write_interval_ms = cluster.status_sync.shared_file.write_interval_ms;
    } else {
        config.status_snapshot_file.clear();
        config.status_snapshot_write_interval_ms = 0;
    }

    config.remote_control_enabled =
        cluster.control_plane.mode != "ssh" &&
        node->control_enabled &&
        cluster.controlPortForNode(*node) > 0;
    config.remote_control_topology = cluster.control_plane.topology;
    config.remote_control_listen_host = cluster.control_plane.listen_host;
    config.remote_control_port = cluster.controlPortForNode(*node);
    config.remote_control_connect_host = cluster.control_plane.advertise_host;
    config.remote_control_connect_port = cluster.control_plane.port;
    config.remote_control_auth_token = cluster.control_plane.auth_token;
    config.remote_control_request_timeout_ms = cluster.control_plane.request_timeout_ms;
    config.remote_control_connect_timeout_ms = cluster.control_plane.connect_timeout_ms;
    config.remote_control_heartbeat_interval_ms = cluster.control_plane.heartbeat_interval_ms;
    config.remote_control_reconnect_initial_ms = cluster.control_plane.reconnect_initial_ms;
    config.remote_control_reconnect_max_ms = cluster.control_plane.reconnect_max_ms;

    return config;
}

std::string getClusterSocketPath(int argc, char* argv[]) {
    auto cluster_config_path = getPathOptionValue(argc, argv, "--config");
    ClusterConfig cluster = ClusterConfig::loadOrCreate(
        cluster_config_path.has_value() ? *cluster_config_path : "");
    return cluster.centralSocketPath();
}

std::string getResolvedClusterConfigPath(int argc, char* argv[]) {
    auto cluster_config_path = getPathOptionValue(argc, argv, "--config");
    if (cluster_config_path.has_value()) {
        return *cluster_config_path;
    }
    return ClusterConfig::defaultConfigPath();
}

void applyCliClusterOverrides(int argc, char* argv[], ClusterConfig& cluster) {
    if (auto mode = getOptionValue(argc, argv, "--control-plane-mode")) {
        if (*mode != "ssh" && *mode != "persistent_tcp" && *mode != "auto") {
            throw std::runtime_error(
                "Invalid --control-plane-mode: " + *mode +
                " (expected ssh, persistent_tcp, or auto)");
        }
        cluster.control_plane.mode = *mode;
    }

    if (auto mode = getOptionValue(argc, argv, "--status-sync-mode")) {
        if (*mode != "ssh_polling" &&
            *mode != "shared_file" &&
            *mode != "control_plane_push") {
            throw std::runtime_error(
                "Invalid --status-sync-mode: " + *mode +
                " (expected ssh_polling, shared_file, or control_plane_push)");
        }
        cluster.status_sync.mode = *mode;
    }
}

ClusterConfig loadClusterConfigForCli(int argc, char* argv[]) {
    auto cluster_config_path = getPathOptionValue(argc, argv, "--config");
    ClusterConfig cluster = ClusterConfig::loadOrCreate(
        cluster_config_path.has_value() ? *cluster_config_path : "");
    applyCliClusterOverrides(argc, argv, cluster);
    return cluster;
}

// Server command
int handleServer(int argc, char* argv[]) {
    const std::string cluster_config_path = getResolvedClusterConfigPath(argc, argv);
    ClusterConfig cluster = ClusterConfig::loadOrCreate(cluster_config_path);
    Config config = buildCentralConfig(argc, argv, cluster);
    bool foreground = false;
    bool init_queue = false;

    // Parse additional arguments
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--foreground" || arg == "-f") {
            foreground = true;
        } else if (arg == "--init") {
            init_queue = true;
        }
    }

    IPCClient client(config.socket_path);
    if (client.connect()) {
        std::cerr << "Error: Central server is already running\n";
        return 1;
    }

    if (init_queue) {
        std::string tasks_file = config.data_dir + "/tasks.json";
        std::remove(tasks_file.c_str());
    }

    ClusterServer server(config, cluster, getPreferredRemoteExecutablePath(), cluster_config_path);

    if (!foreground) {
        if (!server.daemonize()) {
            std::cerr << "Error: Failed to daemonize central server\n";
            return 1;
        }
    }

    server.run();
    return 0;
}

int handleWorker(int argc, char* argv[]) {
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    const std::string cluster_config_path = getResolvedClusterConfigPath(argc, argv);
    auto requested_node = getOptionValue(argc, argv, "--node");
    bool foreground = hasOption(argc, argv, "--foreground") || hasOption(argc, argv, "-f");
    bool init_queue = hasOption(argc, argv, "--init");
    const ClusterNodeConfig* local_node = cluster.findNodeForLocalHost(getLocalHostname());

    if (requested_node.has_value()) {
        auto targets = resolveTargetNodes(cluster, *requested_node);
        if (targets.empty()) {
            std::cerr << "Error: Unknown node specification: " << *requested_node << "\n";
            return 1;
        }

        if (local_node != nullptr && targets.size() == 1 && isSameClusterNode(*targets.front(), *local_node)) {
            return startLocalWorker(cluster, argc, argv);
        }

        return runRemoteWorkerCommand(cluster, cluster_config_path, targets, "worker", foreground, init_queue);
    }

    if (local_node == nullptr) {
        std::cerr << "Error: Current host is not a configured worker node. "
                  << "Use 'myqueue worker --node <node|all>' from the management node.\n";
        return 1;
    }

    return startLocalWorker(cluster, argc, argv);
}

// Init command - initialize/reset myqueue data
int handleInit(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    Config config = Config::fromArgs(0, nullptr);
    config.socket_path = cluster.centralSocketPath();
    config.data_dir = cluster.centralDataDir();

    // Check if server is running
    IPCClient client(config.socket_path);
    if (client.connect()) {
        std::cerr << "Error: Server is running. Please stop the server first with 'myqueue stop'\n";
        return 1;
    }

    std::cout << "Initializing MyQueue data and resetting job sequences to 1...\n";

    // Stop and clean up all state caches
    std::string clean_cmd = "rm -rf " + cluster.centralDataDir() + "/* " + 
                                        cluster.centralLogDir() + "/* " + 
                                        "~/.myqueue/run/*";
    int rc = system(clean_cmd.c_str());
    if (rc == 0) {
        std::cout << "  [OK] Removed all task histories, task databases, and runtime logs.\n";
        std::cout << "  [OK] Data dir: " << cluster.centralDataDir() << " is cleaned.\n";
        std::cout << "  [OK] Log dir: " << cluster.centralLogDir() << " is cleaned.\n";
    } else {
        std::cerr << "  [WARNING] Failed to fully clean some directories.\n";
    }

    std::cout << "Initialization complete. Queue is now empty.\n";
    return 0;
}

// Submit command
int handleSubmit(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Error: Missing script path\n";
        std::cerr << "Usage: myqueue sb <script> [options]\n";
        return 1;
    }

    std::string script = getAbsolutePath(argv[2]);
    int ncpu = 1;
    int ngpu = 1;
    std::vector<int> specific_cpus;
    std::vector<int> specific_gpus;
    std::string workdir;
    std::string workdirs_file;
    std::string log_file;
    std::string preferred_node;

    try {
        // Parse arguments
        for (int i = 3; i < argc; ++i) {
            std::string arg = argv[i];

            if ((arg == "--ncpu" || arg == "-n") && i + 1 < argc) {
                ncpu = parseIntegerOptionOrThrow(argv[++i], arg);
            } else if ((arg == "--ngpu" || arg == "-g") && i + 1 < argc) {
                ngpu = parseIntegerOptionOrThrow(argv[++i], arg);
            } else if (arg == "--cpus" && i + 1 < argc) {
                specific_cpus = parseIntListStrictOrThrow(argv[++i], arg);
            } else if (arg == "--gpus" && i + 1 < argc) {
                specific_gpus = parseIntListStrictOrThrow(argv[++i], arg);
            } else if ((arg == "-w" || arg == "--workdir") && i + 1 < argc) {
                workdir = getAbsolutePath(argv[++i]);
            } else if ((arg == "-ws" || arg == "--workdirs") && i + 1 < argc) {
                workdirs_file = getAbsolutePath(argv[++i]);
            } else if (arg == "--logfile" && i + 1 < argc) {
                log_file = argv[++i];
            } else if (arg == "--node" && i + 1 < argc) {
                preferred_node = argv[++i];
            }
        }
    } catch (const MyQueueException& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }

    // Default workdir to current directory
    if (workdir.empty() && workdirs_file.empty()) {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof(cwd))) {
            workdir = cwd;
        }
    }

    // Connect to server
    Config config = Config::fromArgs(0, nullptr);
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    if (!preferred_node.empty()) {
        const ClusterNodeConfig* node = cluster.findNodeByName(preferred_node);
        if (node == nullptr) {
            std::cerr << "Error: Unknown node: " << preferred_node << "\n";
            return 1;
        }
        if (!node->enabled) {
            std::cerr << "Error: Node is disabled in cluster config: " << preferred_node << "\n";
            return 1;
        }
        if (node->maintenance) {
            std::cerr << "Error: Node is in maintenance mode: " << preferred_node << "\n";
            return 1;
        }
    }
    config.socket_path = cluster.centralSocketPath();
    IPCClient client(config.socket_path);

    if (!client.connect()) {
        std::cerr << "Error: Cannot connect to server. Is the server running?\n";
        std::cerr << "Start the server with: myqueue server\n";
        return 1;
    }

    // Handle batch submission
    if (!workdirs_file.empty()) {
        auto [valid_dirs, invalid_dirs] = TaskQueue::parseWorkdirsFile(workdirs_file);

        if (valid_dirs.empty()) {
            std::cerr << "Error: No valid directories found in " << workdirs_file << "\n";
            return 1;
        }

        // Report invalid directories
        for (const auto& dir : invalid_dirs) {
            std::cerr << "Warning: Skipping non-existent directory: " << dir << "\n";
        }

        // Submit each task
        std::vector<uint64_t> submitted_ids;
        for (const auto& dir : valid_dirs) {
            SubmitRequest req;
            req.script_path = script;
            req.workdir = dir;
            req.ncpu = ncpu;
            req.ngpu = ngpu;
            req.specific_cpus = specific_cpus;
            req.specific_gpus = specific_gpus;
            req.log_file = log_file;
            req.preferred_node = preferred_node;

            try {
                validateSubmitRequestOrThrow(req);
            } catch (const MyQueueException& e) {
                std::cerr << "Error: " << e.what() << "\n";
                return 1;
            }

            auto result = client.submit(req);
            if (result.has_value()) {
                submitted_ids.push_back(*result);
            } else {
                std::cerr << "Warning: Failed to submit task for " << dir << "\n";
            }
        }

        std::cout << "Submitted " << submitted_ids.size() << " tasks\n";
        if (!submitted_ids.empty()) {
            std::cout << "Task IDs: ";
            for (size_t i = 0; i < submitted_ids.size(); ++i) {
                if (i > 0) std::cout << ", ";
                std::cout << submitted_ids[i];
            }
            std::cout << "\n";
        }
    } else {
        // Single task submission
        SubmitRequest req;
        req.script_path = script;
        req.workdir = workdir;
        req.ncpu = ncpu;
        req.ngpu = ngpu;
        req.specific_cpus = specific_cpus;
        req.specific_gpus = specific_gpus;
        req.log_file = log_file;
        req.preferred_node = preferred_node;

        try {
            validateSubmitRequestOrThrow(req);
        } catch (const MyQueueException& e) {
            std::cerr << "Error: " << e.what() << "\n";
            return 1;
        }

        auto result = client.submit(req);
        if (result.has_value()) {
            std::cout << "Task " << *result << " submitted\n";
        } else {
            std::cerr << "Error: Failed to submit task\n";
            return 1;
        }
    }

    return 0;
}

// Queue query command
int handleQueue(int argc, char* argv[]) {
    bool show_all = false;
    bool summary_only = false;
    bool detail_mode = false;

    // Check for arguments
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "all") {
            show_all = true;
        } else if (arg == "-s" || arg == "--summary") {
            summary_only = true;
        } else if (arg == "-d" || arg == "--detail") {
            detail_mode = true;
        }
    }

    Config config = Config::fromArgs(0, nullptr);
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    config.socket_path = cluster.centralSocketPath();
    IPCClient client(config.socket_path);

    if (!client.connect()) {
        std::cerr << "Error: Cannot connect to server. Is the server running?\n";
        return 1;
    }

    auto response = client.queryQueue(show_all);
    if (!response.has_value()) {
        std::cerr << "Error: Failed to query queue\n";
        return 1;
    }

    const auto& qr = *response;

    size_t running_count = qr.running.size();
    size_t pending_count = qr.pending.size();
    size_t paused_count = qr.paused.size();
    size_t completed_count = qr.completed.size();

    auto visibleWidth = [](const std::string& text) -> int {
        int width = 0;
        for (size_t i = 0; i < text.size();) {
            if (text[i] == '\033' && i + 1 < text.size() && text[i + 1] == '[') {
                i += 2;
                while (i < text.size() && text[i] != 'm') {
                    ++i;
                }
                if (i < text.size()) {
                    ++i;
                }
            } else {
                ++width;
                ++i;
            }
        }
        return width;
    };

    auto padRight = [&visibleWidth](const std::string& text, int width) -> std::string {
        std::string result = text;
        const int padding = width - visibleWidth(text);
        if (padding > 0) {
            result += std::string(static_cast<size_t>(padding), ' ');
        }
        return result;
    };

    auto padLeft = [&visibleWidth](const std::string& text, int width) -> std::string {
        const int padding = width - visibleWidth(text);
        if (padding <= 0) {
            return text;
        }
        return std::string(static_cast<size_t>(padding), ' ') + text;
    };

    auto repeatText = [](const std::string& token, int count) -> std::string {
        std::string result;
        for (int i = 0; i < count; ++i) {
            result += token;
        }
        return result;
    };

    auto detectTerminalWidth = []() -> int {
        const char* columns_env = std::getenv("COLUMNS");
        if (columns_env != nullptr) {
            try {
                const int columns = std::stoi(columns_env);
                if (columns > 40) {
                    return columns;
                }
            } catch (const std::exception&) {
            }
        }

        struct winsize ws {};
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 40) {
            return static_cast<int>(ws.ws_col);
        }

        return 120;
    };

    auto dimText = [](const std::string& text) -> std::string {
        return Color::dim() + text + Color::reset();
    };

    auto dashCell = [&dimText]() -> std::string {
        return dimText("-");
    };

    auto joinInts = [](const std::vector<int>& values) -> std::string {
        if (values.empty()) {
            return "";
        }

        std::ostringstream oss;
        for (size_t i = 0; i < values.size(); ++i) {
            if (i > 0) {
                oss << ",";
            }
            oss << values[i];
        }
        return oss.str();
    };

    auto formatDuration = [&dashCell](const TaskInfo& task) -> std::string {
        if (task.duration_seconds <= 0) {
            return dashCell();
        }

        const int64_t seconds = task.duration_seconds;
        const int hours = static_cast<int>(seconds / 3600);
        const int minutes = static_cast<int>((seconds % 3600) / 60);
        const int secs = static_cast<int>(seconds % 60);

        std::ostringstream oss;
        oss << std::setfill('0') << std::setw(2) << hours << ":"
            << std::setfill('0') << std::setw(2) << minutes << ":"
            << std::setfill('0') << std::setw(2) << secs;
        return oss.str();
    };

    auto replaceHomeWithTilde = [](const std::string& path) -> std::string {
        const char* home = std::getenv("HOME");
        if (home == nullptr || home[0] == '\0') {
            return path;
        }

        const std::string home_path(home);
        if (path == home_path) {
            return "~";
        }
        if (path.rfind(home_path + "/", 0) == 0) {
            return "~" + path.substr(home_path.size());
        }
        return path;
    };

    auto collapsePath = [](const std::string& path, int max_width) -> std::string {
        if (max_width <= 0) {
            return path;
        }

        auto splitPathComponents = [](const std::string& value) {
            std::vector<std::string> parts;
            size_t start = 0;
            while (start < value.size()) {
                size_t slash = value.find('/', start);
                if (slash == std::string::npos) {
                    slash = value.size();
                }
                if (slash > start) {
                    parts.push_back(value.substr(start, slash - start));
                }
                start = slash + 1;
            }
            return parts;
        };

        if (static_cast<int>(path.size()) <= max_width && static_cast<int>(path.size()) <= 26) {
            return path;
        }

        const size_t last_slash = path.find_last_of('/');
        if (last_slash == std::string::npos) {
            if (max_width <= 3) {
                return path.substr(path.size() - static_cast<size_t>(max_width));
            }
            return "..." + path.substr(path.size() - static_cast<size_t>(max_width - 3));
        }

        const size_t prev_slash = (last_slash == 0) ? std::string::npos : path.rfind('/', last_slash - 1);
        const std::string tail = (prev_slash == std::string::npos)
            ? path.substr(last_slash + 1)
            : path.substr(prev_slash + 1);
        const std::vector<std::string> components = splitPathComponents(path);

        std::vector<std::string> candidates;
        if (path.rfind("~/", 0) == 0 && components.size() >= 4) {
            candidates.push_back("~/"
                                 + components[1]
                                 + "/.../"
                                 + components[components.size() - 2]
                                 + "/"
                                 + components.back());
        } else if (path.rfind("/", 0) == 0 && components.size() >= 4) {
            candidates.push_back("/"
                                 + components[0]
                                 + "/.../"
                                 + components[components.size() - 2]
                                 + "/"
                                 + components.back());
        }

        if (path.rfind("~/", 0) == 0) {
            const size_t first_component_end = path.find('/', 2);
            if (first_component_end != std::string::npos) {
                candidates.push_back(path.substr(0, first_component_end) + "/.../" + tail);
            }
            candidates.push_back("~/.../" + tail);
        } else if (path.rfind("/", 0) == 0) {
            const size_t first_component_end = path.find('/', 1);
            if (first_component_end != std::string::npos) {
                candidates.push_back(path.substr(0, first_component_end) + "/.../" + tail);
            }
            candidates.push_back("/.../" + tail);
        } else {
            candidates.push_back(".../" + tail);
        }

        for (const auto& candidate : candidates) {
            if (static_cast<int>(candidate.size()) <= max_width) {
                return candidate;
            }
        }

        if (max_width <= 3) {
            return path.substr(path.size() - static_cast<size_t>(max_width));
        }
        return "..." + path.substr(path.size() - static_cast<size_t>(max_width - 3));
    };

    auto workdirDisplayWidth = [&replaceHomeWithTilde, &visibleWidth](const std::string& path) -> int {
        return visibleWidth(replaceHomeWithTilde(path));
    };

    auto styleWorkdir = [&replaceHomeWithTilde, &collapsePath, detail_mode](const std::string& path, int max_width) -> std::string {
        const std::string expanded = replaceHomeWithTilde(path);
        const std::string normalized = detail_mode ? expanded : collapsePath(expanded, max_width);
        const size_t last_slash = normalized.find_last_of('/');
        if (last_slash == std::string::npos) {
            return Color::bold() + normalized + Color::reset();
        }

        const size_t prev_slash = (last_slash == 0) ? std::string::npos : normalized.rfind('/', last_slash - 1);
        if (prev_slash == std::string::npos) {
            return Color::dim() + normalized.substr(0, last_slash + 1) + Color::reset() +
                   Color::bold() + normalized.substr(last_slash + 1) + Color::reset();
        }

        return Color::dim() + normalized.substr(0, prev_slash + 1) + Color::reset() +
               Color::bold() + normalized.substr(prev_slash + 1) + Color::reset();
    };

    auto formatStatus = [](const TaskInfo& task) -> std::string {
        if (task.status == "running") {
            return Color::green() + Color::bold() + "RUNNING" + Color::reset();
        }
        if (task.status == "pending") {
            return Color::yellow() + Color::bold() + "PENDING" + Color::reset();
        }
        if (task.status == "paused") {
            return Color::magenta() + Color::bold() + "PAUSED" + Color::reset();
        }
        if (task.status == "cancelled") {
            return Color::gray() + "CANCELLED" + Color::reset();
        }
        if (task.status == "completed" && task.exit_code != 0) {
            return Color::red() + Color::bold() + "FAILED" + Color::reset();
        }
        if (task.status == "completed") {
            return Color::gray() + "COMPLETED" + Color::reset();
        }
        return Color::gray() + task.status + Color::reset();
    };

    auto formatNode = [&dashCell](const TaskInfo& task) -> std::string {
        if (!task.assigned_node.empty()) {
            return task.assigned_node;
        }
        if (!task.preferred_node.empty()) {
            return task.preferred_node + "*";
        }
        return dashCell();
    };

    auto formatCpu = [&joinInts, &dashCell](const TaskInfo& task) -> std::string {
        const std::string cpu_text = joinInts(task.cpus);
        return cpu_text.empty() ? dashCell() : cpu_text;
    };

    auto formatGpu = [&joinInts, &dashCell](const TaskInfo& task) -> std::string {
        const std::string gpu_text = joinInts(task.gpus);
        if (gpu_text.empty()) {
            return dashCell();
        }
        return Color::cyan() + "[" + gpu_text + "]" + Color::reset();
    };

    auto formatExit = [&dashCell](const TaskInfo& task) -> std::string {
        if (task.status == "running" || task.status == "pending" || task.status == "paused") {
            return dashCell();
        }
        if (task.exit_code == 0) {
            return Color::dim() + "0" + Color::reset();
        }
        return Color::red() + std::to_string(task.exit_code) + Color::reset();
    };

    const size_t displayed_count = show_all
        ? running_count + pending_count + paused_count + completed_count
        : running_count + pending_count + paused_count;

    if (summary_only) {
        std::cout << "队列统计: "
                  << Color::green() << running_count << Color::reset() << " 运行中"
                  << " | "
                  << Color::yellow() << pending_count << Color::reset() << " 排队中"
                  << " | "
                  << Color::magenta() << paused_count << Color::reset() << " 已暂停";
        if (show_all) {
            std::cout << " | "
                      << Color::cyan() << completed_count << Color::reset() << " 已完成";
        }
        std::cout << " | "
                  << Color::bold() << displayed_count << Color::reset()
                  << (show_all ? " 个任务" : " 个活跃任务")
                  << "\n";
        return 0;
    }

    if (displayed_count == 0) {
        std::cout << "Queue is empty\n";
        return 0;
    }

    struct QueueDisplayRow {
        std::string id;
        std::string status;
        std::string node;
        std::string exit_code;
        std::string duration;
        std::string cpu;
        std::string gpu;
        std::string workdir_raw;
    };

    auto buildRow = [&](const TaskInfo& task) -> QueueDisplayRow {
        QueueDisplayRow row;
        row.id = Color::cyan() + std::to_string(task.id) + Color::reset();
        row.status = formatStatus(task);
        row.node = formatNode(task);
        row.exit_code = formatExit(task);
        row.duration = formatDuration(task);
        row.cpu = formatCpu(task);
        row.gpu = formatGpu(task);
        row.workdir_raw = task.workdir;
        return row;
    };

    std::vector<QueueDisplayRow> running_rows;
    std::vector<QueueDisplayRow> pending_rows;
    std::vector<QueueDisplayRow> paused_rows;
    std::vector<QueueDisplayRow> completed_rows;

    for (const auto& task : qr.running) {
        running_rows.push_back(buildRow(task));
    }
    for (const auto& task : qr.pending) {
        pending_rows.push_back(buildRow(task));
    }
    for (const auto& task : qr.paused) {
        paused_rows.push_back(buildRow(task));
    }
    for (const auto& task : qr.completed) {
        completed_rows.push_back(buildRow(task));
    }

    int id_width = std::max(4, visibleWidth("ID"));
    int status_width = std::max(10, visibleWidth("STATUS"));
    int node_width = std::max(6, visibleWidth("NODE"));
    int exit_width = std::max(4, visibleWidth("EXIT"));
    int duration_width = std::max(8, visibleWidth("DURATION"));
    int cpu_width = std::max(3, visibleWidth("CPU"));
    int gpu_width = std::max(5, visibleWidth("GPU"));

    auto updateFixedWidths = [&](const QueueDisplayRow& row) {
        id_width = std::max(id_width, visibleWidth(row.id));
        status_width = std::max(status_width, visibleWidth(row.status));
        node_width = std::max(node_width, visibleWidth(row.node));
        duration_width = std::max(duration_width, visibleWidth(row.duration));
        cpu_width = std::max(cpu_width, visibleWidth(row.cpu));
        gpu_width = std::max(gpu_width, visibleWidth(row.gpu));
        if (show_all) {
            exit_width = std::max(exit_width, visibleWidth(row.exit_code));
        }
    };

    for (const auto& row : running_rows) {
        updateFixedWidths(row);
    }
    for (const auto& row : pending_rows) {
        updateFixedWidths(row);
    }
    for (const auto& row : paused_rows) {
        updateFixedWidths(row);
    }
    for (const auto& row : completed_rows) {
        updateFixedWidths(row);
    }

    int max_workdir_width = visibleWidth("WORKDIR");
    if (detail_mode) {
        for (const auto& row : running_rows) {
            max_workdir_width = std::max(max_workdir_width, workdirDisplayWidth(row.workdir_raw));
        }
        for (const auto& row : pending_rows) {
            max_workdir_width = std::max(max_workdir_width, workdirDisplayWidth(row.workdir_raw));
        }
        for (const auto& row : paused_rows) {
            max_workdir_width = std::max(max_workdir_width, workdirDisplayWidth(row.workdir_raw));
        }
        for (const auto& row : completed_rows) {
            max_workdir_width = std::max(max_workdir_width, workdirDisplayWidth(row.workdir_raw));
        }
    }

    const int terminal_width = detectTerminalWidth();
    const int fixed_width = id_width + status_width + node_width + duration_width + cpu_width + gpu_width
        + (show_all ? exit_width : 0);
    const int displayed_column_count = show_all ? 8 : 7;
    const int separator_width = 3 * (displayed_column_count - 1);
    const int workdir_width = detail_mode
        ? max_workdir_width
        : std::max(visibleWidth("WORKDIR"),
                   std::min(36, std::max(24, terminal_width - fixed_width - separator_width)));

    std::vector<int> column_widths = {id_width, status_width, node_width};
    if (show_all) {
        column_widths.push_back(exit_width);
    }
    column_widths.push_back(duration_width);
    column_widths.push_back(cpu_width);
    column_widths.push_back(gpu_width);
    column_widths.push_back(workdir_width);

    auto buildDivider = [&](const std::string& joint) -> std::string {
        std::string divider;
        for (size_t i = 0; i < column_widths.size(); ++i) {
            if (i > 0) {
                divider += joint;
            }
            divider += repeatText("─", column_widths[i]);
        }
        return divider;
    };

    auto printCells = [&](const std::vector<std::pair<std::string, bool>>& cells) {
        for (size_t i = 0; i < cells.size(); ++i) {
            if (i > 0) {
                std::cout << " │ ";
            }
            if (cells[i].second) {
                std::cout << padLeft(cells[i].first, column_widths[i]);
            } else {
                std::cout << padRight(cells[i].first, column_widths[i]);
            }
        }
        std::cout << "\n";
    };

    auto printRow = [&](const QueueDisplayRow& row) {
        std::vector<std::pair<std::string, bool>> cells;
        cells.push_back({row.id, true});
        cells.push_back({row.status, false});
        cells.push_back({row.node, false});
        if (show_all) {
            cells.push_back({row.exit_code, true});
        }
        cells.push_back({row.duration, true});
        cells.push_back({row.cpu, true});
        cells.push_back({row.gpu, true});
        cells.push_back({styleWorkdir(row.workdir_raw, workdir_width), false});
        printCells(cells);
    };

    std::vector<std::pair<std::string, bool>> header_cells;
    header_cells.push_back({"ID", true});
    header_cells.push_back({"STATUS", false});
    header_cells.push_back({"NODE", false});
    if (show_all) {
        header_cells.push_back({"EXIT", true});
    }
    header_cells.push_back({"DURATION", true});
    header_cells.push_back({"CPU", true});
    header_cells.push_back({"GPU", true});
    header_cells.push_back({"WORKDIR", false});
    const std::string section_divider = buildDivider("─┼─");
    int table_width = 0;
    for (int width : column_widths) {
        table_width += width;
    }
    table_width += 3 * static_cast<int>(column_widths.size() - 1);
    const std::string table_border = repeatText("─", table_width);

    std::cout << Color::cyan() << Color::bold() << "MYQUEUE JOB QUEUE" << Color::reset() << "\n";
    std::cout << table_border << "\n";
    printCells(header_cells);
    std::cout << section_divider << "\n";

    bool printed_group = false;
    auto printGroup = [&](const std::vector<QueueDisplayRow>& rows) {
        if (rows.empty()) {
            return;
        }
        if (printed_group) {
            std::cout << section_divider << "\n";
        }
        for (const auto& row : rows) {
            printRow(row);
        }
        printed_group = true;
    };

    printGroup(running_rows);
    printGroup(pending_rows);
    printGroup(paused_rows);
    if (show_all) {
        printGroup(completed_rows);
    }

    std::cout << table_border << "\n";
    std::cout << "队列统计:  "
              << Color::green() << running_count << Color::reset() << " 运行中"
              << "  |  "
              << Color::yellow() << pending_count << Color::reset() << " 排队中"
              << "  |  "
              << Color::magenta() << paused_count << Color::reset() << " 已暂停";
    if (show_all) {
        std::cout << "  |  "
                  << Color::cyan() << completed_count << Color::reset() << " 已完成";
    }
    std::cout << "  |  "
              << Color::bold() << displayed_count << Color::reset()
              << (show_all ? " 个任务" : " 个活跃任务")
              << "\n";

    return 0;
}

std::vector<uint64_t> collectTaskIdsForAction(IPCClient& client,
                                              const std::string& mode) {
    auto response = client.queryQueue(true);
    if (!response.has_value()) {
        return {};
    }

    std::vector<uint64_t> ids;
    const auto append = [&ids](const std::vector<TaskInfo>& tasks) {
        for (const auto& task : tasks) {
            ids.push_back(task.id);
        }
    };

    if (mode == "pause_all") {
        append(response->running);
        append(response->pending);
        append(response->paused);
        return ids;
    }

    if (mode == "resume_all") {
        append(response->paused);
        return ids;
    }

    return {};
}

std::vector<uint64_t> collectTaskIdsFromSelectors(int argc,
                                                  char* argv[],
                                                  int start_index,
                                                  IPCClient& client,
                                                  const std::string& all_mode,
                                                  std::string* error_message = nullptr) {
    std::vector<std::string> selectors;
    for (int i = start_index; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--config") {
            ++i;
            continue;
        }
        if (!arg.empty() && arg[0] == '-') {
            continue;
        }
        selectors.push_back(arg);
    }

    if (selectors.empty()) {
        if (error_message != nullptr) {
            *error_message = "Missing task selector";
        }
        return {};
    }

    if (std::find(selectors.begin(), selectors.end(), "all") != selectors.end()) {
        return collectTaskIdsForAction(client, all_mode);
    }

    std::vector<uint64_t> task_ids;
    std::set<uint64_t> seen_ids;
    for (const auto& selector : selectors) {
        auto ids = TaskQueue::parseIdRange(selector);
        if (ids.empty()) {
            if (error_message != nullptr) {
                *error_message = "Invalid task selector: " + selector;
            }
            return {};
        }

        for (uint64_t id : ids) {
            if (seen_ids.insert(id).second) {
                task_ids.push_back(id);
            }
        }
    }

    return task_ids;
}

int handlePause(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Error: Missing task ID\n";
        std::cerr << "Usage: myqueue pause <id> [<id> ...] | <start>-<end> [<start>-<end> ...] | all\n";
        return 1;
    }

    Config config = Config::fromArgs(0, nullptr);
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    config.socket_path = cluster.centralSocketPath();
    IPCClient client(config.socket_path);

    if (!client.connect()) {
        std::cerr << "Error: Cannot connect to server. Is the server running?\n";
        return 1;
    }

    std::vector<uint64_t> task_ids;
    std::string error_message;
    task_ids = collectTaskIdsFromSelectors(argc, argv, 2, client, "pause_all", &error_message);

    if (task_ids.empty()) {
        if (!error_message.empty()) {
            std::cerr << "Error: " << error_message << "\n";
        } else {
            std::cerr << "Error: No tasks matched for pause\n";
        }
        return 1;
    }

    auto results = client.pauseTasks(task_ids);
    if (results.empty() && !task_ids.empty()) {
        std::cerr << "Error: Failed to pause tasks: " << client.lastError() << "\n";
        return 1;
    }

    bool all_ok = true;
    for (size_t i = 0; i < task_ids.size() && i < results.size(); ++i) {
        if (results[i]) {
            std::cout << "Task " << task_ids[i] << " paused\n";
        } else {
            std::cerr << "Failed to pause task " << task_ids[i] << "\n";
            all_ok = false;
        }
    }

    return all_ok ? 0 : 1;
}

int handleResume(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Error: Missing task ID\n";
        std::cerr << "Usage: myqueue resume <id> [<id> ...] | <start>-<end> [<start>-<end> ...] | all\n";
        return 1;
    }

    Config config = Config::fromArgs(0, nullptr);
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    config.socket_path = cluster.centralSocketPath();
    IPCClient client(config.socket_path);

    if (!client.connect()) {
        std::cerr << "Error: Cannot connect to server. Is the server running?\n";
        return 1;
    }

    std::vector<uint64_t> task_ids;
    std::string error_message;
    task_ids = collectTaskIdsFromSelectors(argc, argv, 2, client, "resume_all", &error_message);

    if (task_ids.empty()) {
        if (!error_message.empty()) {
            std::cerr << "Error: " << error_message << "\n";
        } else {
            std::cerr << "Error: No tasks matched for resume\n";
        }
        return 1;
    }

    auto results = client.resumeTasks(task_ids);
    if (results.empty() && !task_ids.empty()) {
        std::cerr << "Error: Failed to resume tasks: " << client.lastError() << "\n";
        return 1;
    }

    bool all_ok = true;
    for (size_t i = 0; i < task_ids.size() && i < results.size(); ++i) {
        if (results[i]) {
            std::cout << "Task " << task_ids[i] << " resumed\n";
        } else {
            std::cerr << "Failed to resume task " << task_ids[i] << "\n";
            all_ok = false;
        }
    }

    return all_ok ? 0 : 1;
}

// Stop command
int handleStop(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    Config config = Config::fromArgs(0, nullptr);
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    config.socket_path = cluster.centralSocketPath();
    IPCClient client(config.socket_path);

    if (!client.connect()) {
        std::cerr << "Error: Server is not running\n";
        return 1;
    }

    std::cout << "Stopping myqueue server...\n";

    if (client.shutdown()) {
        std::cout << "Server shutdown request sent successfully\n";
        return 0;
    } else {
        std::cerr << "Error: Failed to send shutdown request: " << client.lastError() << "\n";
        return 1;
    }
}

nlohmann::json buildWorkerStatusError(const ClusterNodeConfig& node, const std::string& error) {
    ServiceStatusResponse status;
    status.success = false;
    status.role = "worker";
    status.hostname = node.hostname;
    status.node_name = node.name;
    status.error = error;

    auto status_json = nlohmann::json::parse(status.toJson());
    status_json["query_source"] = "unavailable";
    status_json["transport_error"] = error;
    return status_json;
}

nlohmann::json serviceStatusToJson(const ServiceStatusResponse& status) {
    return nlohmann::json::parse(status.toJson());
}

nlohmann::json clusterNodeServiceStatusToJson(const ClusterNodeServiceStatus& node_status) {
    nlohmann::json status = serviceStatusToJson(node_status.status);
    status["query_source"] = node_status.query_source;
    status["stale"] = node_status.stale;
    if (!node_status.transport_error.empty()) {
        status["transport_error"] = node_status.transport_error;
    }
    return status;
}

ServiceStatusQueryRequest buildServiceStatusQueryRequest(const ClusterConfig& cluster) {
    ServiceStatusQueryRequest request;
    request.control_plane_mode = cluster.control_plane.mode;
    request.fallback_to_ssh = cluster.control_plane.fallback_to_ssh;
    return request;
}

bool canDirectSshFallbackForServiceQueries(const ClusterConfig& cluster) {
    return cluster.control_plane.mode == "ssh" || cluster.control_plane.fallback_to_ssh;
}

std::optional<std::map<std::string, nlohmann::json>> queryWorkerStatusesFromCentral(
    const ClusterConfig& cluster,
    const ServiceStatusQueryRequest& request,
    std::string& error) {
    IPCClient client(cluster.centralSocketPath());
    if (!client.connect()) {
        error = client.lastError();
        return std::nullopt;
    }

    auto response = client.getClusterServiceStatus(request);
    if (!response.has_value()) {
        error = client.lastError();
        return std::nullopt;
    }

    std::map<std::string, nlohmann::json> statuses;
    for (const auto& node_status : response->nodes) {
        statuses[node_status.node_name] = clusterNodeServiceStatusToJson(node_status);
    }
    return statuses;
}

std::optional<nlohmann::json> queryRemoteWorkerStatus(const ClusterConfig& cluster,
                                                      const std::string& cluster_config_path,
                                                      const ClusterNodeConfig& node,
                                                      std::string& error) {
    std::ostringstream remote_cmd;
    remote_cmd << "env -u LC_ALL -u LANG -u LD_LIBRARY_PATH LC_ALL=C LANG=C "
               << shellQuote(getPreferredRemoteExecutablePath()) << " workerctl status "
               << "--config " << shellQuote(cluster_config_path)
               << " --json";

    auto result = runSshCommand(node, cluster.ssh_connect_timeout_sec, remote_cmd.str());
    if (!result.has_json) {
        error = result.output.empty() ? "worker status query failed" : result.output;
        return std::nullopt;
    }

    try {
        return serviceStatusToJson(ServiceStatusResponse::fromJson(result.json_payload));
    } catch (const std::exception& e) {
        error = e.what();
        return std::nullopt;
    }
}

bool collectWorkerStatusesForCli(int argc,
                                 char* argv[],
                                 const ClusterConfig& cluster,
                                 const std::string& cluster_config_path,
                                 const std::vector<const ClusterNodeConfig*>& targets,
                                 std::map<std::string, nlohmann::json>& worker_statuses,
                                 std::string& error) {
    worker_statuses.clear();
    error.clear();

    auto central_statuses = queryWorkerStatusesFromCentral(
        cluster,
        buildServiceStatusQueryRequest(cluster),
        error);
    if (central_statuses.has_value()) {
        worker_statuses = std::move(*central_statuses);
        for (const auto* node : targets) {
            if (worker_statuses.find(node->name) == worker_statuses.end()) {
                worker_statuses[node->name] = buildWorkerStatusError(
                    *node,
                    "Central server returned no status for node");
            }
        }
        return true;
    }

    if (!canDirectSshFallbackForServiceQueries(cluster)) {
        error = "Central worker-status query failed and SSH fallback is disabled: " + error;
        return false;
    }

    const ClusterNodeConfig* local_node = cluster.findNodeForLocalHost(getLocalHostname());
    for (const auto* node : targets) {
        if (local_node != nullptr && isSameClusterNode(*node, *local_node)) {
            Config local_worker_config = buildWorkerConfig(argc, argv, cluster);
            worker_statuses[node->name] =
                buildLocalServiceStatusJson(local_worker_config, "worker", true);
            continue;
        }

        std::string remote_error;
        auto remote_status = queryRemoteWorkerStatus(cluster, cluster_config_path, *node, remote_error);
        if (!remote_status.has_value()) {
            worker_statuses[node->name] = buildWorkerStatusError(*node, remote_error);
            continue;
        }

        nlohmann::json normalized = *remote_status;
        normalized["node_name"] = node->name;
        normalized["query_source"] = "ssh_fallback";
        worker_statuses[node->name] = std::move(normalized);
    }

    return true;
}

bool statusHasActiveTasks(const nlohmann::json& status, std::string& reason) {
    if (status.value("stale", false)) {
        reason = status.value("transport_error", "worker status cache is stale");
        return true;
    }

    if (!status.value("success", false)) {
        reason = status.value("transport_error", status.value("error", "worker status unavailable"));
        return true;
    }

    if (!status.contains("service") || !status["service"].is_object()) {
        return false;
    }

    const auto& service = status["service"];
    const bool running = service.value("running", false);
    const bool connectable = service.value("connectable", false);
    const int running_tasks = service.value("running_tasks", 0);
    const int pending_tasks = service.value("pending_tasks", 0);

    if (running && !connectable) {
        reason = "service is alive but queue is not connectable";
        return true;
    }

    if (running_tasks > 0 || pending_tasks > 0) {
        reason = std::to_string(running_tasks) + " running, " +
                 std::to_string(pending_tasks) + " pending";
        return true;
    }

    return false;
}

bool isServiceOrSupervisorRunning(const nlohmann::json& status) {
    const bool service_running =
        status.contains("service") &&
        status["service"].is_object() &&
        status["service"].value("running", false);
    const bool supervisor_running =
        status.contains("supervisor") &&
        status["supervisor"].is_object() &&
        status["supervisor"].value("running", false);
    return service_running || supervisor_running;
}

int visibleTextWidth(const std::string& text) {
    int width = 0;
    for (size_t i = 0; i < text.size();) {
        if (text[i] == '\033' && i + 1 < text.size() && text[i + 1] == '[') {
            i += 2;
            while (i < text.size() && text[i] != 'm') {
                ++i;
            }
            if (i < text.size()) {
                ++i;
            }
        } else {
            ++width;
            ++i;
        }
    }
    return width;
}

std::string padVisibleText(const std::string& text, int width) {
    std::string result = text;
    const int pad = width - visibleTextWidth(text);
    if (pad > 0) {
        result += std::string(static_cast<size_t>(pad), ' ');
    }
    return result;
}

std::string statusColorized(const std::string& state) {
    if (state == "RUNNING" || state == "UP") {
        return Color::green() + state + Color::reset();
    }
    if (state == "RECOVERING" || state == "DEGRADED") {
        return Color::yellow() + state + Color::reset();
    }
    if (state == "ERROR" || state == "DOWN") {
        return Color::red() + state + Color::reset();
    }
    return Color::gray() + state + Color::reset();
}

std::string boolBadge(bool value, const std::string& true_text = "yes", const std::string& false_text = "no") {
    return value
        ? Color::green() + true_text + Color::reset()
        : Color::gray() + false_text + Color::reset();
}

std::string numberBadge(int value, const std::string& color_hint = "") {
    const std::string text = std::to_string(value);
    if (value < 0) {
        return "-";
    }
    if (color_hint == "green") {
        return Color::green() + text + Color::reset();
    }
    if (color_hint == "yellow") {
        return Color::yellow() + text + Color::reset();
    }
    if (color_hint == "cyan") {
        return Color::cyan() + text + Color::reset();
    }
    if (color_hint == "red") {
        return Color::red() + text + Color::reset();
    }
    return text;
}

std::string deriveServiceDisplayState(const nlohmann::json& status) {
    if (!status.value("success", false)) {
        return "ERROR";
    }
    if (status.value("stale", false)) {
        return "DEGRADED";
    }

    const auto& service = status["service"];
    const bool running = service.value("running", false);
    const bool connectable = service.value("connectable", false);
    const bool has_supervisor = status.contains("supervisor") && status["supervisor"].is_object();
    const bool supervisor_running = has_supervisor && status["supervisor"].value("running", false);

    if (running && connectable) {
        return "RUNNING";
    }
    if (running && !connectable) {
        return "DEGRADED";
    }
    if (!running && supervisor_running) {
        return "RECOVERING";
    }
    return "STOPPED";
}

void printWrappedStatusLine(const std::string& prefix,
                            const std::string& value,
                            size_t width = 92) {
    const size_t prefix_width = prefix.size();
    if (prefix_width >= width || value.size() + prefix_width <= width) {
        std::cout << prefix << value << "\n";
        return;
    }

    std::cout << prefix;
    size_t pos = 0;
    size_t remaining = width - prefix_width;
    while (pos < value.size()) {
        size_t chunk = std::min(remaining, value.size() - pos);
        std::cout << value.substr(pos, chunk) << "\n";
        pos += chunk;
        if (pos < value.size()) {
            std::cout << std::string(prefix_width, ' ');
            remaining = width - prefix_width;
        }
    }
}

struct StatusOverviewRow {
    std::string component;
    std::string role;
    std::string state;
    int pid = 0;
    std::string tasks;
    int restarts = -1;
    std::string note;
};

StatusOverviewRow buildStatusOverviewRow(const std::string& component,
                                         const nlohmann::json& status) {
    StatusOverviewRow row;
    row.component = component;
    row.role = (component == "central") ? "Master" : "Worker";
    row.state = deriveServiceDisplayState(status);

    if (!status.value("success", false)) {
        row.pid = 0;
        row.tasks = "-";
        row.restarts = -1;
        row.note = status.value("transport_error", status.value("error", "unknown"));
        return row;
    }

    const auto& service = status["service"];
    row.pid = service.value("pid", 0);

    const int running_tasks = service.value("running_tasks", -1);
    const int pending_tasks = service.value("pending_tasks", -1);
    const int completed_tasks = service.value("completed_tasks", -1);
    std::ostringstream task_summary;
    task_summary << numberBadge(running_tasks, running_tasks > 0 ? "green" : "")
                 << "/" << numberBadge(pending_tasks, pending_tasks > 0 ? "yellow" : "")
                 << "/" << numberBadge(completed_tasks, completed_tasks > 0 ? "cyan" : "");
    row.tasks = task_summary.str();

    if (status.contains("supervisor") && status["supervisor"].is_object()) {
        const auto& supervisor = status["supervisor"];
        row.restarts = supervisor.value("restart_count", 0);
        row.note = supervisor.value("detail", "");
    } else {
        row.restarts = -1;
        row.note = service.value("detail", "");
    }

    const std::string queue_error = service.value("queue_error", "");
    if (!queue_error.empty()) {
        row.note = queue_error;
    }
    const std::string query_source = status.value("query_source", "");
    if (status.value("stale", false)) {
        row.note = query_source.empty() ? "stale_cache" : query_source;
    } else if (!query_source.empty() && query_source != "persistent_tcp") {
        row.note = query_source;
    }
    if (row.note.empty()) {
        row.note = "ok";
    }

    return row;
}

std::string restartBadge(int value) {
    if (value < 0) {
        return "-";
    }
    if (value == 0) {
        return Color::dim() + "0" + Color::reset();
    }
    return Color::red() + std::to_string(value) + Color::reset();
}

std::string noteBadge(const std::string& value, bool good = false) {
    if (value.empty()) {
        return Color::dim() + std::string("ok") + Color::reset();
    }
    if (good || value == "ok" || value == "running") {
        return Color::dim() + value + Color::reset();
    }
    return Color::yellow() + value + Color::reset();
}

void printStatusOverviewTable(const std::vector<StatusOverviewRow>& rows) {
    constexpr int kComponentWidth = 20;
    constexpr int kRoleWidth = 8;
    constexpr int kStateWidth = 12;
    constexpr int kPidWidth = 8;
    constexpr int kTasksWidth = 16;
    constexpr int kRestartWidth = 10;
    constexpr int kNoteWidth = 24;

    const std::string rule(114, '-');

    auto printRow = [&](const std::vector<std::string>& cells) {
        std::cout << "  "
                  << padVisibleText(cells[0], kComponentWidth) << "  "
                  << padVisibleText(cells[1], kRoleWidth) << "  "
                  << padVisibleText(cells[2], kStateWidth) << "  "
                  << padVisibleText(cells[3], kPidWidth) << "  "
                  << padVisibleText(cells[4], kTasksWidth) << "  "
                  << padVisibleText(cells[5], kRestartWidth) << "  "
                  << padVisibleText(cells[6], kNoteWidth) << "\n";
    };

    std::cout << Color::blue() << "[ SUMMARY ]" << Color::reset() << "\n\n";
    printRow({"COMPONENT", "ROLE", "STATE", "PID", "TASKS (R/P/C)", "RESTARTS", "NOTE"});
    std::cout << "  " << rule << "\n";

    for (const auto& row : rows) {
        printRow({
            row.component,
            row.role,
            statusColorized(row.state),
            row.pid > 0 ? std::to_string(row.pid) : "-",
            row.tasks,
            restartBadge(row.restarts),
            noteBadge(row.note, row.note == "ok" || row.note == "running")
        });
    }
}

void printServiceStatusSummary(const std::string& title, const nlohmann::json& status) {
    const std::string display_state = deriveServiceDisplayState(status);

    if (!status.value("success", false)) {
        std::cout << title << " [" << statusColorized("ERROR") << "]\n";
        printWrappedStatusLine("   `- Error : ",
                               status.value("transport_error",
                                            status.value("error", "unknown error")), 108);
        std::cout << "\n";
        return;
    }

    const auto& service = status["service"];
    const int running_tasks = service.value("running_tasks", -1);
    const int pending_tasks = service.value("pending_tasks", -1);
    const int completed_tasks = service.value("completed_tasks", -1);

    std::cout << title
              << " [" << statusColorized(display_state) << "]"
              << "  PID: " << Color::cyan() << service.value("pid", 0) << Color::reset()
              << "  |  Socket: "
              << boolBadge(service.value("socket_exists", false), "present", "missing")
              << "  |  Queue: " << boolBadge(service.value("connectable", false))
              << "  |  Tasks: "
              << numberBadge(running_tasks, running_tasks > 0 ? "green" : "") << " / "
              << numberBadge(pending_tasks, pending_tasks > 0 ? "yellow" : "") << " / "
              << numberBadge(completed_tasks, completed_tasks > 0 ? "cyan" : "") << "\n";

    if (status.contains("supervisor") && status["supervisor"].is_object()) {
        const auto& supervisor = status["supervisor"];
        const std::string supervisor_state = supervisor.value("running", false) ? "RUNNING" : "STOPPED";
        std::cout << "   |- Guard    : "
                  << statusColorized(supervisor_state)
                  << " (PID: " << Color::cyan() << supervisor.value("pid", 0) << Color::reset()
                  << ")"
                  << " | Restarts: " << restartBadge(supervisor.value("restart_count", 0));
        const std::string supervisor_detail = supervisor.value("detail", "");
        if (!supervisor_detail.empty()) {
            std::cout << " | Msg: " << noteBadge(supervisor_detail, supervisor_detail == "running");
        }
        std::cout << "\n";
    }

    printWrappedStatusLine("   |- Data Dir : ",
                           Color::dim() + status.value("data_dir", "") + Color::reset(), 112);
    printWrappedStatusLine("   |- Log Dir  : ",
                           Color::dim() + status.value("log_dir", "") + Color::reset(), 112);
    printWrappedStatusLine("   `- Socket   : ",
                           Color::dim() + status.value("socket_path", "") + Color::reset(), 112);

    const std::string query_source = status.value("query_source", "");
    if (!query_source.empty()) {
        std::string source_value = query_source;
        if (status.value("stale", false)) {
            source_value += " (stale)";
        }
        printWrappedStatusLine("      Source : ", noteBadge(source_value, query_source == "persistent_tcp"), 112);
    }

    const std::string service_detail = service.value("detail", "");
    if (!service_detail.empty()) {
        printWrappedStatusLine("      Detail : ", noteBadge(service_detail, service_detail == "running"), 112);
    }
    const std::string queue_error = service.value("queue_error", "");
    if (!queue_error.empty()) {
        printWrappedStatusLine("      Queue  : ", Color::red() + queue_error + Color::reset(), 112);
    }
    const std::string transport_error = status.value("transport_error", "");
    if (!transport_error.empty()) {
        printWrappedStatusLine("      Transport: ", Color::yellow() + transport_error + Color::reset(), 112);
    }
    std::cout << "\n";
}

int handleStatus(int argc, char* argv[]) {
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    const std::string cluster_config_path = getResolvedClusterConfigPath(argc, argv);
    auto node_filter = getOptionValue(argc, argv, "--node");

    Config central_config = buildCentralConfig(argc, argv, cluster);
    nlohmann::json central_status = buildLocalServiceStatusJson(central_config, "central", false);
    std::cout << Color::cyan() << Color::bold()
              << "=== MyQueue Service Status ==="
              << Color::reset() << "\n";
    std::cout << "Updated: " << currentTimestamp() << "\n";
    std::cout << std::string(109, '-') << "\n";

    std::vector<const ClusterNodeConfig*> targets;
    if (node_filter.has_value()) {
        targets = resolveTargetNodes(cluster, *node_filter);
        if (targets.empty()) {
            std::cerr << "Error: Unknown node specification: " << *node_filter << "\n";
            return 1;
        }
    } else {
        for (const auto& node : cluster.nodes) {
            targets.push_back(&node);
        }
    }

    std::map<std::string, nlohmann::json> worker_statuses;
    std::string worker_status_error;
    if (!collectWorkerStatusesForCli(argc,
                                     argv,
                                     cluster,
                                     cluster_config_path,
                                     targets,
                                     worker_statuses,
                                     worker_status_error)) {
        std::cerr << "Error: " << worker_status_error << "\n";
        return 1;
    }

    std::vector<std::pair<std::string, nlohmann::json>> worker_entries;
    int worker_running = 0;
    int worker_stopped = 0;
    int worker_issue = 0;
    for (const auto* node : targets) {
        nlohmann::json worker_status = worker_statuses.count(node->name)
            ? worker_statuses.at(node->name)
            : buildWorkerStatusError(*node, "worker status unavailable");

        std::ostringstream label;
        label << node->name << " (" << node->hostname << ")";
        worker_entries.push_back({label.str(), worker_status});

        const std::string state = deriveServiceDisplayState(worker_status);
        if (state == "RUNNING") {
            ++worker_running;
        } else if (state == "STOPPED") {
            ++worker_stopped;
        } else {
            ++worker_issue;
        }
    }

    std::vector<StatusOverviewRow> overview_rows;
    overview_rows.push_back(buildStatusOverviewRow("central", central_status));
    for (const auto& entry : worker_entries) {
        overview_rows.push_back(buildStatusOverviewRow(entry.first, entry.second));
    }

    printStatusOverviewTable(overview_rows);
    std::cout << "\n" << std::string(109, '-') << "\n";
    std::cout << Color::blue() << "[ DETAILS ]" << Color::reset() << "\n\n";
    printServiceStatusSummary("Central", central_status);
    for (const auto& entry : worker_entries) {
        std::ostringstream title;
        title << "Worker " << entry.first;
        printServiceStatusSummary(title.str(), entry.second);
    }

    std::cout << std::string(109, '-') << "\n";
    std::cout << "Cluster Summary:  "
              << statusColorized("RUNNING") << " "
              << numberBadge(worker_running, worker_running > 0 ? "green" : "") << " running"
              << "  |  " << Color::gray() << "STOPPED" << Color::reset() << " "
              << numberBadge(worker_stopped, worker_stopped > 0 ? "yellow" : "") << " stopped"
              << "  |  " << statusColorized("ERROR") << " "
              << numberBadge(worker_issue, worker_issue > 0 ? "red" : "") << " issues\n";

    return 0;
}

int restartCentralService(int argc, char* argv[], bool force) {
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    Config config = buildCentralConfig(argc, argv, cluster);
    std::string reason;
    if (!force && centralHasActiveTasks(config, reason)) {
        std::cerr << "Error: Refusing to restart central server because tasks are active: "
                  << reason << "\n";
        return 1;
    }

    IPCClient client(config.socket_path);
    if (client.connect()) {
        (void)client.shutdown();
    }

    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config.socket_path);
    auto pid_opt = readPidFile(runtime_paths.pid_file);
    if (pid_opt.has_value() && isProcessAlive(*pid_opt)) {
        (void)kill(*pid_opt, SIGTERM);
        (void)waitForProcessExit(*pid_opt, 5000);
        if (force && isProcessAlive(*pid_opt)) {
            (void)kill(*pid_opt, SIGKILL);
            (void)waitForProcessExit(*pid_opt, 1000);
        }
    }

    return handleServer(argc, argv);
}

int restartWorkers(int argc, char* argv[], bool force) {
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    const std::string cluster_config_path = getResolvedClusterConfigPath(argc, argv);
    auto node_filter = getOptionValue(argc, argv, "--node");
    std::vector<const ClusterNodeConfig*> targets;

    if (node_filter.has_value()) {
        targets = resolveTargetNodes(cluster, *node_filter);
    } else {
        for (const auto& node : cluster.nodes) {
            if (node.enabled) {
                targets.push_back(&node);
            }
        }
    }

    if (targets.empty()) {
        std::cerr << "Error: No valid worker targets specified\n";
        return 1;
    }

    const ClusterNodeConfig* local_node = cluster.findNodeForLocalHost(getLocalHostname());
    std::map<std::string, nlohmann::json> worker_statuses;
    std::string worker_status_error;
    if (!collectWorkerStatusesForCli(argc,
                                     argv,
                                     cluster,
                                     cluster_config_path,
                                     targets,
                                     worker_statuses,
                                     worker_status_error)) {
        std::cerr << "Error: " << worker_status_error << "\n";
        return 1;
    }

    for (const auto* node : targets) {
        bool worker_running = false;
        const nlohmann::json worker_status = worker_statuses.count(node->name)
            ? worker_statuses.at(node->name)
            : buildWorkerStatusError(*node, "worker status unavailable");
        if (!force) {
            std::string reason;
            if (local_node != nullptr && isSameClusterNode(*node, *local_node)) {
                Config config = buildWorkerConfig(argc, argv, cluster);
                nlohmann::json local_status = buildLocalServiceStatusJson(config, "worker", true);
                worker_running = isServiceOrSupervisorRunning(local_status);
                if (localWorkerHasActiveTasks(config, reason)) {
                    std::cerr << "Error: Refusing to restart " << node->name
                              << " because tasks are active: " << reason << "\n";
                    return 1;
                }
            } else {
                worker_running = isServiceOrSupervisorRunning(worker_status);
                if (statusHasActiveTasks(worker_status, reason)) {
                    std::cerr << "Error: Refusing to restart " << node->name
                              << " because tasks are active: " << reason << "\n";
                    return 1;
                }
            }
        } else if (local_node != nullptr && isSameClusterNode(*node, *local_node)) {
            Config config = buildWorkerConfig(argc, argv, cluster);
            nlohmann::json local_status = buildLocalServiceStatusJson(config, "worker", true);
            worker_running = isServiceOrSupervisorRunning(local_status);
        } else {
            worker_running = isServiceOrSupervisorRunning(worker_status);
        }

        std::vector<const ClusterNodeConfig*> single_target{node};
        if (local_node != nullptr && isSameClusterNode(*node, *local_node)) {
            if (worker_running && stopLocalWorker(cluster, argc, argv) != 0) {
                return 1;
            }
            if (startLocalWorker(cluster, argc, argv) != 0) {
                return 1;
            }
            std::cout << node->name << ": worker restarted\n";
            continue;
        }

        if (worker_running) {
            if (runRemoteWorkerCommand(cluster, cluster_config_path, single_target,
                                       "worker-stop", false, false, force) != 0) {
                return 1;
            }
        }
        if (runRemoteWorkerCommand(cluster, cluster_config_path, single_target,
                                   "worker", false, false, false) != 0) {
            return 1;
        }
        std::cout << node->name << ": worker restarted\n";
    }

    return 0;
}

int handleRestart(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Error: Missing restart target\n";
        std::cerr << "Usage: myqueue restart <server|worker|all> [--node <name|all>] [--force]\n";
        return 1;
    }

    const std::string target = argv[2];
    const bool force = hasOption(argc, argv, "--force");

    if (target == "server") {
        return restartCentralService(argc, argv, force);
    }
    if (target == "worker") {
        return restartWorkers(argc, argv, force);
    }
    if (target == "all") {
        if (restartWorkers(argc, argv, force) != 0) {
            return 1;
        }
        return restartCentralService(argc, argv, force);
    }

    std::cerr << "Error: Unknown restart target: " << target << "\n";
    return 1;
}

int handleResourceImpl(int argc, char* argv[], bool force_live_query) {
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    std::optional<ResourceStatusResponse> response;
    const std::string cluster_config_path = getResolvedClusterConfigPath(argc, argv);
    std::map<std::string, std::string> query_source_by_node;
    std::map<std::string, long long> latency_ms_by_node;
    const bool show_detail = hasOption(argc, argv, "-d") || hasOption(argc, argv, "--detail");
    const bool status_sync_overridden = getOptionValue(argc, argv, "--status-sync-mode").has_value();

    if (force_live_query) {
        response = queryClusterResourcesLive(cluster, cluster_config_path, query_source_by_node, latency_ms_by_node);
    } else if (status_sync_overridden && cluster.status_sync.mode == "ssh_polling") {
        response = queryClusterResourcesLive(cluster, cluster_config_path, query_source_by_node, latency_ms_by_node);
    } else if (status_sync_overridden && cluster.status_sync.mode == "shared_file") {
        response = queryClusterResourcesSharedFile(cluster, query_source_by_node, latency_ms_by_node);
    } else {
        IPCClient client(cluster.centralSocketPath());
        if (!client.connect()) {
            std::cerr << "Error: Cannot connect to central server. Is it running?\n";
            return 1;
        }

        response = client.getResourceStatus();
        if (!response.has_value()) {
            std::cerr << "Error: Failed to query cluster resources: " << client.lastError() << "\n";
            return 1;
        }

        const std::string query_source =
            (cluster.status_sync.mode == "shared_file")
                ? "shared_file"
                : (cluster.status_sync.mode == "control_plane_push" ? "control_push" : "cache");
        for (const auto& node : response->nodes) {
            query_source_by_node[node.node_name] = query_source;
        }
    }

    auto shortGpuName = [](const std::string& name) -> std::string {
        if (name.find("A100") != std::string::npos) {
            return "A100-40G";
        }
        if (name.find("A800") != std::string::npos) {
            return "A800-80G";
        }
        if (name.empty()) {
            return "-";
        }
        return name.substr(0, std::min<size_t>(12, name.size()));
    };

    auto colorizedNodeState = [&](const NodeResourceSnapshot& node) -> std::string {
        if (!node.online) {
            return Color::red() + "OFFLINE" + Color::reset();
        }
        if (node.maintenance) {
            return Color::magenta() + "MAINT" + Color::reset();
        }
        return Color::green() + "ONLINE" + Color::reset();
    };

    auto colorizedCpuUtil = [&](double util) -> std::string {
        if (util < 0.0) {
            return "-";
        }

        std::ostringstream oss;
        oss << std::fixed << std::setprecision(1) << util << "%";
        const std::string text = oss.str();
        if (util >= 80.0) {
            return Color::red() + text + Color::reset();
        }
        if (util >= 30.0) {
            return Color::yellow() + text + Color::reset();
        }
        return Color::green() + text + Color::reset();
    };

    auto colorizedAvailability = [&](int available, int total) -> std::string {
        if (total <= 0) {
            return "-";
        }
        std::ostringstream oss;
        oss << available << "/" << total;
        const std::string text = oss.str();
        if (available == 0) {
            return Color::red() + text + Color::reset();
        }
        if (available == total) {
            return Color::green() + text + Color::reset();
        }
        return Color::yellow() + text + Color::reset();
    };

    auto gpuLoadColor = [&](double pct, bool is_busy, bool allocated) -> std::string {
        if (allocated || pct >= 80.0) {
            return Color::red();
        }
        if (is_busy || pct >= 20.0) {
            return Color::yellow();
        }
        return Color::green();
    };

    auto gpuStateLabel = [&](const GPUResourceInfo& gpu) -> std::string {
        const double pct = gpu.memory_total_mb > 0
            ? (100.0 * static_cast<double>(gpu.memory_used_mb) / static_cast<double>(gpu.memory_total_mb))
            : 0.0;
        if (gpu.allocated || pct >= 80.0) {
            return Color::red() + "HEAVY" + Color::reset();
        }
        if (gpu.is_busy || pct >= 20.0) {
            return Color::yellow() + "BUSY " + Color::reset();
        }
        return Color::green() + "IDLE " + Color::reset();
    };

    auto gpuMemoryBar = [&](int used_mb, int total_mb, bool is_busy, bool allocated) -> std::string {
        constexpr int kBarWidth = 10;
        if (total_mb <= 0) {
            return "[----------]";
        }

        const double pct = (100.0 * static_cast<double>(used_mb)) / static_cast<double>(total_mb);
        int filled = static_cast<int>(pct / 10.0 + 0.5);
        if (filled < 0) {
            filled = 0;
        }
        if (filled > kBarWidth) {
            filled = kBarWidth;
        }

        std::string result = "[";
        result += gpuLoadColor(pct, is_busy, allocated);
        result += std::string(static_cast<size_t>(filled), '#');
        result += Color::gray();
        result += std::string(static_cast<size_t>(kBarWidth - filled), '.');
        result += Color::reset();
        result += "]";
        return result;
    };

    auto formatGpuCell = [&](const GPUResourceInfo& gpu, const std::string& gpu_name) -> std::string {
        const int total_mb = gpu.memory_total_mb > 0 ? gpu.memory_total_mb : 1;
        const int pct = static_cast<int>(
            (100.0 * static_cast<double>(gpu.memory_used_mb) / static_cast<double>(total_mb)) + 0.5);

        std::ostringstream oss;
        oss << "[" << gpu.device_id << "] "
            << std::left << std::setw(9) << shortGpuName(gpu_name) << " "
            << gpuStateLabel(gpu) << " "
            << gpuMemoryBar(gpu.memory_used_mb, gpu.memory_total_mb, gpu.is_busy, gpu.allocated) << " "
            << std::right << std::setw(3) << pct << "% "
            << std::setw(5) << gpu.memory_used_mb << "M "
            << std::setw(2) << gpu.process_count << "P";
        if (gpu.allocated) {
            oss << " " << Color::cyan() << "A" << Color::reset();
        } else {
            oss << "  ";
        }
        return oss.str();
    };

    constexpr int kSummaryNodeWidth = 18;
    constexpr int kSummaryStateWidth = 12;
    constexpr int kSummaryGpuWidth = 10;
    constexpr int kSummaryCpuWidth = 10;
    constexpr int kSummaryUtilWidth = 10;
    constexpr int kSummaryQueryWidth = 12;
    constexpr int kSummaryUpdatedWidth = 23;
    constexpr int kSummaryWidth = kSummaryNodeWidth + kSummaryStateWidth + kSummaryGpuWidth +
                                  kSummaryCpuWidth + kSummaryUtilWidth + kSummaryQueryWidth +
                                  kSummaryUpdatedWidth + 20;

    auto printSummaryBorder = [&]() {
        std::cout << "+" << std::string(static_cast<size_t>(kSummaryWidth), '-') << "+\n";
    };

    auto printSummaryRow = [&](const std::vector<std::string>& cells) {
        std::cout << "| "
                  << padVisibleText(cells[0], kSummaryNodeWidth) << " | "
                  << padVisibleText(cells[1], kSummaryStateWidth) << " | "
                  << padVisibleText(cells[2], kSummaryGpuWidth) << " | "
                  << padVisibleText(cells[3], kSummaryCpuWidth) << " | "
                  << padVisibleText(cells[4], kSummaryUtilWidth) << " | "
                  << padVisibleText(cells[5], kSummaryQueryWidth) << " | "
                  << padVisibleText(cells[6], kSummaryUpdatedWidth) << " |\n";
    };

    constexpr int kCardWidth = 112;
    constexpr int kGpuCellWidth = 52;
    const std::string cardDivider(kCardWidth, '-');

    auto printCardLine = [&](const std::string& content = "") {
        std::cout << content << "\n";
    };

    auto summaryQueryMode = [&]() -> std::string {
        if (force_live_query) {
            return "res-d/live";
        }
        if (cluster.status_sync.mode == "control_plane_push") {
            return "control_push";
        }
        if (cluster.status_sync.mode == "shared_file") {
            return "shared_file";
        }
        return "ssh_polling";
    };

    int total_online = 0;
    int total_issues = 0;
    int total_available_gpus = 0;
    int total_gpus = 0;

    std::cout << Color::cyan() << Color::bold()
              << "=== Cluster Resource Status ==="
              << Color::reset() << "\n";
    if (force_live_query) {
        std::cout << "Mode: " << Color::yellow() << "res-d (live query)" << Color::reset() << "\n";
    } else {
        std::cout << "Mode: " << Color::yellow() << summaryQueryMode() << Color::reset() << "\n";
    }

    printSummaryBorder();
    printSummaryRow({"Node", "State", "GPU Free", "CPU Free", "CPU%", "Query", "Updated"});
    printSummaryBorder();

    for (const auto& node : response->nodes) {
        const ClusterNodeConfig* node_cfg = cluster.findNodeByName(node.node_name);
        const std::string gpu_model = node_cfg != nullptr ? node_cfg->gpu_model : "";
        const std::string driver_version = !node.driver_version.empty()
            ? node.driver_version
            : (node_cfg != nullptr ? node_cfg->driver_version : "");
        const std::string cuda_version = !node.cuda_version.empty()
            ? node.cuda_version
            : (node_cfg != nullptr ? node_cfg->cuda_version : "");
        auto source_it = query_source_by_node.find(node.node_name);
        const std::string query_source = source_it != query_source_by_node.end()
            ? source_it->second
            : summaryQueryMode();
        auto latency_it = latency_ms_by_node.find(node.node_name);
        std::ostringstream updated;
        updated << (node.updated_at.empty() ? "-" : node.updated_at);
        if (latency_it != latency_ms_by_node.end()) {
            updated << " / " << latency_it->second << "ms";
        }

        if (node.online) {
            ++total_online;
        }
        if (!node.online || node.maintenance || !node.error.empty()) {
            ++total_issues;
        }
        total_available_gpus += static_cast<int>(node.available_gpus.size());
        total_gpus += node.total_gpus;

        printSummaryRow({
            node.node_name + " (" + node.hostname + ")",
            colorizedNodeState(node),
            colorizedAvailability(static_cast<int>(node.available_gpus.size()), node.total_gpus),
            colorizedAvailability(static_cast<int>(node.available_cpus.size()), node.total_cpus),
            colorizedCpuUtil(node.avg_cpu_utilization),
            Color::dim() + query_source + Color::reset(),
            Color::dim() + updated.str() + Color::reset()
        });
    }

    printSummaryBorder();
    std::cout << "Nodes: " << response->nodes.size()
              << "  Online: " << Color::green() << total_online << Color::reset()
              << "  Issues: " << (total_issues > 0 ? Color::red() : Color::green())
              << total_issues << Color::reset()
              << "  GPU Free: " << colorizedAvailability(total_available_gpus, total_gpus)
              << "\n\n";

    if (!show_detail) {
        return 0;
    }

    for (const auto& node : response->nodes) {
        const ClusterNodeConfig* node_cfg = cluster.findNodeByName(node.node_name);
        const std::string gpu_model = node_cfg != nullptr ? node_cfg->gpu_model : "";
        const std::string driver_version = !node.driver_version.empty()
            ? node.driver_version
            : (node_cfg != nullptr ? node_cfg->driver_version : "");
        const std::string cuda_version = !node.cuda_version.empty()
            ? node.cuda_version
            : (node_cfg != nullptr ? node_cfg->cuda_version : "");

        auto source_it = query_source_by_node.find(node.node_name);
        const std::string query_source = source_it != query_source_by_node.end()
            ? source_it->second
            : summaryQueryMode();
        auto latency_it = latency_ms_by_node.find(node.node_name);

        printCardLine(cardDivider);

        std::ostringstream header;
        header << Color::cyan() << Color::bold() << node.node_name << Color::reset()
               << Color::gray() << " (" << node.hostname << ")" << Color::reset()
               << "  " << colorizedNodeState(node)
               << "  GPU Free: " << colorizedAvailability(static_cast<int>(node.available_gpus.size()), node.total_gpus)
               << "  CPU Free: " << colorizedAvailability(static_cast<int>(node.available_cpus.size()), node.total_cpus)
               << "  CPU: " << colorizedCpuUtil(node.avg_cpu_utilization);
        printCardLine(header.str());

        std::ostringstream meta;
        meta << Color::dim()
             << "  Driver: " << (driver_version.empty() ? "-" : driver_version)
             << "  |  CUDA: " << (cuda_version.empty() ? "-" : cuda_version)
             << "  |  Query: " << query_source;
        if (latency_it != latency_ms_by_node.end()) {
            meta << "  |  Latency: " << latency_it->second << "ms";
        }
        if (!node.updated_at.empty()) {
            meta << "  |  Updated: " << node.updated_at;
        }
        meta << Color::reset();
        printCardLine(meta.str());

        if (!node.error.empty()) {
            printCardLine("  " + Color::red() + "Error: " + node.error + Color::reset());
        }

        if (!node.online || node.gpus.empty()) {
            printCardLine("");
            continue;
        }

        printCardLine("  " + Color::blue() + "GPU Status" + Color::reset());

        auto gpus = node.gpus;
        std::sort(gpus.begin(), gpus.end(),
                  [](const GPUResourceInfo& lhs, const GPUResourceInfo& rhs) {
                      return lhs.device_id < rhs.device_id;
                  });

        for (size_t i = 0; i < gpus.size(); i += 2) {
            std::string left_cell = padVisibleText(
                formatGpuCell(gpus[i], !gpus[i].name.empty() ? gpus[i].name : gpu_model),
                kGpuCellWidth);
            std::string right_cell(kGpuCellWidth, ' ');
            if (i + 1 < gpus.size()) {
                right_cell = padVisibleText(
                    formatGpuCell(gpus[i + 1], !gpus[i + 1].name.empty() ? gpus[i + 1].name : gpu_model),
                    kGpuCellWidth);
            }

            printCardLine("    " + left_cell + " | " + right_cell);
        }

        printCardLine("");
    }

    return 0;
}

// Resource status command
int handleResource(int argc, char* argv[]) {
    return handleResourceImpl(argc, argv, false);
}

// Direct live resource status command
int handleResourceDirect(int argc, char* argv[]) {
    return handleResourceImpl(argc, argv, true);
}

// Delete command
int handleDelete(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Error: Missing task ID\n";
        std::cerr << "Usage: myqueue del <id> | <start>-<end> | all\n";
        return 1;
    }

    Config config = Config::fromArgs(0, nullptr);
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    config.socket_path = cluster.centralSocketPath();
    IPCClient client(config.socket_path);

    if (!client.connect()) {
        std::cerr << "Error: Cannot connect to server. Is the server running?\n";
        return 1;
    }

    // Check for "all" argument
    std::string first_arg = argv[2];
    if (first_arg == "all") {
        // Delete all tasks
        std::cout << "Deleting all tasks...\n";

        auto result = client.deleteAll();
        if (result.has_value()) {
            std::cout << "Deleted " << result->deleted_count << " tasks ("
                      << result->running_terminated << " running terminated, "
                      << result->pending_deleted << " pending deleted, "
                      << result->completed_deleted << " completed deleted)";
            if (result->delete_failed_count > 0) {
                std::cout << ", " << result->delete_failed_count << " failed";
            }
            std::cout << "\n";
            if (!result->failed_task_ids.empty()) {
                std::cout << "Failed task IDs: ";
                for (size_t i = 0; i < result->failed_task_ids.size(); ++i) {
                    if (i > 0) {
                        std::cout << ", ";
                    }
                    std::cout << result->failed_task_ids[i];
                }
                std::cout << "\n";
            }
            return result->delete_failed_count > 0 ? 1 : 0;
        } else {
            std::cerr << "Error: Failed to delete all tasks\n";
            return 1;
        }
    }

    // Parse task IDs
    std::vector<uint64_t> task_ids;
    for (int i = 2; i < argc; ++i) {
        auto ids = TaskQueue::parseIdRange(argv[i]);
        task_ids.insert(task_ids.end(), ids.begin(), ids.end());
    }

    if (task_ids.empty()) {
        std::cerr << "Error: No valid task IDs specified\n";
        return 1;
    }

    auto results = client.deleteTasks(task_ids);

    int success_count = 0;
    int fail_count = 0;

    for (size_t i = 0; i < results.size(); ++i) {
        if (results[i]) {
            std::cout << "Task " << task_ids[i] << " deleted\n";
            success_count++;
        } else {
            std::cerr << "Failed to delete task " << task_ids[i] << "\n";
            fail_count++;
        }
    }

    if (task_ids.size() > 1) {
        std::cout << "\nDeleted " << success_count << " tasks";
        if (fail_count > 0) {
            std::cout << ", " << fail_count << " failed";
        }
        std::cout << "\n";
    }

    return fail_count > 0 ? 1 : 0;
}

// Info command - show detailed task information
int handleInfo(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Error: Missing task ID\n";
        std::cerr << "Usage: myqueue info <id>\n";
        return 1;
    }

    uint64_t task_id;
    try {
        task_id = std::stoull(argv[2]);
    } catch (...) {
        std::cerr << "Error: Invalid task ID: " << argv[2] << "\n";
        return 1;
    }

    Config config = Config::fromArgs(0, nullptr);
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    config.socket_path = cluster.centralSocketPath();
    IPCClient client(config.socket_path);

    if (!client.connect()) {
        std::cerr << "Error: Cannot connect to server. Is the server running?\n";
        return 1;
    }

    auto response = client.getTaskInfo(task_id);
    if (!response.has_value()) {
        std::cerr << "Error: Failed to get task info: " << client.lastError() << "\n";
        return 1;
    }

    const auto& info = *response;

    if (!info.found) {
        std::cerr << "Error: Task " << task_id << " not found\n";
        return 1;
    }

    // Helper to format list of ints
    auto formatIntList = [](const std::vector<int>& list) -> std::string {
        if (list.empty()) return "-";
        std::string result;
        for (size_t i = 0; i < list.size(); ++i) {
            if (i > 0) result += ",";
            result += std::to_string(list[i]);
        }
        return result;
    };

    // Helper to format duration
    auto formatDuration = [](int64_t seconds) -> std::string {
        if (seconds <= 0) return "-";
        int h = seconds / 3600;
        int m = (seconds % 3600) / 60;
        int s = seconds % 60;
        std::ostringstream oss;
        oss << std::setfill('0') << std::setw(2) << h << ":"
            << std::setfill('0') << std::setw(2) << m << ":"
            << std::setfill('0') << std::setw(2) << s;
        return oss.str();
    };

    // Determine status color
    std::string status_color;
    if (info.status == "running") {
        status_color = Color::green();
    } else if (info.status == "pending") {
        status_color = Color::yellow();
    } else if (info.status == "paused") {
        status_color = Color::magenta();
    } else if (info.status == "completed") {
        status_color = info.exit_code == 0 ? Color::cyan() : Color::red();
    } else {
        status_color = Color::gray();
    }

    std::cout << "=== Task " << info.id << " ===\n";
    std::cout << std::left << std::setw(20) << "Status:"
              << status_color << info.status << Color::reset() << "\n";
    std::cout << std::setw(20) << "Script:" << info.script << "\n";
    std::cout << std::setw(20) << "Workdir:" << info.workdir << "\n";
    std::cout << std::setw(20) << "Requested CPUs:" << info.ncpu << "\n";
    std::cout << std::setw(20) << "Requested GPUs:" << info.ngpu << "\n";

    if (!info.specific_cpus.empty()) {
        std::cout << std::setw(20) << "Specific CPUs:" << formatIntList(info.specific_cpus) << "\n";
    }
    if (!info.specific_gpus.empty()) {
        std::cout << std::setw(20) << "Specific GPUs:" << formatIntList(info.specific_gpus) << "\n";
    }

    std::cout << std::setw(20) << "Allocated CPUs:" << formatIntList(info.allocated_cpus) << "\n";
    std::cout << std::setw(20) << "Allocated GPUs:" << formatIntList(info.allocated_gpus) << "\n";

    if (!info.log_file.empty()) {
        std::cout << std::setw(20) << "Log file:" << info.log_file << "\n";
    }

    if (!info.preferred_node.empty()) {
        std::cout << std::setw(20) << "Preferred node:" << info.preferred_node << "\n";
    }
    if (!info.assigned_node.empty()) {
        std::cout << std::setw(20) << "Assigned node:" << info.assigned_node << "\n";
    }
    if (info.remote_task_id > 0) {
        std::cout << std::setw(20) << "Remote task ID:" << info.remote_task_id << "\n";
    }
    if (!info.last_error.empty()) {
        std::cout << std::setw(20) << "Last error:" << info.last_error << "\n";
    }
    if (!info.pause_reason.empty()) {
        std::cout << std::setw(20) << "Pause reason:" << info.pause_reason << "\n";
    }
    if (info.status == "paused") {
        std::cout << std::setw(20) << "Auto paused:"
                  << (info.auto_paused ? "yes" : "no") << "\n";
    }
    if (!info.paused_from_status.empty()) {
        std::cout << std::setw(20) << "Paused from:" << info.paused_from_status << "\n";
    }
    if (!info.pause_conflicting_gpus.empty()) {
        std::cout << std::setw(20) << "Conflict GPUs:"
                  << formatIntList(info.pause_conflicting_gpus) << "\n";
    }
    if (!info.pause_time.empty()) {
        std::cout << std::setw(20) << "Pause time:" << info.pause_time << "\n";
    }

    if (info.pid > 0) {
        std::cout << std::setw(20) << "PID:" << info.pid << "\n";
    }

    std::cout << std::setw(20) << "Submit time:" << info.submit_time << "\n";

    if (!info.start_time.empty()) {
        std::cout << std::setw(20) << "Start time:" << info.start_time << "\n";
    }

    if (!info.end_time.empty()) {
        std::cout << std::setw(20) << "End time:" << info.end_time << "\n";
    }

    if (info.duration_seconds > 0) {
        std::cout << std::setw(20) << "Duration:" << formatDuration(info.duration_seconds)
                  << " (" << info.duration_seconds << "s)\n";
    }

    if (info.status == "completed" || info.status == "failed") {
        std::cout << std::setw(20) << "Exit code:" << info.exit_code << "\n";
    }

    return 0;
}

// Log command - show task log
int handleLog(int argc, char* argv[]) {
    ParsedLogArguments parsed;
    std::string parse_error;
    if (!parseLogArguments(argc, argv, 2, parsed, parse_error)) {
        std::cerr << parse_error << "\n";
        return 1;
    }

    if (parsed.system_scope.empty() && !parsed.task_id.has_value()) {
        std::cerr << "Error: Missing task ID\n";
        std::cerr << "Usage: myqueue log <id> [-n <lines>]\n";
        std::cerr << "   or: myqueue log --system <central|worker|server> [--node <name>] [--tail <lines>]\n";
        return 1;
    }

    if (!parsed.system_scope.empty()) {
        if (parsed.system_scope == "central" && !parsed.node_name.empty()) {
            std::cerr << "Error: --node is only valid with --system worker/server\n";
            return 1;
        }
        if ((parsed.system_scope == "worker" || parsed.system_scope == "server") &&
            parsed.node_name.empty()) {
            std::cerr << "Error: --system worker/server requires --node <name>\n";
            return 1;
        }
    }

    Config config = Config::fromArgs(0, nullptr);
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    config.socket_path = cluster.centralSocketPath();
    IPCClient client(config.socket_path);

    if (!client.connect()) {
        std::cerr << "Error: Cannot connect to server. Is the server running?\n";
        return 1;
    }

    if (!parsed.system_scope.empty()) {
        SystemLogRequest req;
        req.scope = parsed.system_scope;
        req.node_name = parsed.node_name;
        req.tail_lines = parsed.tail_lines;
        req.include_archives = !parsed.active_only;

        auto response = client.getSystemLog(req);
        if (!response.has_value()) {
            std::cerr << "Error: Failed to get system log: " << client.lastError() << "\n";
            return 1;
        }

        const auto& log_resp = *response;
        if (!log_resp.found) {
            std::cerr << "Error: " << log_resp.error << "\n";
            return 1;
        }

        std::cerr << Color::gray()
                  << "=== System Log"
                  << (log_resp.source.empty() ? "" : " [" + log_resp.source + "]")
                  << ": " << log_resp.log_path
                  << (log_resp.archived ? " (+archives)" : "")
                  << " ==="
                  << Color::reset() << "\n";
        std::cout << log_resp.content;
        if (!log_resp.content.empty() && log_resp.content.back() != '\n') {
            std::cout << "\n";
        }
        return 0;
    }

    auto response = client.getTaskLog(*parsed.task_id, parsed.tail_lines);
    if (!response.has_value()) {
        std::cerr << "Error: Failed to get task log: " << client.lastError() << "\n";
        return 1;
    }

    const auto& log_resp = *response;
    if (!log_resp.found) {
        std::cerr << "Error: " << log_resp.error << "\n";
        return 1;
    }

    std::cerr << Color::gray() << "=== Log: " << log_resp.log_path << " ===" << Color::reset() << "\n";
    std::cout << log_resp.content;
    if (!log_resp.content.empty() && log_resp.content.back() != '\n') {
        std::cout << "\n";
    }

    return 0;
}

int handleConfigCommand(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Error: Missing config action\n";
        std::cerr << "Usage: myqueue config reset [--config <path>] [--force]\n";
        return 1;
    }

    const std::string action = argv[2];
    if (action != "reset") {
        std::cerr << "Error: Unknown config action: " << action << "\n";
        std::cerr << "Usage: myqueue config reset [--config <path>] [--force]\n";
        return 1;
    }

    const std::string config_path = getResolvedClusterConfigPath(argc, argv);
    const bool force = hasOption(argc, argv, "--force");

    struct stat st;
    const bool exists = stat(config_path.c_str(), &st) == 0;
    if (exists && !force) {
        std::cerr << "Error: Config already exists: " << config_path
                  << " (use --force to overwrite)\n";
        return 1;
    }

    ClusterConfig::defaultConfig().saveToFile(config_path);
    std::cout << "Reset cluster config to built-in default template: " << config_path << "\n";
    std::cout << "Default transport: control_plane=auto, status_sync=control_plane_push\n";
    return 0;
}

void printWorkerJson(const std::string& payload) {
    std::cout << "MYQUEUE_JSON_BEGIN\n" << payload << "\n";
}

int handleWorkerService(int argc, char* argv[]) {
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    Config config = buildWorkerConfig(argc, argv, cluster);

    IPCClient client(config.socket_path);
    if (client.connect()) {
        std::cerr << "Error: Worker service is already running\n";
        return 1;
    }

    Server server(config);
    server.run();
    return 0;
}

int handleWorkerStop(int argc, char* argv[]) {
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    const std::string cluster_config_path = getResolvedClusterConfigPath(argc, argv);
    auto requested_node = getOptionValue(argc, argv, "--node");
    bool force = hasOption(argc, argv, "--force");
    const ClusterNodeConfig* local_node = cluster.findNodeForLocalHost(getLocalHostname());

    if (requested_node.has_value()) {
        auto targets = resolveTargetNodes(cluster, *requested_node);
        if (targets.empty()) {
            std::cerr << "Error: Unknown node specification: " << *requested_node << "\n";
            return 1;
        }

        if (local_node != nullptr && targets.size() == 1 && isSameClusterNode(*targets.front(), *local_node)) {
            return stopLocalWorker(cluster, argc, argv);
        }

        return runRemoteWorkerCommand(cluster, cluster_config_path, targets, "worker-stop", false, false, force);
    }

    if (local_node == nullptr) {
        std::cerr << "Error: Current host is not a configured worker node. "
                  << "Use 'myqueue worker-stop --node <node|all>' from the management node.\n";
        return 1;
    }

    return stopLocalWorker(cluster, argc, argv);
}

int handleWorkerCtl(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Error: Missing workerctl action\n";
        return 1;
    }

    bool json_mode = hasOption(argc, argv, "--json");
    ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
    std::string action = argv[2];

    if (action == "status") {
        Config config = buildWorkerConfig(argc, argv, cluster);
        nlohmann::json resp = buildLocalServiceStatusJson(config, "worker", true);
        if (json_mode) {
            printWorkerJson(resp.dump());
        } else {
            std::cout << resp.dump(2) << "\n";
        }
        return 0;
    }

    IPCClient client(cluster.workerSocketPathForHost(getLocalHostname()));
    if (!client.connect()) {
        nlohmann::json resp;
        resp["success"] = false;
        resp["error"] = "Worker is not running";
        if (json_mode) {
            printWorkerJson(resp.dump());
        } else {
            std::cerr << resp["error"].get<std::string>() << "\n";
        }
        return 1;
    }

    if (action == "resources") {
        auto resp = client.getResourceStatus();
        if (!resp.has_value()) {
            nlohmann::json err;
            err["success"] = false;
            err["error"] = client.lastError();
            if (json_mode) {
                printWorkerJson(err.dump());
            } else {
                std::cerr << client.lastError() << "\n";
            }
            return 1;
        }
        if (json_mode) {
            printWorkerJson(resp->toJson());
        } else {
            std::cout << resp->toJson() << "\n";
        }
        return 0;
    }

    if (action == "submit") {
        auto payload_b64 = getOptionValue(argc, argv, "--payload-b64");
        if (!payload_b64.has_value()) {
            std::cerr << "Error: workerctl submit requires --payload-b64 <value>\n";
            return 1;
        }

        try {
            SubmitRequest req = SubmitRequest::fromJson(base64Decode(*payload_b64));
            validateSubmitRequestOrThrow(req);
            auto task_id = client.submit(req);
            if (!task_id.has_value()) {
                nlohmann::json err;
                err["success"] = false;
                err["error"] = client.lastError();
                if (json_mode) {
                    printWorkerJson(err.dump());
                } else {
                    std::cerr << client.lastError() << "\n";
                }
                return 1;
            }

            SubmitResponse resp;
            resp.task_id = *task_id;
            if (json_mode) {
                printWorkerJson(resp.toJson());
            } else {
                std::cout << *task_id << "\n";
            }
            return 0;
        } catch (const std::exception& e) {
            nlohmann::json err;
            err["success"] = false;
            err["error"] = e.what();
            if (json_mode) {
                printWorkerJson(err.dump());
            } else {
                std::cerr << e.what() << "\n";
            }
            return 1;
        }
    }

    if (action == "info") {
        if (argc < 4) {
            std::cerr << "Error: workerctl info requires <task_id>\n";
            return 1;
        }
        uint64_t task_id = std::stoull(argv[3]);
        auto resp = client.getTaskInfo(task_id);
        if (!resp.has_value()) {
            nlohmann::json err;
            err["success"] = false;
            err["error"] = client.lastError();
            if (json_mode) {
                printWorkerJson(err.dump());
            } else {
                std::cerr << client.lastError() << "\n";
            }
            return 1;
        }
        if (json_mode) {
            printWorkerJson(resp->toJson());
        } else {
            std::cout << resp->toJson() << "\n";
        }
        return 0;
    }

    if (action == "log") {
        ParsedLogArguments parsed;
        std::string parse_error;
        if (!parseLogArguments(argc, argv, 3, parsed, parse_error)) {
            std::cerr << parse_error << "\n";
            return 1;
        }

        if (!parsed.node_name.empty()) {
            std::cerr << "Error: workerctl log does not accept --node\n";
            return 1;
        }

        if (!parsed.system_scope.empty()) {
            if (parsed.system_scope == "central") {
                std::cerr << "Error: workerctl only serves worker/server system logs\n";
                return 1;
            }

            SystemLogRequest req;
            req.scope = "server";
            req.tail_lines = parsed.tail_lines;
            req.include_archives = !parsed.active_only;

            auto resp = client.getSystemLog(req);
            if (!resp.has_value()) {
                nlohmann::json err;
                err["success"] = false;
                err["error"] = client.lastError();
                if (json_mode) {
                    printWorkerJson(err.dump());
                } else {
                    std::cerr << client.lastError() << "\n";
                }
                return 1;
            }

            if (!resp->found) {
                if (json_mode) {
                    printWorkerJson(resp->toJson());
                } else {
                    std::cerr << (resp->error.empty() ? "System log not found" : resp->error)
                              << "\n";
                }
                return 1;
            }

            if (json_mode) {
                printWorkerJson(resp->toJson());
            } else {
                std::cout << resp->content;
                if (!resp->content.empty() && resp->content.back() != '\n') {
                    std::cout << "\n";
                }
            }
            return resp->found ? 0 : 1;
        }

        if (!parsed.task_id.has_value()) {
            std::cerr << "Error: workerctl log requires <task_id> or --system server\n";
            return 1;
        }

        auto resp = client.getTaskLog(*parsed.task_id, parsed.tail_lines);
        if (!resp.has_value()) {
            nlohmann::json err;
            err["success"] = false;
            err["error"] = client.lastError();
            if (json_mode) {
                printWorkerJson(err.dump());
            } else {
                std::cerr << client.lastError() << "\n";
            }
            return 1;
        }
        if (!resp->found) {
            if (json_mode) {
                printWorkerJson(resp->toJson());
            } else {
                std::cerr << (resp->error.empty() ? "Task log not found" : resp->error)
                          << "\n";
            }
            return 1;
        }
        if (json_mode) {
            printWorkerJson(resp->toJson());
        } else {
            std::cout << resp->content;
            if (!resp->content.empty() && resp->content.back() != '\n') {
                std::cout << "\n";
            }
        }
        return 0;
    }

    if (action == "delete") {
        if (argc < 4) {
            std::cerr << "Error: workerctl delete requires <task_id>\n";
            return 1;
        }

        std::vector<uint64_t> task_ids;
        task_ids.push_back(std::stoull(argv[3]));
        auto results = client.deleteTasks(task_ids);
        bool ok = !results.empty() && results[0];

        nlohmann::json resp;
        resp["success"] = ok;
        resp["task_id"] = task_ids[0];
        if (!ok) {
            resp["error"] = client.lastError().empty() ? "Delete failed" : client.lastError();
        }

        if (json_mode) {
            printWorkerJson(resp.dump());
        } else if (!ok) {
            std::cerr << resp["error"].get<std::string>() << "\n";
        }
        return ok ? 0 : 1;
    }

    if (action == "pause") {
        if (argc < 4) {
            std::cerr << "Error: workerctl pause requires <task_id>\n";
            return 1;
        }

        std::vector<uint64_t> task_ids = {std::stoull(argv[3])};
        auto results = client.pauseTasks(task_ids);
        bool ok = !results.empty() && results[0];

        if (!ok) {
            nlohmann::json err;
            err["success"] = false;
            err["error"] = client.lastError().empty() ? "Pause failed" : client.lastError();
            if (json_mode) {
                printWorkerJson(err.dump());
            } else {
                std::cerr << err["error"].get<std::string>() << "\n";
            }
            return 1;
        }

        auto info = client.getTaskInfo(task_ids[0]);
        if (!info.has_value()) {
            nlohmann::json err;
            err["success"] = false;
            err["error"] = client.lastError().empty() ? "Pause succeeded but info query failed" : client.lastError();
            if (json_mode) {
                printWorkerJson(err.dump());
            } else {
                std::cerr << err["error"].get<std::string>() << "\n";
            }
            return 1;
        }

        if (json_mode) {
            printWorkerJson(info->toJson());
        } else {
            std::cout << "paused\n";
        }
        return 0;
    }

    if (action == "resume") {
        if (argc < 4) {
            std::cerr << "Error: workerctl resume requires <task_id>\n";
            return 1;
        }

        std::vector<uint64_t> task_ids = {std::stoull(argv[3])};
        auto results = client.resumeTasks(task_ids);
        bool ok = !results.empty() && results[0];

        if (!ok) {
            nlohmann::json err;
            err["success"] = false;
            err["error"] = client.lastError().empty() ? "Resume failed" : client.lastError();
            if (json_mode) {
                printWorkerJson(err.dump());
            } else {
                std::cerr << err["error"].get<std::string>() << "\n";
            }
            return 1;
        }

        auto info = client.getTaskInfo(task_ids[0]);
        if (!info.has_value()) {
            nlohmann::json err;
            err["success"] = false;
            err["error"] = client.lastError().empty() ? "Resume succeeded but info query failed" : client.lastError();
            if (json_mode) {
                printWorkerJson(err.dump());
            } else {
                std::cerr << err["error"].get<std::string>() << "\n";
            }
            return 1;
        }

        if (json_mode) {
            printWorkerJson(info->toJson());
        } else {
            std::cout << "resumed\n";
        }
        return 0;
    }

    if (action == "shutdown") {
        bool ok = client.shutdown();
        nlohmann::json resp;
        resp["success"] = ok;
        if (!ok) {
            resp["error"] = client.lastError();
        }
        if (json_mode) {
            printWorkerJson(resp.dump());
        } else if (!ok) {
            std::cerr << client.lastError() << "\n";
        }
        return ok ? 0 : 1;
    }

    if (action == "ping") {
        auto resp = client.getResourceStatus();
        nlohmann::json pong;
        pong["success"] = resp.has_value();
        pong["hostname"] = getLocalHostname();
        if (!resp.has_value()) {
            pong["error"] = client.lastError();
        }
        if (json_mode) {
            printWorkerJson(pong.dump());
        } else {
            std::cout << (resp.has_value() ? "ok" : "failed") << "\n";
        }
        return resp.has_value() ? 0 : 1;
    }

    std::cerr << "Error: Unknown workerctl action: " << action << "\n";
    return 1;
}

int run(int argc, char* argv[]) {
    setenv("LC_ALL", "C", 1);
    setenv("LANG", "C", 1);

    if (argc < 2) {
        printUsage(argv[0]);
        return 1;
    }

    // Support frontend SSH pass-through routing for interactive commands
    bool use_ssh = false;
    std::vector<char*> new_argv;
    int new_argc = 0;
    for (int i = 0; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--ssh" || arg == "-ssh") {
            use_ssh = true;
        } else {
            new_argv.push_back(argv[i]);
            new_argc++;
        }
    }
    new_argv.push_back(nullptr);

    std::string command = new_argc > 1 ? new_argv[1] : "";

    if (use_ssh && 
        (command == "sb" || command == "del" || command == "pause" || 
         command == "resume" || command == "info" || command == "log" || 
         command == "status" || command == "res" || command == "sq")) {
        
        ClusterConfig cluster = loadClusterConfigForCli(argc, argv);
        
        std::string target_host = "mgt03";
        std::string cpath = cluster.centralSocketPath();
        if (cpath.rfind("tcp://", 0) == 0) {
            std::string hp = cpath.substr(6);
            auto colon = hp.find(':');
            if (colon != std::string::npos) {
                target_host = hp.substr(0, colon);
            }
        }

        std::string ssh_cmd = "ssh -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null ";
        ssh_cmd += shellQuote(target_host) + " ";
        ssh_cmd += shellQuote(getPreferredRemoteExecutablePath()); // path to myqueue
        for (int i = 1; i < new_argc; ++i) {
            ssh_cmd += " " + shellQuote(new_argv[i]);
        }
        
        int rc = system(ssh_cmd.c_str());
        if (rc == -1) return 1;
        return WIFEXITED(rc) ? WEXITSTATUS(rc) : 1;
    }

    // Update argc/argv to skip --ssh if it was processed locally
    argc = new_argc;
    argv = new_argv.data();

    if (command == "server") {
        return handleServer(argc, argv);
    } else if (command == "worker") {
        return handleWorker(argc, argv);
    } else if (command == "worker-service") {
        return handleWorkerService(argc, argv);
    } else if (command == "worker-stop") {
        return handleWorkerStop(argc, argv);
    } else if (command == "workerctl") {
        return handleWorkerCtl(argc, argv);
    } else if (command == "status") {
        return handleStatus(argc, argv);
    } else if (command == "config") {
        return handleConfigCommand(argc, argv);
    } else if (command == "restart") {
        return handleRestart(argc, argv);
    } else if (command == "stop") {
        return handleStop(argc, argv);
    } else if (command == "init") {
        return handleInit(argc, argv);
    } else if (command == "res") {
        return handleResource(argc, argv);
    } else if (command == "sb") {
        return handleSubmit(argc, argv);
    } else if (command == "sq") {
        return handleQueue(argc, argv);
    } else if (command == "pause") {
        return handlePause(argc, argv);
    } else if (command == "resume") {
        return handleResume(argc, argv);
    } else if (command == "del") {
        return handleDelete(argc, argv);
    } else if (command == "info") {
        return handleInfo(argc, argv);
    } else if (command == "log") {
        return handleLog(argc, argv);
    } else if (command == "-h" || command == "--help") {
        printUsage(argv[0]);
        return 0;
    } else if (command == "-v" || command == "--version") {
        printVersion();
        return 0;
    } else {
        std::cerr << "Unknown command: " << command << "\n";
        printUsage(argv[0]);
        return 1;
    }
}

} // namespace myqueue

int main(int argc, char* argv[]) {
    try {
        return myqueue::run(argc, argv);
    } catch (const myqueue::MyQueueException& e) {
        std::cerr << "Error: " << e.message() << "\n";
        return 1;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
