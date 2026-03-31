/**
 * @file config.cpp
 * @brief Implementation of Config class
 *
 * Handles command-line argument parsing, JSON serialization,
 * and automatic path detection based on system environment.
 */

#include "myqueue/config.h"
#include "myqueue/errors.h"
#include "json.hpp"

#include <cstdlib>
#include <fstream>
#include <pwd.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace myqueue {

namespace {

std::string normalizeGpuBusyMethod(const std::string& method) {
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

} // namespace

/**
 * @brief Expand ~ to home directory in path
 * @param path Path that may contain ~
 * @return Expanded path
 */
static std::string expandPath(const std::string& path) {
    if (path.empty()) {
        return path;
    }
    if (path[0] == '~') {
        const char* home = std::getenv("HOME");
        if (home != nullptr && home[0] != '\0') {
            return std::string(home) + path.substr(1);
        }
        // Fall back to getpwuid
        struct passwd* pw = getpwuid(getuid());
        if (pw != nullptr && pw->pw_dir != nullptr) {
            return std::string(pw->pw_dir) + path.substr(1);
        }
    }
    return path;
}

std::string Config::getHostname() {
    char hostname[256];
    if (gethostname(hostname, sizeof(hostname)) == 0) {
        return std::string(hostname);
    }
    return "localhost";
}

std::string Config::getUsername() {
    // Try environment variable first
    const char* user = std::getenv("USER");
    if (user != nullptr && user[0] != '\0') {
        return std::string(user);
    }

    // Fall back to getpwuid
    struct passwd* pw = getpwuid(getuid());
    if (pw != nullptr && pw->pw_name != nullptr) {
        return std::string(pw->pw_name);
    }

    return "unknown";
}

std::string Config::getHomeDir() {
    // Try environment variable first
    const char* home = std::getenv("HOME");
    if (home != nullptr && home[0] != '\0') {
        return std::string(home);
    }

    // Fall back to getpwuid
    struct passwd* pw = getpwuid(getuid());
    if (pw != nullptr && pw->pw_dir != nullptr) {
        return std::string(pw->pw_dir);
    }

    return "/tmp";
}

void Config::initDefaultPaths() {
    std::string hostname = getHostname();
    std::string username = getUsername();
    std::string home = getHomeDir();

    // Socket path: ~/.myqueue/run/myqueue_<username>.sock
    socket_path = home + "/.myqueue/run/myqueue_" + username + ".sock";

    // Data directory: ~/.myqueue/<hostname>/
    data_dir = home + "/.myqueue/" + hostname;
}

Config Config::fromArgs(int argc, char* argv[]) {
    Config config;

    // Initialize default paths first
    config.initDefaultPaths();

    // Helper function to parse comma-separated integers
    auto parseIntList = [](const std::string& str) -> std::vector<int> {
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
    };

    // Parse command-line arguments
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];

        if (arg == "--log" && i + 1 < argc) {
            config.enable_logging = true;
            config.log_dir = expandPath(argv[++i]);
        } else if (arg == "--gpumemory" && i + 1 < argc) {
            try {
                config.gpu_memory_threshold_mb = std::stoul(argv[++i]);
            } catch (const std::exception&) {
                // Keep default value on parse error
            }
        } else if (arg == "--gpubusymethod" && i + 1 < argc) {
            const std::string normalized = normalizeGpuBusyMethod(argv[++i]);
            if (!normalized.empty()) {
                config.gpu_busy_method = normalized;
            }
        } else if (arg == "--gputasks" && i + 1 < argc) {
            try {
                config.gpu_process_threshold = std::stoi(argv[++i]);
                if (config.gpu_process_threshold < 1) {
                    config.gpu_process_threshold = 1;
                }
            } catch (const std::exception&) {
                // Keep default value on parse error
            }
        } else if (arg == "--cpuusage" && i + 1 < argc) {
            try {
                config.cpu_util_threshold = std::stod(argv[++i]);
            } catch (const std::exception&) {
                // Keep default value on parse error
            }
        } else if (arg == "--joblog") {
            config.enable_job_log = true;
        } else if (arg == "--excpus" && i + 1 < argc) {
            config.excluded_cpus = parseIntList(argv[++i]);
        } else if (arg == "--exgpus" && i + 1 < argc) {
            config.excluded_gpus = parseIntList(argv[++i]);
        }
        // Other arguments are ignored (handled by CLI)
    }

    return config;
}

std::string Config::toJson() const {
    nlohmann::json j;

    // Resource thresholds
    j["gpu_memory_threshold_mb"] = gpu_memory_threshold_mb;
    j["gpu_busy_method"] = gpu_busy_method;
    j["gpu_process_threshold"] = gpu_process_threshold;
    j["auto_pause_on_foreign_process"] = auto_pause_on_foreign_process;
    j["auto_resume_policy"] = auto_resume_policy;
    j["auto_resume_check_interval_ms"] = auto_resume_check_interval_ms;
    j["foreign_process_confirm_samples"] = foreign_process_confirm_samples;
    j["foreign_process_confirm_interval_ms"] = foreign_process_confirm_interval_ms;
    j["ignored_gpu_users"] = nlohmann::json::array();
    for (const auto& u : ignored_gpu_users) {
        j["ignored_gpu_users"].push_back(u);
    }
    j["gpu_check_duration_ms"] = gpu_check_duration_ms;
    j["gpu_check_interval_ms"] = gpu_check_interval_ms;
    j["cpu_util_threshold"] = cpu_util_threshold;
    j["cpu_check_duration_ms"] = cpu_check_duration_ms;
    j["cpu_busy_method"] = cpu_busy_method;
    j["cpu_check_interval_ms"] = cpu_check_interval_ms;

    // Scheduling parameters
    j["scheduling_interval_ms"] = scheduling_interval_ms;
    j["process_check_interval_ms"] = process_check_interval_ms;

    // System topology
    j["total_cpus"] = total_cpus;
    j["total_gpus"] = total_gpus;

    // Paths
    j["socket_path"] = socket_path;
    j["data_dir"] = data_dir;
    j["log_dir"] = log_dir;
    j["status_snapshot_file"] = status_snapshot_file;
    j["status_snapshot_write_interval_ms"] = status_snapshot_write_interval_ms;

    // Logging
    j["enable_logging"] = enable_logging;
    j["enable_job_log"] = enable_job_log;

    // Log management
    nlohmann::json log_mgmt;
    log_mgmt["enabled"] = log_management.enabled;
    log_mgmt["rotate_on_start"] = log_management.rotate_on_start;
    log_mgmt["check_interval_sec"] = log_management.check_interval_sec;
    log_mgmt["max_active_size_mb"] = log_management.max_active_size_mb;
    log_mgmt["rotate_daily"] = log_management.rotate_daily;
    log_mgmt["compress_archives"] = log_management.compress_archives;
    log_mgmt["retention_days"] = log_management.retention_days;
    log_mgmt["max_archives"] = log_management.max_archives;
    log_mgmt["max_total_size_mb"] = log_management.max_total_size_mb;
    log_mgmt["archive_dir_name"] = log_management.archive_dir_name;
    log_mgmt["keep_failed_compression_file"] = log_management.keep_failed_compression_file;
    j["log_management"] = log_mgmt;

    // Resource exclusion
    j["excluded_cpus"] = excluded_cpus;
    j["excluded_gpus"] = excluded_gpus;
    j["schedulable_cpu_ids"] = schedulable_cpu_ids;
    j["gpu_cpu_affinity_map"] = gpu_cpu_affinity_map;
    j["cluster_node_name"] = cluster_node_name;
    j["remote_control_enabled"] = remote_control_enabled;
    j["remote_control_topology"] = remote_control_topology;
    j["remote_control_listen_host"] = remote_control_listen_host;
    j["remote_control_port"] = remote_control_port;
    j["remote_control_connect_host"] = remote_control_connect_host;
    j["remote_control_connect_port"] = remote_control_connect_port;
    j["remote_control_auth_token"] = remote_control_auth_token;
    j["remote_control_request_timeout_ms"] = remote_control_request_timeout_ms;
    j["remote_control_connect_timeout_ms"] = remote_control_connect_timeout_ms;
    j["remote_control_heartbeat_interval_ms"] = remote_control_heartbeat_interval_ms;
    j["remote_control_reconnect_initial_ms"] = remote_control_reconnect_initial_ms;
    j["remote_control_reconnect_max_ms"] = remote_control_reconnect_max_ms;

    return j.dump(2);  // Pretty print with 2-space indent
}

Config Config::fromJson(const std::string& json) {
    try {
        nlohmann::json j = nlohmann::json::parse(json);

        Config config;

        // Resource thresholds
        if (j.contains("gpu_memory_threshold_mb")) {
            config.gpu_memory_threshold_mb = j["gpu_memory_threshold_mb"].get<size_t>();
        }
        if (j.contains("gpu_busy_method")) {
            const std::string normalized =
                normalizeGpuBusyMethod(j["gpu_busy_method"].get<std::string>());
            if (!normalized.empty()) {
                config.gpu_busy_method = normalized;
            }
        }
        if (j.contains("gpu_process_threshold")) {
            config.gpu_process_threshold = j["gpu_process_threshold"].get<int>();
            if (config.gpu_process_threshold < 1) {
                config.gpu_process_threshold = 1;
            }
        }
        if (j.contains("auto_pause_on_foreign_process")) {
            config.auto_pause_on_foreign_process =
                j["auto_pause_on_foreign_process"].get<bool>();
        }
        if (j.contains("auto_resume_policy")) {
            const std::string policy = j["auto_resume_policy"].get<std::string>();
            config.auto_resume_policy = (policy == "automatic") ? "automatic" : "manual";
        }
        if (j.contains("auto_resume_check_interval_ms")) {
            config.auto_resume_check_interval_ms =
                j["auto_resume_check_interval_ms"].get<int>();
        }
        if (j.contains("foreign_process_confirm_samples")) {
            config.foreign_process_confirm_samples =
                j["foreign_process_confirm_samples"].get<int>();
            if (config.foreign_process_confirm_samples < 1) {
                config.foreign_process_confirm_samples = 1;
            }
        }
        if (j.contains("foreign_process_confirm_interval_ms")) {
            config.foreign_process_confirm_interval_ms =
                j["foreign_process_confirm_interval_ms"].get<int>();
        }
        if (j.contains("ignored_gpu_users") && j["ignored_gpu_users"].is_array()) {
            config.ignored_gpu_users.clear();
            for (const auto& u : j["ignored_gpu_users"]) {
                config.ignored_gpu_users.insert(u.get<std::string>());
            }
        }
        if (j.contains("gpu_check_duration_ms")) {
            config.gpu_check_duration_ms = j["gpu_check_duration_ms"].get<int>();
        }
        if (j.contains("gpu_check_interval_ms")) {
            config.gpu_check_interval_ms = j["gpu_check_interval_ms"].get<int>();
        }
        if (j.contains("cpu_util_threshold")) {
            config.cpu_util_threshold = j["cpu_util_threshold"].get<double>();
        }
        if (j.contains("cpu_check_duration_ms")) {
            config.cpu_check_duration_ms = j["cpu_check_duration_ms"].get<int>();
        }
        if (j.contains("cpu_busy_method")) {
            config.cpu_busy_method = j["cpu_busy_method"].get<std::string>();
        }
        if (j.contains("cpu_check_interval_ms")) {
            config.cpu_check_interval_ms = j["cpu_check_interval_ms"].get<int>();
        }

        // Scheduling parameters
        if (j.contains("scheduling_interval_ms")) {
            config.scheduling_interval_ms = j["scheduling_interval_ms"].get<int>();
        }
        if (j.contains("process_check_interval_ms")) {
            config.process_check_interval_ms = j["process_check_interval_ms"].get<int>();
        }

        // System topology
        if (j.contains("total_cpus")) {
            config.total_cpus = j["total_cpus"].get<int>();
        }
        if (j.contains("total_gpus")) {
            config.total_gpus = j["total_gpus"].get<int>();
        }

        // Paths
        if (j.contains("socket_path")) {
            config.socket_path = j["socket_path"].get<std::string>();
        }
        if (j.contains("data_dir")) {
            config.data_dir = j["data_dir"].get<std::string>();
        }
        if (j.contains("log_dir")) {
            config.log_dir = j["log_dir"].get<std::string>();
        }
        if (j.contains("status_snapshot_file")) {
            config.status_snapshot_file = j["status_snapshot_file"].get<std::string>();
        }
        if (j.contains("status_snapshot_write_interval_ms")) {
            config.status_snapshot_write_interval_ms = j["status_snapshot_write_interval_ms"].get<int>();
        }

        // Logging
        if (j.contains("enable_logging")) {
            config.enable_logging = j["enable_logging"].get<bool>();
        }
        if (j.contains("enable_job_log")) {
            config.enable_job_log = j["enable_job_log"].get<bool>();
        }

        // Log management
        if (j.contains("log_management")) {
            const auto& log_mgmt = j["log_management"];
            if (log_mgmt.contains("enabled")) {
                config.log_management.enabled = log_mgmt["enabled"].get<bool>();
            }
            if (log_mgmt.contains("rotate_on_start")) {
                config.log_management.rotate_on_start = log_mgmt["rotate_on_start"].get<bool>();
            }
            if (log_mgmt.contains("check_interval_sec")) {
                config.log_management.check_interval_sec = log_mgmt["check_interval_sec"].get<int>();
            }
            if (log_mgmt.contains("max_active_size_mb")) {
                config.log_management.max_active_size_mb = log_mgmt["max_active_size_mb"].get<int>();
            }
            if (log_mgmt.contains("rotate_daily")) {
                config.log_management.rotate_daily = log_mgmt["rotate_daily"].get<bool>();
            }
            if (log_mgmt.contains("compress_archives")) {
                config.log_management.compress_archives = log_mgmt["compress_archives"].get<bool>();
            }
            if (log_mgmt.contains("retention_days")) {
                config.log_management.retention_days = log_mgmt["retention_days"].get<int>();
            }
            if (log_mgmt.contains("max_archives")) {
                config.log_management.max_archives = log_mgmt["max_archives"].get<int>();
            }
            if (log_mgmt.contains("max_total_size_mb")) {
                config.log_management.max_total_size_mb = log_mgmt["max_total_size_mb"].get<int>();
            }
            if (log_mgmt.contains("archive_dir_name")) {
                config.log_management.archive_dir_name = log_mgmt["archive_dir_name"].get<std::string>();
            }
            if (log_mgmt.contains("keep_failed_compression_file")) {
                config.log_management.keep_failed_compression_file = log_mgmt["keep_failed_compression_file"].get<bool>();
            }
        }

        // Resource exclusion
        if (j.contains("excluded_cpus")) {
            config.excluded_cpus = j["excluded_cpus"].get<std::vector<int>>();
        }
        if (j.contains("excluded_gpus")) {
            config.excluded_gpus = j["excluded_gpus"].get<std::vector<int>>();
        }
        if (j.contains("schedulable_cpu_ids")) {
            config.schedulable_cpu_ids = j["schedulable_cpu_ids"].get<std::vector<int>>();
        }
        if (j.contains("gpu_cpu_affinity_map")) {
            config.gpu_cpu_affinity_map = j["gpu_cpu_affinity_map"].get<std::vector<std::vector<int>>>();
        }
        if (j.contains("cluster_node_name")) {
            config.cluster_node_name = j["cluster_node_name"].get<std::string>();
        }
        if (j.contains("remote_control_enabled")) {
            config.remote_control_enabled = j["remote_control_enabled"].get<bool>();
        }
        if (j.contains("remote_control_topology")) {
            config.remote_control_topology = j["remote_control_topology"].get<std::string>();
        }
        if (j.contains("remote_control_listen_host")) {
            config.remote_control_listen_host = j["remote_control_listen_host"].get<std::string>();
        }
        if (j.contains("remote_control_port")) {
            config.remote_control_port = j["remote_control_port"].get<int>();
        }
        if (j.contains("remote_control_connect_host")) {
            config.remote_control_connect_host = j["remote_control_connect_host"].get<std::string>();
        }
        if (j.contains("remote_control_connect_port")) {
            config.remote_control_connect_port = j["remote_control_connect_port"].get<int>();
        }
        if (j.contains("remote_control_auth_token")) {
            config.remote_control_auth_token = j["remote_control_auth_token"].get<std::string>();
        }
        if (j.contains("remote_control_request_timeout_ms")) {
            config.remote_control_request_timeout_ms = j["remote_control_request_timeout_ms"].get<int>();
        }
        if (j.contains("remote_control_connect_timeout_ms")) {
            config.remote_control_connect_timeout_ms = j["remote_control_connect_timeout_ms"].get<int>();
        }
        if (j.contains("remote_control_heartbeat_interval_ms")) {
            config.remote_control_heartbeat_interval_ms = j["remote_control_heartbeat_interval_ms"].get<int>();
        }
        if (j.contains("remote_control_reconnect_initial_ms")) {
            config.remote_control_reconnect_initial_ms = j["remote_control_reconnect_initial_ms"].get<int>();
        }
        if (j.contains("remote_control_reconnect_max_ms")) {
            config.remote_control_reconnect_max_ms = j["remote_control_reconnect_max_ms"].get<int>();
        }

        return config;

    } catch (const nlohmann::json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                               std::string("Config JSON parse error: ") + e.what());
    }
}

namespace {

/**
 * @brief Create directory recursively (like mkdir -p)
 * @param path Directory path to create
 * @return true if directory exists or was created successfully
 */
bool createDirectoryRecursive(const std::string& path) {
    size_t pos = 0;
    std::string current_path;

    while ((pos = path.find('/', pos + 1)) != std::string::npos) {
        current_path = path.substr(0, pos);
        if (!current_path.empty()) {
            struct stat st;
            if (stat(current_path.c_str(), &st) != 0) {
                if (mkdir(current_path.c_str(), 0755) != 0 && errno != EEXIST) {
                    return false;
                }
            }
        }
    }

    // Create the final directory
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        if (mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) {
            return false;
        }
    }

    return true;
}

} // anonymous namespace

void Config::save() const {
    if (data_dir.empty()) {
        throw MyQueueException(ErrorCode::FILE_WRITE_ERROR, "Data directory not set");
    }

    // Create data directory if it doesn't exist
    if (!createDirectoryRecursive(data_dir)) {
        throw MyQueueException(ErrorCode::FILE_WRITE_ERROR,
                               "Failed to create data directory: " + data_dir);
    }

    std::string config_path = data_dir + "/config.json";
    std::ofstream file(config_path);

    if (!file.is_open()) {
        throw MyQueueException(ErrorCode::FILE_WRITE_ERROR,
                               "Failed to open config file for writing: " + config_path);
    }

    file << toJson();

    if (file.fail()) {
        throw MyQueueException(ErrorCode::FILE_WRITE_ERROR,
                               "Failed to write config file: " + config_path);
    }
}

Config Config::load(const std::string& data_dir) {
    std::string config_path = data_dir + "/config.json";
    std::ifstream file(config_path);

    if (!file.is_open()) {
        // File doesn't exist, return default config with paths set
        Config config;
        config.data_dir = data_dir;
        config.initDefaultPaths();
        config.data_dir = data_dir;  // Override with provided data_dir
        return config;
    }

    std::string content((std::istreambuf_iterator<char>(file)),
                        std::istreambuf_iterator<char>());

    if (file.fail() && !file.eof()) {
        throw MyQueueException(ErrorCode::FILE_READ_ERROR,
                               "Failed to read config file: " + config_path);
    }

    return fromJson(content);
}

bool Config::operator==(const Config& other) const {
    return gpu_memory_threshold_mb == other.gpu_memory_threshold_mb &&
           gpu_busy_method == other.gpu_busy_method &&
           gpu_process_threshold == other.gpu_process_threshold &&
           auto_pause_on_foreign_process == other.auto_pause_on_foreign_process &&
           auto_resume_policy == other.auto_resume_policy &&
           auto_resume_check_interval_ms == other.auto_resume_check_interval_ms &&
           foreign_process_confirm_samples == other.foreign_process_confirm_samples &&
           foreign_process_confirm_interval_ms == other.foreign_process_confirm_interval_ms &&
           gpu_check_duration_ms == other.gpu_check_duration_ms &&
           gpu_check_interval_ms == other.gpu_check_interval_ms &&
           cpu_util_threshold == other.cpu_util_threshold &&
           cpu_check_duration_ms == other.cpu_check_duration_ms &&
           cpu_busy_method == other.cpu_busy_method &&
           cpu_check_interval_ms == other.cpu_check_interval_ms &&
           scheduling_interval_ms == other.scheduling_interval_ms &&
           process_check_interval_ms == other.process_check_interval_ms &&
           total_cpus == other.total_cpus &&
           total_gpus == other.total_gpus &&
           socket_path == other.socket_path &&
           data_dir == other.data_dir &&
           log_dir == other.log_dir &&
           status_snapshot_file == other.status_snapshot_file &&
           status_snapshot_write_interval_ms == other.status_snapshot_write_interval_ms &&
           enable_logging == other.enable_logging &&
           enable_job_log == other.enable_job_log &&
           excluded_cpus == other.excluded_cpus &&
           excluded_gpus == other.excluded_gpus &&
           schedulable_cpu_ids == other.schedulable_cpu_ids &&
           gpu_cpu_affinity_map == other.gpu_cpu_affinity_map &&
           cluster_node_name == other.cluster_node_name &&
           remote_control_enabled == other.remote_control_enabled &&
           remote_control_topology == other.remote_control_topology &&
           remote_control_listen_host == other.remote_control_listen_host &&
           remote_control_port == other.remote_control_port &&
           remote_control_connect_host == other.remote_control_connect_host &&
           remote_control_connect_port == other.remote_control_connect_port &&
           remote_control_auth_token == other.remote_control_auth_token &&
           remote_control_request_timeout_ms == other.remote_control_request_timeout_ms &&
           remote_control_connect_timeout_ms == other.remote_control_connect_timeout_ms &&
           remote_control_heartbeat_interval_ms == other.remote_control_heartbeat_interval_ms &&
           remote_control_reconnect_initial_ms == other.remote_control_reconnect_initial_ms &&
           remote_control_reconnect_max_ms == other.remote_control_reconnect_max_ms &&
           ignored_gpu_users == other.ignored_gpu_users;
}

} // namespace myqueue
