/**
 * @file cluster_config.cpp
 * @brief Cluster-mode configuration loader
 */

#include "myqueue/cluster_config.h"
#include "myqueue/errors.h"
#include "json.hpp"

#include <algorithm>
#include <cstdlib>
#include <cerrno>
#include <fstream>
#include <pwd.h>
#include <set>
#include <sstream>
#include <stdexcept>
#include <chrono>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace myqueue {

namespace {

std::string getHomeDir() {
    const char* home = std::getenv("HOME");
    if (home != nullptr && home[0] != '\0') {
        return std::string(home);
    }

    struct passwd* pw = getpwuid(getuid());
    if (pw != nullptr && pw->pw_dir != nullptr) {
        return std::string(pw->pw_dir);
    }

    return "/tmp";
}

std::string expandPathImpl(const std::string& path) {
    if (path.empty()) {
        return path;
    }
    if (path[0] == '~') {
        return getHomeDir() + path.substr(1);
    }
    return path;
}

std::string collapseHomePathImpl(const std::string& path) {
    if (path.empty() || path[0] == '~') {
        return path;
    }

    const std::string home_dir = getHomeDir();
    if (path == home_dir) {
        return "~";
    }
    if (path.size() > home_dir.size() &&
        path.compare(0, home_dir.size(), home_dir) == 0 &&
        path[home_dir.size()] == '/') {
        return "~" + path.substr(home_dir.size());
    }

    return path;
}

bool createDirectoryRecursive(const std::string& path) {
    if (path.empty()) {
        return false;
    }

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

    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        if (mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) {
            return false;
        }
    }

    return true;
}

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

std::string normalizeStatusSyncMode(const std::string& mode) {
    if (mode == "ssh_polling" ||
        mode == "shared_file" ||
        mode == "control_plane_push") {
        return mode;
    }
    if (mode == "ssh_on_demand") {
        return "ssh_polling";
    }
    return "";
}

std::string normalizeControlPlaneMode(const std::string& mode) {
    if (mode == "ssh" || mode == "persistent_tcp" || mode == "auto") {
        return mode;
    }
    if (mode == "grpc" || mode == "http" || mode == "http_longpoll") {
        return "persistent_tcp";
    }
    return "";
}

std::string normalizeControlPlaneTopology(const std::string& topology) {
    if (topology == "central_to_worker" || topology == "worker_to_central") {
        return topology;
    }
    return "";
}

void applyLogManagementJson(const nlohmann::json& j, ClusterLogManagementConfig& config) {
    config.enabled = j.value("enabled", config.enabled);
    config.rotate_on_start = j.value("rotate_on_start", config.rotate_on_start);
    config.check_interval_sec = j.value("check_interval_sec", config.check_interval_sec);
    config.max_active_size_mb = j.value("max_active_size_mb", config.max_active_size_mb);
    config.rotate_daily = j.value("rotate_daily", config.rotate_daily);
    config.compress_archives = j.value("compress_archives", config.compress_archives);
    config.retention_days = j.value("retention_days", config.retention_days);
    config.max_archives = j.value("max_archives", config.max_archives);
    config.max_total_size_mb = j.value("max_total_size_mb", config.max_total_size_mb);
    config.archive_dir_name = j.value("archive_dir_name", config.archive_dir_name);
    config.keep_failed_compression_file =
        j.value("keep_failed_compression_file", config.keep_failed_compression_file);
}

nlohmann::json logManagementToJson(const ClusterLogManagementConfig& config) {
    return {
        {"enabled", config.enabled},
        {"rotate_on_start", config.rotate_on_start},
        {"check_interval_sec", config.check_interval_sec},
        {"max_active_size_mb", config.max_active_size_mb},
        {"rotate_daily", config.rotate_daily},
        {"compress_archives", config.compress_archives},
        {"retention_days", config.retention_days},
        {"max_archives", config.max_archives},
        {"max_total_size_mb", config.max_total_size_mb},
        {"archive_dir_name", config.archive_dir_name},
        {"keep_failed_compression_file", config.keep_failed_compression_file}
    };
}

} // namespace

std::vector<int> parseCpuAffinitySpec(const std::string& spec) {
    std::set<int> cpu_ids;
    std::stringstream ss(spec);
    std::string token;

    while (std::getline(ss, token, ',')) {
        if (token.empty()) {
            continue;
        }

        const std::size_t dash_pos = token.find('-');
        if (dash_pos != std::string::npos) {
            try {
                int start = std::stoi(token.substr(0, dash_pos));
                int end = std::stoi(token.substr(dash_pos + 1));
                if (start > end) {
                    std::swap(start, end);
                }
                for (int cpu = start; cpu <= end; ++cpu) {
                    cpu_ids.insert(cpu);
                }
            } catch (...) {
            }
            continue;
        }

        try {
            cpu_ids.insert(std::stoi(token));
        } catch (...) {
        }
    }

    return std::vector<int>(cpu_ids.begin(), cpu_ids.end());
}

std::vector<int> buildSchedulableCpuIds(const ClusterNodeConfig& node) {
    std::vector<std::vector<int>> affinity_group_cpus;
    std::set<int> all_cpu_ids;

    for (const auto& group : node.affinity_groups) {
        auto group_cpus = parseCpuAffinitySpec(group.cpu_affinity);
        if (!group_cpus.empty()) {
            affinity_group_cpus.push_back(group_cpus);
            all_cpu_ids.insert(group_cpus.begin(), group_cpus.end());
        }
    }

    if (all_cpu_ids.empty() && node.total_cpus > 0) {
        for (int cpu = 0; cpu < node.total_cpus; ++cpu) {
            all_cpu_ids.insert(cpu);
        }
    }

    std::vector<int> schedulable(all_cpu_ids.begin(), all_cpu_ids.end());
    if (node.schedulable_cpus <= 0 ||
        node.schedulable_cpus >= static_cast<int>(schedulable.size())) {
        return schedulable;
    }

    if (affinity_group_cpus.empty()) {
        schedulable.resize(static_cast<size_t>(node.schedulable_cpus));
        return schedulable;
    }

    std::vector<size_t> group_indices(affinity_group_cpus.size(), 0);
    std::set<int> selected;
    const size_t budget = static_cast<size_t>(node.schedulable_cpus);

    while (selected.size() < budget) {
        bool progressed = false;

        for (size_t group_id = 0; group_id < affinity_group_cpus.size(); ++group_id) {
            auto& next_index = group_indices[group_id];
            const auto& group_cpus = affinity_group_cpus[group_id];

            while (next_index < group_cpus.size() &&
                   selected.count(group_cpus[next_index]) > 0) {
                ++next_index;
            }

            if (next_index >= group_cpus.size()) {
                continue;
            }

            selected.insert(group_cpus[next_index]);
            ++next_index;
            progressed = true;

            if (selected.size() >= budget) {
                break;
            }
        }

        if (!progressed) {
            break;
        }
    }

    if (selected.empty()) {
        schedulable.resize(static_cast<size_t>(node.schedulable_cpus));
        return schedulable;
    }

    return std::vector<int>(selected.begin(), selected.end());
}

std::vector<std::vector<int>> buildGpuCpuAffinityMap(const ClusterNodeConfig& node,
                                                     const std::vector<int>& schedulable_cpu_ids,
                                                     int total_gpus) {
    std::vector<std::vector<int>> affinity_map(static_cast<size_t>(total_gpus));
    std::set<int> schedulable_set(schedulable_cpu_ids.begin(), schedulable_cpu_ids.end());

    for (const auto& group : node.affinity_groups) {
        auto group_cpus = parseCpuAffinitySpec(group.cpu_affinity);
        std::vector<int> filtered_cpus;
        filtered_cpus.reserve(group_cpus.size());
        for (int cpu_id : group_cpus) {
            if (!schedulable_set.empty() && schedulable_set.count(cpu_id) == 0) {
                continue;
            }
            filtered_cpus.push_back(cpu_id);
        }

        for (int gpu_id : group.gpu_indices) {
            if (gpu_id < 0 || gpu_id >= total_gpus) {
                continue;
            }
            affinity_map[static_cast<size_t>(gpu_id)] = filtered_cpus;
        }
    }

    for (auto& cpu_list : affinity_map) {
        if (cpu_list.empty()) {
            cpu_list = schedulable_cpu_ids;
        }
    }

    return affinity_map;
}

std::string ClusterConfig::defaultConfigPath() {
    return expandPathImpl("~/.myqueue/config.json");
}

ClusterConfig ClusterConfig::defaultConfig() {
    ClusterConfig config;
    config.cluster_name = "jhinno-gpu";

    config.central_socket_path = "tcp://mgt03:46321";
    config.central_data_dir = "~/.myqueue/central";
    config.central_log_dir = "~/.myqueue/logs/central";

    config.worker_socket_path = "~/.myqueue/run/{host}/worker.sock";
    config.worker_data_dir_base = "~/.myqueue/workers/state";
    config.worker_log_dir_base = "~/.myqueue/logs/workers";

    config.dispatch_interval_ms = 1000;
    config.monitor_interval_ms = 2000;
    config.ssh_connect_timeout_sec = 8;
    config.monitoring.cpu.busy_method = "utilization_window";
    config.monitoring.cpu.utilization_threshold = 90.0;
    config.monitoring.cpu.check_duration_ms = 500;
    config.monitoring.cpu.check_interval_ms = 500;
    config.monitoring.gpu.busy_method = "memory_or_process";
    config.monitoring.gpu.memory_threshold_mb = 2000;
    config.monitoring.gpu.process_threshold = 1;
    config.monitoring.gpu.auto_pause_on_foreign_process = true;
    config.monitoring.gpu.auto_resume_policy = "manual";
    config.monitoring.gpu.auto_resume_check_interval_ms = 5000;
    config.monitoring.gpu.foreign_process_confirm_samples = 2;
    config.monitoring.gpu.foreign_process_confirm_interval_ms = 1000;
    config.monitoring.gpu.ignored_gpu_users = {"root", "gdm"};
    config.status_sync.mode = "control_plane_push";
    config.status_sync.ssh.connect_timeout_sec = 8;
    config.status_sync.ssh.command_timeout_sec = 15;
    config.status_sync.ssh.continue_on_error = true;
    config.status_sync.shared_file.write_interval_ms = 1000;
    config.status_sync.shared_file.stale_after_ms = 5000;
    config.status_sync.shared_file.file_name = "status.json";
    config.control_plane.mode = "auto";
    config.control_plane.topology = "central_to_worker";
    config.control_plane.fallback_to_ssh = true;
    config.control_plane.auth_token.clear();
    config.control_plane.request_timeout_ms = 15000;
    config.control_plane.connect_timeout_ms = 3000;
    config.control_plane.heartbeat_interval_ms = 5000;
    config.control_plane.reconnect_initial_ms = 1000;
    config.control_plane.reconnect_max_ms = 30000;
    config.control_plane.listen_host = "0.0.0.0";
    config.control_plane.advertise_host.clear();
    config.control_plane.port = 46320;
    config.control_plane.ssh.use_connection_multiplexing = false;
    config.control_plane.ssh.control_persist_sec = 60;
    config.control_plane.ssh.control_path = "~/.myqueue/run/ssh_mux_%C";

    // jhinno 集群 GPU 节点: gpu01-gpu10
    // 每个节点 8×NVIDIA GeForce RTX 4090, 24564MiB
    // 驱动 535.230.02, CUDA 12.2
    // gpu01: 2×Xeon 6530, 128核(HT), gpu03-10: 64核
    // gpu02: SSH 暂时不可用, 设为 maintenance
    // 所有 GPU 都在 NUMA node 0

    auto makeNode = [&config](const std::string& name, bool is_maintenance,
                               int total_cpus, int schedulable_cpus,
                               const std::string& cpu_affinity_0,
                               const std::string& cpu_affinity_1) {
        ClusterNodeConfig node;
        node.name = name;
        node.hostname = name;
        node.ssh_host = name;
        node.control_host = name;
        node.control_port = config.control_plane.port;
        node.control_enabled = true;
        node.enabled = true;
        node.maintenance = is_maintenance;
        node.schedulable_cpus = schedulable_cpus;
        node.total_cpus = total_cpus;
        node.total_gpus = 8;
        node.total_gpus_configured = true;
        node.gpu_model = "NVIDIA GeForce RTX 4090";
        node.gpu_memory_mib = 24564;
        node.driver_version = "535.230.02";
        node.cuda_version = "12.2";
        node.affinity_groups = {
            {{0, 1, 2, 3}, cpu_affinity_0, 0, "mlx5_0"},
            {{4, 5, 6, 7}, cpu_affinity_1, 0, "mlx5_0"}
        };
        return node;
    };

    // gpu01: 128 CPU (64 cores × 2 threads), NUMA node 0: 0-31,64-95, NUMA node 1: 32-63,96-127
    config.nodes.push_back(makeNode("gpu01", false, 128, 64, "0-31,64-95", "32-63,96-127"));

    // gpu02: SSH 不通, 设为 maintenance
    config.nodes.push_back(makeNode("gpu02", true, 64, 64, "0-31", "32-63"));

    // gpu03-gpu10: 64 CPU, NUMA node 0: 0-31, NUMA node 1: 32-63
    for (int i = 3; i <= 10; ++i) {
        std::string name = "gpu" + (i < 10 ? "0" + std::to_string(i) : std::to_string(i));
        config.nodes.push_back(makeNode(name, false, 64, 64, "0-31", "32-63"));
    }

    return config;
}

ClusterConfig ClusterConfig::loadFromFile(const std::string& path) {
    std::ifstream file(expandPathImpl(path));
    if (!file.is_open()) {
        throw MyQueueException(ErrorCode::FILE_READ_ERROR,
                               "Failed to open cluster config: " + path);
    }

    try {
        nlohmann::json j;
        file >> j;

        ClusterConfig config;
        config.cluster_name = j.value("cluster_name", "cluster");

        auto central = j.at("central");
        config.central_socket_path = central.at("socket_path").get<std::string>();
        config.central_data_dir = central.at("data_dir").get<std::string>();
        config.central_log_dir = central.at("log_dir").get<std::string>();

        auto worker = j.at("worker");
        config.worker_socket_path = worker.at("socket_path").get<std::string>();
        config.worker_data_dir_base = worker.at("data_dir_base").get<std::string>();
        config.worker_log_dir_base = worker.at("log_dir_base").get<std::string>();

        if (j.contains("scheduler")) {
            const auto& scheduler = j["scheduler"];
            config.dispatch_interval_ms = scheduler.value("dispatch_interval_ms", config.dispatch_interval_ms);
            config.monitor_interval_ms = scheduler.value("monitor_interval_ms", config.monitor_interval_ms);
            config.ssh_connect_timeout_sec = scheduler.value("ssh_connect_timeout_sec", config.ssh_connect_timeout_sec);
        }

        if (j.contains("monitoring")) {
            const auto& monitoring = j["monitoring"];
            if (monitoring.contains("cpu")) {
                const auto& cpu = monitoring["cpu"];
                config.monitoring.cpu.busy_method =
                    cpu.value("busy_method", config.monitoring.cpu.busy_method);
                config.monitoring.cpu.utilization_threshold =
                    cpu.value("utilization_threshold", config.monitoring.cpu.utilization_threshold);
                config.monitoring.cpu.check_duration_ms =
                    cpu.value("check_duration_ms", config.monitoring.cpu.check_duration_ms);
                config.monitoring.cpu.check_interval_ms =
                    cpu.value("check_interval_ms", config.monitoring.cpu.check_interval_ms);
            }
            if (monitoring.contains("gpu")) {
                const auto& gpu = monitoring["gpu"];
                const std::string normalized_gpu_busy_method =
                    normalizeGpuBusyMethod(gpu.value("busy_method",
                                                    config.monitoring.gpu.busy_method));
                if (!normalized_gpu_busy_method.empty()) {
                    config.monitoring.gpu.busy_method = normalized_gpu_busy_method;
                }
                config.monitoring.gpu.memory_threshold_mb =
                    gpu.value("memory_threshold_mb", config.monitoring.gpu.memory_threshold_mb);
                config.monitoring.gpu.process_threshold =
                    gpu.value("process_threshold", config.monitoring.gpu.process_threshold);
                if (config.monitoring.gpu.process_threshold < 1) {
                    config.monitoring.gpu.process_threshold = 1;
                }
                config.monitoring.gpu.auto_pause_on_foreign_process =
                    gpu.value("auto_pause_on_foreign_process",
                              config.monitoring.gpu.auto_pause_on_foreign_process);
                const std::string auto_resume_policy =
                    gpu.value("auto_resume_policy", config.monitoring.gpu.auto_resume_policy);
                config.monitoring.gpu.auto_resume_policy =
                    (auto_resume_policy == "automatic") ? "automatic" : "manual";
                config.monitoring.gpu.auto_resume_check_interval_ms =
                    gpu.value("auto_resume_check_interval_ms",
                              config.monitoring.gpu.auto_resume_check_interval_ms);
                config.monitoring.gpu.foreign_process_confirm_samples =
                    gpu.value("foreign_process_confirm_samples",
                              config.monitoring.gpu.foreign_process_confirm_samples);
                if (config.monitoring.gpu.foreign_process_confirm_samples < 1) {
                    config.monitoring.gpu.foreign_process_confirm_samples = 1;
                }
                config.monitoring.gpu.foreign_process_confirm_interval_ms =
                    gpu.value("foreign_process_confirm_interval_ms",
                              config.monitoring.gpu.foreign_process_confirm_interval_ms);
                if (gpu.contains("ignored_gpu_users") && gpu["ignored_gpu_users"].is_array()) {
                    config.monitoring.gpu.ignored_gpu_users.clear();
                    for (const auto& u : gpu["ignored_gpu_users"]) {
                        config.monitoring.gpu.ignored_gpu_users.insert(u.get<std::string>());
                    }
                }
            }
        }

        if (j.contains("status_sync")) {
            const auto& status_sync = j["status_sync"];
            // Backward compatibility: old configs used "method".
            const std::string normalized_status_sync_mode =
                normalizeStatusSyncMode(
                    status_sync.value("mode", status_sync.value("method", config.status_sync.mode)));
            if (!normalized_status_sync_mode.empty()) {
                config.status_sync.mode = normalized_status_sync_mode;
            }

            if (status_sync.contains("ssh")) {
                const auto& ssh = status_sync["ssh"];
                config.status_sync.ssh.connect_timeout_sec =
                    ssh.value("connect_timeout_sec", config.status_sync.ssh.connect_timeout_sec);
                config.status_sync.ssh.command_timeout_sec =
                    ssh.value("command_timeout_sec", config.status_sync.ssh.command_timeout_sec);
                config.status_sync.ssh.continue_on_error =
                    ssh.value("continue_on_error", config.status_sync.ssh.continue_on_error);
            }

            if (status_sync.contains("shared_file")) {
                const auto& shared_file = status_sync["shared_file"];
                config.status_sync.shared_file.write_interval_ms =
                    shared_file.value("write_interval_ms", config.status_sync.shared_file.write_interval_ms);
                config.status_sync.shared_file.stale_after_ms =
                    shared_file.value("stale_after_ms", config.status_sync.shared_file.stale_after_ms);
                config.status_sync.shared_file.file_name =
                    shared_file.value("file_name", config.status_sync.shared_file.file_name);
            } else {
                // Backward compatibility for the first shared-file implementation.
                config.status_sync.shared_file.write_interval_ms =
                    status_sync.value("write_interval_ms", config.status_sync.shared_file.write_interval_ms);
                config.status_sync.shared_file.stale_after_ms =
                    status_sync.value("stale_after_ms", config.status_sync.shared_file.stale_after_ms);
                config.status_sync.shared_file.file_name =
                    status_sync.value("file_name", config.status_sync.shared_file.file_name);
            }
        }

        if (j.contains("control_plane")) {
            const auto& control_plane = j["control_plane"];
            const std::string normalized_mode =
                normalizeControlPlaneMode(control_plane.value("mode", config.control_plane.mode));
            if (!normalized_mode.empty()) {
                config.control_plane.mode = normalized_mode;
            }
            const std::string normalized_topology =
                normalizeControlPlaneTopology(
                    control_plane.value("topology", config.control_plane.topology));
            if (!normalized_topology.empty()) {
                config.control_plane.topology = normalized_topology;
            }
            config.control_plane.fallback_to_ssh =
                control_plane.value("fallback_to_ssh", config.control_plane.fallback_to_ssh);
            config.control_plane.auth_token =
                control_plane.value("auth_token", config.control_plane.auth_token);
            config.control_plane.request_timeout_ms =
                control_plane.value("request_timeout_ms", config.control_plane.request_timeout_ms);
            config.control_plane.connect_timeout_ms =
                control_plane.value("connect_timeout_ms", config.control_plane.connect_timeout_ms);
            config.control_plane.heartbeat_interval_ms =
                control_plane.value("heartbeat_interval_ms", config.control_plane.heartbeat_interval_ms);
            config.control_plane.reconnect_initial_ms =
                control_plane.value("reconnect_initial_ms", config.control_plane.reconnect_initial_ms);
            config.control_plane.reconnect_max_ms =
                control_plane.value("reconnect_max_ms", config.control_plane.reconnect_max_ms);
            config.control_plane.listen_host =
                control_plane.value("listen_host", config.control_plane.listen_host);
            config.control_plane.advertise_host =
                control_plane.value("advertise_host", config.control_plane.advertise_host);
            config.control_plane.port =
                control_plane.value("port", config.control_plane.port);
            if (config.control_plane.port < 0) {
                config.control_plane.port = 0;
            }

            if (control_plane.contains("ssh")) {
                const auto& ssh = control_plane["ssh"];
                config.control_plane.ssh.use_connection_multiplexing =
                    ssh.value("use_connection_multiplexing",
                              config.control_plane.ssh.use_connection_multiplexing);
                config.control_plane.ssh.control_persist_sec =
                    ssh.value("control_persist_sec",
                              config.control_plane.ssh.control_persist_sec);
                config.control_plane.ssh.control_path =
                    ssh.value("control_path", config.control_plane.ssh.control_path);
            }
        }

        // Log management configuration
        if (j.contains("log_management")) {
            applyLogManagementJson(j["log_management"], config.log_management);
        }

        if (central.contains("log_management") && central["log_management"].is_object()) {
            ClusterLogManagementConfig override_config = config.log_management;
            applyLogManagementJson(central["log_management"], override_config);
            config.central_log_management_override = override_config;
        }

        if (worker.contains("log_management") && worker["log_management"].is_object()) {
            ClusterLogManagementConfig override_config = config.log_management;
            applyLogManagementJson(worker["log_management"], override_config);
            config.worker_log_management_override = override_config;
        }

        if (!j.contains("nodes") || !j["nodes"].is_array()) {
            throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                                   "Cluster config missing nodes array");
        }

        for (const auto& node_j : j["nodes"]) {
            ClusterNodeConfig node;
            node.name = node_j.at("name").get<std::string>();
            node.hostname = node_j.value("hostname", node.name);
            node.ssh_host = node_j.value("ssh_host", node.name);
            node.control_host = node_j.value("control_host", node.ssh_host);
            node.control_port = node_j.value("control_port", config.control_plane.port);
            node.control_enabled = node_j.value("control_enabled", true);
            node.enabled = node_j.value("enabled", true);
            node.maintenance = node_j.value("maintenance", false);
            node.schedulable_cpus = node_j.value("schedulable_cpus", 0);
            node.total_cpus = node_j.value("total_cpus", 0);
            node.total_gpus_configured = node_j.contains("total_gpus");
            node.total_gpus = node_j.value("total_gpus", 0);
            if (node.total_gpus < 0) {
                node.total_gpus = 0;
            }
            node.gpu_model = node_j.value("gpu_model", "");
            node.gpu_memory_mib = node_j.value("gpu_memory_mib", 0);
            node.driver_version = node_j.value("driver_version", "");
            node.cuda_version = node_j.value("cuda_version", "");

            if (node_j.contains("affinity_groups")) {
                for (const auto& group_j : node_j["affinity_groups"]) {
                    ClusterAffinityGroup group;
                    if (group_j.contains("gpu_indices")) {
                        group.gpu_indices = group_j["gpu_indices"].get<std::vector<int>>();
                    }
                    group.cpu_affinity = group_j.value("cpu_affinity", "");
                    group.numa_node = group_j.value("numa_node", 0);
                    group.preferred_nic = group_j.value("preferred_nic", "");
                    node.affinity_groups.push_back(group);
                }
            }

            config.nodes.push_back(node);
        }

        return config;
    } catch (const nlohmann::json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                               std::string("Failed to parse cluster config: ") + e.what());
    }
}

ClusterConfig ClusterConfig::loadOrCreate(const std::string& path) {
    std::string resolved_path = path.empty() ? defaultConfigPath() : expandPathImpl(path);

    struct stat st;
    if (stat(resolved_path.c_str(), &st) != 0) {
        ClusterConfig config = defaultConfig();
        config.saveToFile(resolved_path);
        return config;
    }

    return loadFromFile(resolved_path);
}

void ClusterConfig::saveToFile(const std::string& path) const {
    std::string resolved_path = path.empty() ? defaultConfigPath() : expandPathImpl(path);

    auto slash = resolved_path.find_last_of('/');
    if (slash != std::string::npos) {
        std::string parent = resolved_path.substr(0, slash);
        if (!parent.empty()) {
            createDirectoryRecursive(parent);
        }
    }

    nlohmann::json j;
    j["_comment"] = {
        "本文件由 myqueue 在首次执行 cluster 相关命令时自动生成，仍然是标准 JSON。",
        "这里使用 _comment 字段作为伪注释；myqueue 会忽略未知字段，但不会解析真正的 // 或 /* */ 注释。",
        "当前仓库内置的是 wudian 集群默认配置：central + node21/node22/node23，默认策略为长连接优先、SSH 兜底。你可以直接修改生成后的 JSON。"
    };
    j["cluster_name"] = cluster_name;
    j["central"] = {
        {"_comment", "管理节点上的 central server 配置。myqueue server、stop、status、restart server、sb、sq、del、info、log、res 都默认连接这里。"},
        {"socket_path", collapseHomePathImpl(central_socket_path)},
        {"data_dir", collapseHomePathImpl(central_data_dir)},
        {"log_dir", collapseHomePathImpl(central_log_dir)},
        {"_log_management_override_comment", {
            "central.log_management 为可选角色级覆盖。",
            "未设置时，central 默认继承顶层 log_management。",
            "如需覆盖，请把下方示例复制为 central.log_management。"
        }},
        {"_log_management_override_example", logManagementToJson(centralLogManagement())}
    };
    j["worker"] = {
        {"_comment", "计算节点本地 worker 的路径模板。每个 worker 节点会把 {host} 展开为本机 hostname，并维护自己的 socket、状态目录和日志目录。"},
        {"socket_path", collapseHomePathImpl(worker_socket_path)},
        {"data_dir_base", collapseHomePathImpl(worker_data_dir_base)},
        {"log_dir_base", collapseHomePathImpl(worker_log_dir_base)},
        {"_log_management_override_comment", {
            "worker.log_management 为可选角色级覆盖。",
            "未设置时，worker 默认继承顶层 log_management。",
            "如需覆盖，请把下方示例复制为 worker.log_management。"
        }},
        {"_log_management_override_example", logManagementToJson(workerLogManagement())}
    };
    if (central_log_management_override.has_value()) {
        j["central"]["log_management"] = logManagementToJson(*central_log_management_override);
    }
    if (worker_log_management_override.has_value()) {
        j["worker"]["log_management"] = logManagementToJson(*worker_log_management_override);
    }
    j["scheduler"] = {
        {"_comment", "central 的派发/对账轮询频率，以及通过 SSH 调用 workerctl 时使用的超时设置。"},
        {"dispatch_interval_ms", dispatch_interval_ms},
        {"monitor_interval_ms", monitor_interval_ms},
        {"ssh_connect_timeout_sec", ssh_connect_timeout_sec}
    };
    j["monitoring"] = {
        {"_comment", "worker 侧资源繁忙判定规则。修改 monitoring 后，需要重启相关 worker 才会生效。"},
        {"cpu", {
            {"_comment", {
                "busy_method 可选值：utilization_window | instant_utilization | allocation_only",
                "utilization_window：要求 CPU 在整个检测窗口里都低于阈值。",
                "instant_utilization：只采样一次，低于阈值即可。",
                "allocation_only：只检查 myqueue 是否已分配该 CPU，不检查系统负载。适合外部调度器已保证独占的节点。"
            }},
            {"busy_method", monitoring.cpu.busy_method},
            {"utilization_threshold", monitoring.cpu.utilization_threshold},
            {"check_duration_ms", monitoring.cpu.check_duration_ms},
            {"check_interval_ms", monitoring.cpu.check_interval_ms}
        }},
        {"gpu", {
            {"_comment", {
                "busy_method 可选值：memory_threshold | process_count | memory_or_process",
                "memory_threshold：仅根据显存占用判断。",
                "process_count：仅根据 nvidia-smi 报告的 GPU 相关进程数判断，包含 compute/graphics。",
                "memory_or_process：显存条件或 GPU 任务/进程数条件任一满足就视为繁忙。默认推荐值。",
                "auto_pause_on_foreign_process=true 时，worker 会在检测到当前任务占用 GPU 上存在外部进程时自动暂停该任务。",
                "自动暂停会忽略 ignored_gpu_users（默认 root/gdm）以及 myqueue 自身管理的作业进程；同用户但不属于 myqueue 的进程也会触发暂停。",
                "auto_resume_policy 可选值：manual | automatic。",
                "ignored_gpu_users：以列表形式指定忽略的用户名，这些用户的 GPU 进程不会被计入繁忙检测或触发自动暂停。默认 root 和 gdm。"
            }},
            {"busy_method", monitoring.gpu.busy_method},
            {"memory_threshold_mb", monitoring.gpu.memory_threshold_mb},
            {"process_threshold", monitoring.gpu.process_threshold},
            {"auto_pause_on_foreign_process", monitoring.gpu.auto_pause_on_foreign_process},
            {"auto_resume_policy", monitoring.gpu.auto_resume_policy},
            {"auto_resume_check_interval_ms", monitoring.gpu.auto_resume_check_interval_ms},
            {"foreign_process_confirm_samples", monitoring.gpu.foreign_process_confirm_samples},
            {"foreign_process_confirm_interval_ms", monitoring.gpu.foreign_process_confirm_interval_ms},
            {"ignored_gpu_users", nlohmann::json(std::vector<std::string>(
                monitoring.gpu.ignored_gpu_users.begin(),
                monitoring.gpu.ignored_gpu_users.end()))}
        }}
    };
    j["status_sync"] = {
        {"_comment", {
            "状态面通信方式配置，只影响 res、status 中的资源快照、heartbeat 等状态同步。",
            "mode 可选值：ssh_polling | shared_file | control_plane_push",
            "ssh_polling：central 周期性通过 SSH 拉取 worker 状态。",
            "shared_file：worker 周期性写共享磁盘状态文件，central 直接读取。",
            "control_plane_push：worker 通过长连接持续推送资源和任务状态，central 从连接缓存读取。",
            "如果需要现场 SSH 实时查询所有节点，请使用命令：myqueue res-d",
            "控制面命令的通道由 control_plane.mode 决定；内置默认值是 control_plane_push，用于配合长连接优先策略。"
        }},
        {"mode", status_sync.mode},
        {"ssh", {
            {"_comment", {
                "状态面 SSH 参数，仅用于资源快照/heartbeat/res 查询。",
                "connect_timeout_sec：SSH 建连超时。",
                "command_timeout_sec：整条 SSH 资源查询命令的总超时。",
                "continue_on_error：单节点失败后是否继续处理其他节点。"
            }},
            {"connect_timeout_sec", status_sync.ssh.connect_timeout_sec},
            {"command_timeout_sec", status_sync.ssh.command_timeout_sec},
            {"continue_on_error", status_sync.ssh.continue_on_error}
        }},
        {"shared_file", {
            {"_comment", {
                "共享文件状态同步参数。",
                "write_interval_ms：worker 写 status.json 的周期。",
                "stale_after_ms：central 读文件时，超过该时间未更新就视为过期/离线。",
                "file_name：状态文件名，写在 worker 的 state 目录下。"
            }},
            {"write_interval_ms", status_sync.shared_file.write_interval_ms},
            {"stale_after_ms", status_sync.shared_file.stale_after_ms},
            {"file_name", status_sync.shared_file.file_name}
        }}
    };
    j["control_plane"] = {
        {"_comment", {
            "跨节点控制面配置。mode 可选值：ssh | persistent_tcp | auto。",
            "ssh：完全保留当前 SSH + workerctl 行为。",
            "persistent_tcp：central 和 worker 之间建立持久 TCP 连接，复用现有 JSON 消息语义。",
            "auto：优先使用 persistent_tcp，失败时回退 SSH。",
            "正式默认值为 auto；steady-state 控制优先走长连接，生命周期管理和异常兜底仍保留 SSH。",
            "topology 可选值：central_to_worker | worker_to_central。",
            "worker_to_central 模式下，建议显式设置 advertise_host 为 worker 可访问的管理节点地址。"
        }},
        {"mode", control_plane.mode},
        {"topology", control_plane.topology},
        {"fallback_to_ssh", control_plane.fallback_to_ssh},
        {"auth_token", control_plane.auth_token},
        {"request_timeout_ms", control_plane.request_timeout_ms},
        {"connect_timeout_ms", control_plane.connect_timeout_ms},
        {"heartbeat_interval_ms", control_plane.heartbeat_interval_ms},
        {"reconnect_initial_ms", control_plane.reconnect_initial_ms},
        {"reconnect_max_ms", control_plane.reconnect_max_ms},
        {"listen_host", control_plane.listen_host},
        {"advertise_host", control_plane.advertise_host},
        {"port", control_plane.port},
        {"ssh", {
            {"_comment", {
                "SSH 仍然负责 worker 生命周期管理和 fallback。",
                "use_connection_multiplexing=true 时，会给 SSH 增加 ControlMaster/ControlPersist 复用参数。"
            }},
            {"use_connection_multiplexing", control_plane.ssh.use_connection_multiplexing},
            {"control_persist_sec", control_plane.ssh.control_persist_sec},
            {"control_path", collapseHomePathImpl(control_plane.ssh.control_path)}
        }}
    };
    nlohmann::json log_management_json = logManagementToJson(log_management);
    log_management_json["_comment"] = {
        "系统日志（server.log, central.log）的自动归档与清理配置。",
        "enabled=false 时完全禁用日志管理，保持当前行为不变。",
        "rotate_on_start=true 时，服务启动时如果活跃日志非空会立即轮转一次。",
        "check_interval_sec：后台线程检查周期（秒）。",
        "max_active_size_mb：活跃日志超过此大小时触发轮转。",
        "rotate_daily=true：跨自然日时自动轮转。",
        "compress_archives=true：使用 gzip 压缩归档文件（需要系统有 gzip 命令）。",
        "retention_days：保留最近 N 天的归档，超过的删除。",
        "max_archives：最多保留 N 个归档文件。",
        "max_total_size_mb：归档总大小上限（MB），超过时删除最老的文件。",
        "archive_dir_name：归档子目录名称，默认为 archive。",
        "keep_failed_compression_file=true：压缩失败时保留原文件。",
        "角色级优先级：central.log_management / worker.log_management > 顶层 log_management > 内置默认值。"
    };
    j["log_management"] = log_management_json;

    nlohmann::json nodes_j = nlohmann::json::array();
    for (const auto& node : nodes) {
        nlohmann::json node_j;
        std::ostringstream node_comment;
        node_comment << "enabled=false 表示 central 完全忽略该节点；maintenance=true 表示仍显示在资源视图里，但不会向它派发新任务。";
        if (node.schedulable_cpus > 0 && node.total_cpus > 0 && node.schedulable_cpus < node.total_cpus) {
            node_comment << " schedulable_cpus 只是允许分配给 myqueue 的 CPU 上限，不等于机器的物理总 CPU 数。";
        }
        if (node.maintenance) {
            node_comment << " 当前默认配置里该节点处于 maintenance 模式，启动 central 后不会接收新任务。";
        }
        node_j["_comment"] = node_comment.str();
        node_j["name"] = node.name;
        node_j["hostname"] = node.hostname;
        node_j["ssh_host"] = node.ssh_host;
        node_j["control_host"] = node.control_host;
        node_j["control_port"] = controlPortForNode(node);
        node_j["control_enabled"] = node.control_enabled;
        node_j["enabled"] = node.enabled;
        node_j["maintenance"] = node.maintenance;
        node_j["schedulable_cpus"] = node.schedulable_cpus;
        node_j["total_cpus"] = node.total_cpus;
        node_j["total_gpus"] = node.total_gpus;
        node_j["gpu_model"] = node.gpu_model;
        node_j["gpu_memory_mib"] = node.gpu_memory_mib;
        node_j["driver_version"] = node.driver_version;
        node_j["cuda_version"] = node.cuda_version;

        nlohmann::json groups_j = nlohmann::json::array();
        for (const auto& group : node.affinity_groups) {
            groups_j.push_back({
                {"_comment", "GPU 亲和组定义：gpu_indices 对应的一组 GPU 应优先绑定 cpu_affinity 和 preferred_nic。"},
                {"gpu_indices", group.gpu_indices},
                {"cpu_affinity", group.cpu_affinity},
                {"numa_node", group.numa_node},
                {"preferred_nic", group.preferred_nic}
            });
        }
        node_j["affinity_groups"] = groups_j;
        nodes_j.push_back(node_j);
    }
    j["nodes"] = nodes_j;

    std::ofstream file(resolved_path);
    if (!file.is_open()) {
        throw MyQueueException(ErrorCode::FILE_WRITE_ERROR,
                               "Failed to write cluster config: " + resolved_path);
    }
    file << j.dump(2);
}

const ClusterNodeConfig* ClusterConfig::findNodeByName(const std::string& name) const {
    for (const auto& node : nodes) {
        if (node.name == name) {
            return &node;
        }
    }
    return nullptr;
}

const ClusterNodeConfig* ClusterConfig::findNodeForLocalHost(const std::string& host) const {
    for (const auto& node : nodes) {
        if (node.name == host || node.hostname == host || node.ssh_host == host) {
            return &node;
        }
    }
    return nullptr;
}

std::string ClusterConfig::expandPath(const std::string& path) const {
    return expandPathImpl(path);
}

std::string ClusterConfig::centralSocketPath() const {
    return expandPathImpl(central_socket_path);
}

std::string ClusterConfig::centralDataDir() const {
    return expandPathImpl(central_data_dir);
}

std::string ClusterConfig::centralLogDir() const {
    return expandPathImpl(central_log_dir);
}

std::string ClusterConfig::sshControlPath() const {
    return expandPathImpl(control_plane.ssh.control_path);
}

std::string ClusterConfig::workerDataDirForHost(const std::string& host) const {
    return expandPathImpl(worker_data_dir_base + "/" + host);
}

std::string ClusterConfig::workerLogDirForHost(const std::string& host) const {
    return expandPathImpl(worker_log_dir_base + "/" + host);
}

std::string ClusterConfig::workerStatusFileForHost(const std::string& host) const {
    return workerDataDirForHost(host) + "/" + status_sync.shared_file.file_name;
}

std::string ClusterConfig::workerSocketPathForHost(const std::string& host) const {
    std::string path = worker_socket_path;
    std::string token = "{host}";
    size_t pos = 0;
    while ((pos = path.find(token, pos)) != std::string::npos) {
        path.replace(pos, token.size(), host);
        pos += host.size();
    }
    return expandPathImpl(path);
}

std::string ClusterConfig::controlHostForNode(const ClusterNodeConfig& node) const {
    if (!node.control_host.empty()) {
        return node.control_host;
    }
    if (!node.ssh_host.empty()) {
        return node.ssh_host;
    }
    if (!node.hostname.empty()) {
        return node.hostname;
    }
    return node.name;
}

int ClusterConfig::controlPortForNode(const ClusterNodeConfig& node) const {
    if (node.control_port > 0) {
        return node.control_port;
    }
    return control_plane.port;
}

int ClusterConfig::totalGpusForNode(const ClusterNodeConfig& node) const {
    if (node.total_gpus_configured || node.total_gpus > 0) {
        return std::max(node.total_gpus, 0);
    }

    int inferred_total_gpus = 0;
    for (const auto& group : node.affinity_groups) {
        for (int gpu_id : group.gpu_indices) {
            if (gpu_id >= 0) {
                inferred_total_gpus = std::max(inferred_total_gpus, gpu_id + 1);
            }
        }
    }

    return inferred_total_gpus;
}

ClusterLogManagementConfig ClusterConfig::centralLogManagement() const {
    if (central_log_management_override.has_value()) {
        return *central_log_management_override;
    }
    return log_management;
}

ClusterLogManagementConfig ClusterConfig::workerLogManagement() const {
    if (worker_log_management_override.has_value()) {
        return *worker_log_management_override;
    }
    return log_management;
}

} // namespace myqueue
