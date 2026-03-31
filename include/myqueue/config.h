/**
 * @file config.h
 * @brief Configuration management for myqueue
 * 
 * Defines the Config struct which holds all configuration parameters
 * for the myqueue system, including resource thresholds, paths, and
 * command-line argument parsing.
 */

#ifndef MYQUEUE_CONFIG_H
#define MYQUEUE_CONFIG_H

#include <cstddef>
#include <string>
#include <unordered_set>
#include <vector>

namespace myqueue {

struct LogManagementConfig {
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

/**
 * @brief Configuration parameters for myqueue system
 * 
 * Contains all configurable parameters including:
 * - Resource thresholds (GPU memory, CPU utilization)
 * - Scheduling parameters (intervals)
 * - System topology (CPU/GPU counts)
 * - File paths (socket, data directory, logs)
 * 
 * Configuration can be loaded from command-line arguments using fromArgs().
 */
struct Config {
    // ========== Resource Thresholds ==========
    
    /// GPU memory threshold in MB. GPU is considered busy if memory usage exceeds this.
    /// Default: 2000 MB
    /// Can be set via --gpumemory command-line argument
    size_t gpu_memory_threshold_mb = 2000;

    /// GPU busy detection method.
    /// Supported values:
    /// - "memory_threshold": busy only when memory usage exceeds the threshold
    /// - "process_count": busy only when running GPU task/process count reaches the threshold
    /// - "memory_or_process": busy when either memory or GPU task/process count reaches threshold
    /// Default: "memory_or_process"
    std::string gpu_busy_method = "memory_or_process";

    /// Minimum GPU task/process count treated as busy for process-based GPU methods.
    int gpu_process_threshold = 1;

    /// Automatically pause myqueue GPU tasks when foreign GPU processes are detected.
    /// Detection covers both compute and graphics GPU processes.
    bool auto_pause_on_foreign_process = false;

    /// Auto-resume policy for tasks paused due to foreign GPU processes.
    /// Supported values: "manual", "automatic"
    std::string auto_resume_policy = "manual";

    /// Poll interval in milliseconds for automatic resume checks.
    int auto_resume_check_interval_ms = 5000;

    /// Number of consecutive foreign-process detections required before auto-pausing.
    int foreign_process_confirm_samples = 1;

    /// Interval in milliseconds between foreign-process confirmation samples.
    int foreign_process_confirm_interval_ms = 1000;

    /// Users whose GPU processes should be ignored for busy detection
    /// and auto-pause foreign process checks.
    /// All other GPU processes, including the submitting user's non-myqueue jobs,
    /// are treated as external contention.
    /// Default: {"root", "gdm"} — system/display processes on jhinno cluster.
    std::unordered_set<std::string> ignored_gpu_users = {"root", "gdm"};

    /// Duration in milliseconds to continuously monitor GPU idleness.
    /// GPU memory/process usage must stay below the busy policy for this window.
    int gpu_check_duration_ms = 3000;

    /// Sampling interval in milliseconds for window-based GPU checks.
    int gpu_check_interval_ms = 500;
    
    /// CPU utilization threshold in percent. CPU is considered busy if utilization exceeds this.
    /// Default: 40.0%
    /// Can be set via --cpuusage command-line argument
    double cpu_util_threshold = 40.0;
    
    /// Duration in milliseconds to continuously monitor CPU utilization.
    /// CPU must stay below threshold for this duration to be considered available.
    /// Default: 3000 ms (3 seconds)
    int cpu_check_duration_ms = 3000;

    /// CPU busy detection method.
    /// Supported values:
    /// - "utilization_window"
    /// - "instant_utilization"
    /// - "allocation_only"
    std::string cpu_busy_method = "utilization_window";

    /// Sampling interval in milliseconds for window-based CPU checks.
    int cpu_check_interval_ms = 500;
    
    // ========== Scheduling Parameters ==========
    
    /// Interval in milliseconds between scheduling attempts.
    /// Default: 1000 ms (1 second)
    int scheduling_interval_ms = 1000;
    
    /// Interval in milliseconds between process status checks.
    /// Default: 500 ms
    int process_check_interval_ms = 500;
    
    // ========== System Topology ==========
    
    /// Total number of CPU cores in the system.
    /// Default: 64 (assumes dual-socket system with 32 cores each)
    int total_cpus = 64;
    
    /// Total number of GPU devices in the system.
    /// Default: 8
    int total_gpus = 8;
    
    // ========== Paths ==========
    
    /// Path to Unix domain socket for IPC.
    /// Format: ~/.myqueue/run/myqueue_<username>.sock
    std::string socket_path;
    
    /// Directory for persistent data storage.
    /// Format: ~/.myqueue/<hostname>/
    std::string data_dir;
    
    /// Directory for log files (empty if logging disabled).
    /// Set via --log command-line argument
    std::string log_dir;

    /// Optional worker status snapshot file written for shared-file status sync
    std::string status_snapshot_file;

    /// Interval in milliseconds for writing status snapshots
    int status_snapshot_write_interval_ms = 0;
    
    // ========== Logging ==========
    
    /// Whether logging is enabled.
    /// Set to true when --log argument is provided
    bool enable_logging = false;
    
    /// Whether job log output is enabled (output to workdir/job.log)
    /// Set via --joblog argument on server
    bool enable_job_log = false;

    /// Lifecycle/retention policy for system logs in log_dir
    LogManagementConfig log_management;
    
    // ========== Resource Exclusion ==========
    
    /// CPUs to exclude from scheduling (manually disabled)
    /// Set via --excpus argument on server
    std::vector<int> excluded_cpus;
    
    /// GPUs to exclude from scheduling (manually disabled)
    /// Set via --exgpus argument on server
    std::vector<int> excluded_gpus;

    /// CPU IDs that are actually schedulable on this node.
    /// Empty means 0..total_cpus-1 are all eligible.
    std::vector<int> schedulable_cpu_ids;

    /// Per-GPU CPU affinity mapping used by cluster workers.
    /// gpu_cpu_affinity_map[gpu_id] contains the preferred/schedulable CPU IDs.
    std::vector<std::vector<int>> gpu_cpu_affinity_map;

    // ========== Cluster Identity / Control Plane ==========

    /// Cluster node name for worker-side reporting (e.g. node21)
    std::string cluster_node_name;

    /// Whether the worker should expose the long-lived remote control plane
    bool remote_control_enabled = false;

    /// "central_to_worker" or "worker_to_central"
    std::string remote_control_topology = "central_to_worker";

    /// Bind host for the worker-side TCP listener
    std::string remote_control_listen_host = "0.0.0.0";

    /// Listener port or connector target port for remote control
    int remote_control_port = 0;

    /// Management-node host to connect back to when topology=worker_to_central
    std::string remote_control_connect_host;

    /// Management-node port to connect back to when topology=worker_to_central
    int remote_control_connect_port = 0;

    /// Shared bearer token for authenticating remote-control sessions
    std::string remote_control_auth_token;

    /// End-to-end request timeout for remote-control RPCs
    int remote_control_request_timeout_ms = 15000;

    /// TCP connect timeout for remote-control sockets
    int remote_control_connect_timeout_ms = 3000;

    /// Heartbeat / publish interval for remote-control sessions
    int remote_control_heartbeat_interval_ms = 5000;

    /// Initial reconnect delay for worker_to_central mode
    int remote_control_reconnect_initial_ms = 1000;

    /// Maximum reconnect delay for worker_to_central mode
    int remote_control_reconnect_max_ms = 30000;
    
    // ========== Methods ==========
    
    /**
     * @brief Parse configuration from command-line arguments
     * 
     * Supported arguments:
     * - --log <path>: Enable logging and set log directory
     * - --gpumemory <MB>: Set GPU memory threshold
     * - --gpubusymethod <mode>: Set GPU busy method
     * - --gputasks <N>: Set GPU task/process threshold
     * - --cpuusage <percent>: Set CPU utilization threshold
     * 
     * Also automatically sets:
     * - socket_path: /tmp/myqueue_<username>.sock
     * - data_dir: ~/.myqueue/<hostname>/
     * 
     * @param argc Argument count
     * @param argv Argument values
     * @return Configured Config object
     */
    static Config fromArgs(int argc, char* argv[]);
    
    /**
     * @brief Serialize configuration to JSON string
     * @return JSON string representation
     */
    std::string toJson() const;
    
    /**
     * @brief Deserialize configuration from JSON string
     * @param json JSON string to parse
     * @return Config object
     * @throws MyQueueException if JSON is invalid
     */
    static Config fromJson(const std::string& json);
    
    /**
     * @brief Save configuration to file
     * 
     * Saves to data_dir/config.json
     */
    void save() const;
    
    /**
     * @brief Load configuration from file
     * 
     * Loads from data_dir/config.json if it exists.
     * 
     * @param data_dir Directory containing config.json
     * @return Config object (default if file doesn't exist)
     */
    static Config load(const std::string& data_dir);
    
    /**
     * @brief Check equality of two configurations
     * @param other Config to compare with
     * @return true if all fields are equal
     */
    bool operator==(const Config& other) const;
    
    /**
     * @brief Check inequality of two configurations
     * @param other Config to compare with
     * @return true if any field differs
     */
    bool operator!=(const Config& other) const {
        return !(*this == other);
    }
    
private:
    /**
     * @brief Initialize default paths based on environment
     * 
     * Sets socket_path and data_dir based on username and hostname.
     */
    void initDefaultPaths();
    
    /**
     * @brief Get current hostname
     * @return Hostname string
     */
    static std::string getHostname();
    
    /**
     * @brief Get current username
     * @return Username string
     */
    static std::string getUsername();
    
    /**
     * @brief Get user's home directory
     * @return Home directory path
     */
    static std::string getHomeDir();
};

} // namespace myqueue

#endif // MYQUEUE_CONFIG_H
