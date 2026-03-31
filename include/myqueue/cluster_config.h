/**
 * @file cluster_config.h
 * @brief Cluster-mode configuration for central/worker myqueue deployment
 */

#ifndef MYQUEUE_CLUSTER_CONFIG_H
#define MYQUEUE_CLUSTER_CONFIG_H

#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace myqueue {

struct ClusterAffinityGroup {
    std::vector<int> gpu_indices;
    std::string cpu_affinity;
    int numa_node = 0;
    std::string preferred_nic;
};

struct ClusterCPUMonitorConfig {
    std::string busy_method = "utilization_window";
    double utilization_threshold = 90.0;
    int check_duration_ms = 500;
    int check_interval_ms = 500;
};

struct ClusterGPUMonitorConfig {
    std::string busy_method = "memory_or_process";
    int memory_threshold_mb = 2000;
    int process_threshold = 1;
    bool auto_pause_on_foreign_process = false;
    std::string auto_resume_policy = "manual";
    int auto_resume_check_interval_ms = 5000;
    int foreign_process_confirm_samples = 1;
    int foreign_process_confirm_interval_ms = 1000;
    std::unordered_set<std::string> ignored_gpu_users = {"root", "gdm"};
};

struct ClusterLogManagementConfig {
    bool enabled = false;
    bool rotate_on_start = false;
    int check_interval_sec = 300;
    int max_active_size_mb = 100;
    bool rotate_daily = true;
    bool compress_archives = true;
    int retention_days = 14;
    int max_archives = 30;
    int max_total_size_mb = 2048;
    std::string archive_dir_name = "archive";
    bool keep_failed_compression_file = true;
};

struct ClusterMonitoringConfig {
    ClusterCPUMonitorConfig cpu;
    ClusterGPUMonitorConfig gpu;
};

struct ClusterStatusSyncConfig {
    struct SSHConfig {
        int connect_timeout_sec = 8;
        int command_timeout_sec = 15;
        bool continue_on_error = true;
    };

    struct SharedFileConfig {
        int write_interval_ms = 1000;
        int stale_after_ms = 5000;
        std::string file_name = "status.json";
    };

    /// "ssh_polling", "shared_file", or "control_plane_push"
    std::string mode = "ssh_polling";

    SSHConfig ssh;
    SharedFileConfig shared_file;
};

struct ClusterControlPlaneSSHConfig {
    bool use_connection_multiplexing = false;
    int control_persist_sec = 60;
    std::string control_path = "~/.myqueue/run/ssh_mux_%C";
};

struct ClusterControlPlaneConfig {
    /// "ssh", "persistent_tcp", or "auto"
    std::string mode = "ssh";

    /// "central_to_worker" or "worker_to_central"
    std::string topology = "central_to_worker";

    bool fallback_to_ssh = true;
    std::string auth_token;
    int request_timeout_ms = 15000;
    int connect_timeout_ms = 3000;
    int heartbeat_interval_ms = 5000;
    int reconnect_initial_ms = 1000;
    int reconnect_max_ms = 30000;
    std::string listen_host = "0.0.0.0";
    std::string advertise_host;
    int port = 46320;

    ClusterControlPlaneSSHConfig ssh;
};

struct ClusterNodeConfig {
    std::string name;
    std::string hostname;
    std::string ssh_host;
    std::string control_host;
    int control_port = 0;
    bool control_enabled = true;
    bool enabled = true;
    bool maintenance = false;
    int schedulable_cpus = 0;
    int total_cpus = 0;
    int total_gpus = 0;
    bool total_gpus_configured = false;
    std::string gpu_model;
    int gpu_memory_mib = 0;
    std::string driver_version;
    std::string cuda_version;
    std::vector<ClusterAffinityGroup> affinity_groups;
};

class ClusterConfig {
public:
    std::string cluster_name;

    std::string central_socket_path;
    std::string central_data_dir;
    std::string central_log_dir;

    std::string worker_socket_path;
    std::string worker_data_dir_base;
    std::string worker_log_dir_base;

    int dispatch_interval_ms = 1000;
    int monitor_interval_ms = 2000;
    int ssh_connect_timeout_sec = 8;

    ClusterMonitoringConfig monitoring;
    ClusterStatusSyncConfig status_sync;
    ClusterControlPlaneConfig control_plane;
    ClusterLogManagementConfig log_management;
    std::optional<ClusterLogManagementConfig> central_log_management_override;
    std::optional<ClusterLogManagementConfig> worker_log_management_override;

    std::vector<ClusterNodeConfig> nodes;

    static std::string defaultConfigPath();
    static ClusterConfig defaultConfig();
    static ClusterConfig loadFromFile(const std::string& path);
    static ClusterConfig loadOrCreate(const std::string& path = "");
    void saveToFile(const std::string& path) const;

    const ClusterNodeConfig* findNodeByName(const std::string& name) const;
    const ClusterNodeConfig* findNodeForLocalHost(const std::string& host) const;

    std::string expandPath(const std::string& path) const;
    std::string centralSocketPath() const;
    std::string centralDataDir() const;
    std::string centralLogDir() const;
    std::string sshControlPath() const;
    std::string workerDataDirForHost(const std::string& host) const;
    std::string workerLogDirForHost(const std::string& host) const;
    std::string workerStatusFileForHost(const std::string& host) const;
    std::string workerSocketPathForHost(const std::string& host) const;
    std::string controlHostForNode(const ClusterNodeConfig& node) const;
    int controlPortForNode(const ClusterNodeConfig& node) const;
    int totalGpusForNode(const ClusterNodeConfig& node) const;
    ClusterLogManagementConfig centralLogManagement() const;
    ClusterLogManagementConfig workerLogManagement() const;
};

std::vector<int> parseCpuAffinitySpec(const std::string& spec);
std::vector<int> buildSchedulableCpuIds(const ClusterNodeConfig& node);
std::vector<std::vector<int>> buildGpuCpuAffinityMap(const ClusterNodeConfig& node,
                                                     const std::vector<int>& schedulable_cpu_ids,
                                                     int total_gpus);

} // namespace myqueue

#endif // MYQUEUE_CLUSTER_CONFIG_H
