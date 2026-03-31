/**
 * @file gpu_monitor.h
 * @brief GPU monitoring and status detection for myqueue
 * 
 * Provides GPU status detection by calling nvidia-smi and parsing
 * its output to determine GPU memory usage and availability.
 */

#ifndef MYQUEUE_GPU_MONITOR_H
#define MYQUEUE_GPU_MONITOR_H

#include "myqueue/config.h"

#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <sys/types.h>
#include <unordered_set>
#include <vector>

namespace myqueue {

/**
 * @brief Information about a single GPU device
 * 
 * Contains GPU identification, memory usage, and availability status.
 */
struct GPUInfo {
    /// GPU device ID (0-7 typically)
    int device_id = 0;
    
    /// Current memory usage in MB
    size_t memory_used_mb = 0;
    
    /// Total memory capacity in MB
    size_t memory_total_mb = 0;

    /// Stable GPU UUID reported by nvidia-smi
    std::string uuid;

    /// Number of running processes currently using the GPU
    int process_count = 0;
    
    /// Whether GPU is busy under the configured policy or already allocated to a running task
    bool is_busy = false;
    
    /// Whether GPU is allocated to a running task
    bool is_allocated = false;
    
    /**
     * @brief Check equality of two GPUInfo objects
     * @param other GPUInfo to compare with
     * @return true if all fields are equal
     */
    bool operator==(const GPUInfo& other) const {
        return device_id == other.device_id &&
               memory_used_mb == other.memory_used_mb &&
               memory_total_mb == other.memory_total_mb &&
               uuid == other.uuid &&
               process_count == other.process_count &&
               is_busy == other.is_busy &&
               is_allocated == other.is_allocated;
    }
    
    /**
     * @brief Check inequality of two GPUInfo objects
     * @param other GPUInfo to compare with
     * @return true if any field differs
     */
    bool operator!=(const GPUInfo& other) const {
        return !(*this == other);
    }
};

/**
 * @brief A single GPU-related process reported by nvidia-smi
 */
struct GPUProcessInfo {
    int device_id = -1;
    std::string gpu_uuid;
    pid_t pid = 0;
    /// Username of the process owner (resolved from /proc/<pid>/status)
    std::string username;
    /// Process type derived from nvidia-smi, e.g. compute | graphics | compute+graphics | mps
    std::string process_type = "unknown";
};

/**
 * @brief GPU monitoring and status detection
 * 
 * Monitors GPU status by calling nvidia-smi and parsing its output.
 * Tracks which GPUs are allocated to tasks and determines availability
 * based on memory usage threshold.
 * 
 * Thread-safe: All public methods are protected by mutex.
 */
class GPUMonitor {
public:
    /**
     * @brief Construct GPUMonitor with configuration
     * @param config Configuration containing GPU memory threshold
     */
    explicit GPUMonitor(const Config& config);
    
    /**
     * @brief Construct GPUMonitor with custom threshold
     * @param memory_threshold_mb GPU memory threshold in MB (default 2000)
     * @param total_gpus Total number of GPUs in system (default 8)
     */
    explicit GPUMonitor(size_t memory_threshold_mb = 2000, int total_gpus = 8);

    /**
     * @brief Set users whose GPU processes should be ignored for busy detection
     * @param users Set of usernames to ignore (e.g. {"root", "gdm"})
     */
    void setIgnoredGPUUsers(const std::unordered_set<std::string>& users);

    /**
     * @brief Get the current set of ignored GPU users
     * @return Set of ignored usernames
     */
    std::unordered_set<std::string> getIgnoredGPUUsers() const;
    
    /**
     * @brief Query current GPU status from nvidia-smi
     * 
     * Calls nvidia-smi to get current memory and process usage for all GPUs.
     * Updates is_busy based on the configured GPU busy policy and current allocations.
     * 
     * @return Vector of GPUInfo for all detected GPUs
     */
    std::vector<GPUInfo> queryGPUs();
    
    /**
     * @brief Check if a specific GPU is busy
     * 
     * A GPU is considered busy if:
     * - It is allocated to a running task, OR
     * - Its memory usage/process count matches the configured busy policy
     * 
     * @param device_id GPU device ID to check
     * @return true if GPU is busy
     */
    bool isGPUBusy(int device_id);
    
    /**
     * @brief Get list of available GPU device IDs
     * 
     * Returns GPUs that are:
     * - Not allocated to any task
     * - Not busy under the configured memory/task-count policy
     * 
     * GPUs are returned in order (0, 1, 2, ...) as per requirement 5.9.
     * 
     * @return Vector of available GPU device IDs
     */
    std::vector<int> getAvailableGPUs();

    /**
     * @brief Query GPU-related processes currently attached to GPUs
     * @return Vector of GPU process records
     */
    std::vector<GPUProcessInfo> queryGPUProcesses();

    /**
     * @brief Check whether the most recent GPU process query succeeded
     * @return true if the last process query completed successfully
     */
    bool lastGPUProcessQuerySucceeded() const;

    /**
     * @brief Check whether the most recent GPU process query succeeded in degraded mode
     * @return true if one data source failed and another was used as fallback
     */
    bool lastGPUProcessQueryWasDegraded() const;

    /**
     * @brief Get a warning describing the most recent degraded GPU process query
     * @return Warning string, or empty when the last query was not degraded
     */
    std::string lastGPUProcessQueryWarning() const;

    /**
     * @brief Check whether a GPU remains available across the configured idle window
     * @param device_id GPU device ID to check
     * @return true if the GPU stays idle and unallocated for the full window
     */
    bool checkGPUAvailable(int device_id);
    
    /**
     * @brief Mark GPUs as allocated to a task
     * @param gpu_ids GPU device IDs to mark as allocated
     */
    void allocateGPUs(const std::vector<int>& gpu_ids);
    
    /**
     * @brief Release GPUs from allocation
     * @param gpu_ids GPU device IDs to release
     */
    void releaseGPUs(const std::vector<int>& gpu_ids);
    
    /**
     * @brief Get set of currently allocated GPU IDs
     * @return Set of allocated GPU device IDs
     */
    std::set<int> getAllocatedGPUs() const;
    
    /**
     * @brief Get the memory threshold
     * @return Memory threshold in MB
     */
    size_t getMemoryThreshold() const { return memory_threshold_mb_; }
    
    /**
     * @brief Set the memory threshold
     * @param threshold_mb New threshold in MB
     */
    void setMemoryThreshold(size_t threshold_mb);
    
    /**
     * @brief Enable or disable mock mode for testing
     * 
     * In mock mode, nvidia-smi is not called and mock data is used instead.
     * 
     * @param enable true to enable mock mode
     */
    void setMockMode(bool enable);
    
    /**
     * @brief Set mock GPU data for testing
     * @param mock_data Vector of GPUInfo to return in mock mode
     */
    void setMockData(const std::vector<GPUInfo>& mock_data);

    /**
     * @brief Set GPU idle-window check duration
     * @param duration_ms Check duration in milliseconds
     */
    void setCheckDuration(int duration_ms) { check_duration_ms_ = duration_ms; }

    /**
     * @brief Set GPU idle-window check interval
     * @param interval_ms Check interval in milliseconds
     */
    void setCheckInterval(int interval_ms) { check_interval_ms_ = interval_ms; }

    /**
     * @brief Set TTL for cached GPU status snapshots
     * @param ttl_ms Cache TTL in milliseconds
     */
    void setStatusCacheTTL(int ttl_ms);

    /**
     * @brief Get GPU status cache TTL
     * @return TTL in milliseconds
     */
    int getStatusCacheTTL() const;

    /**
     * @brief Override the nvidia-smi executor used for status polling in tests
     * @param executor Callback returning synthetic nvidia-smi output
     */
    void setNvidiaSmiExecutorForTesting(const std::function<std::string()>& executor);

    /**
     * @brief Remove the custom nvidia-smi executor used by tests
     */
    void clearNvidiaSmiExecutorForTesting();

    /**
     * @brief Override GPU process-count discovery in tests
     * @param provider Callback returning per-GPU UUID process counts
     */
    void setGPUProcessCountProviderForTesting(
        const std::function<std::map<std::string, int>()>& provider);

    /**
     * @brief Remove the custom GPU process-count provider used by tests
     */
    void clearGPUProcessCountProviderForTesting();

    /**
     * @brief Override GPU process-list discovery in tests
     * @param provider Callback returning synthetic GPU process records
     */
    void setGPUProcessListProviderForTesting(
        const std::function<std::vector<GPUProcessInfo>()>& provider);

    /**
     * @brief Remove the custom GPU process-list provider used by tests
     */
    void clearGPUProcessListProviderForTesting();

    /**
     * @brief Get how many times queryGPUs() refreshed the cache
     * @return Number of cache refreshes performed by queryGPUs()
     */
    int getStatusQueryCount() const;

    /**
     * @brief Get configured GPU count
     * @return Total GPU count
     */
    int getTotalGPUs() const { return total_gpus_; }
    
    /**
     * @brief Check if nvidia-smi is available on the system
     * @return true if nvidia-smi can be executed
     */
    static bool isNvidiaSmiAvailable();

private:
    /**
     * @brief Execute nvidia-smi and get raw output
     * @return Raw output string from nvidia-smi, empty on failure
     */
    std::string executeNvidiaSmi();
    
    /**
     * @brief Parse nvidia-smi output into GPUInfo vector
     * @param output Raw nvidia-smi output
     * @return Vector of GPUInfo parsed from output
     */
    std::vector<GPUInfo> parseNvidiaSmiOutput(const std::string& output);

    /**
     * @brief Query active process counts per GPU UUID
     * @return Map of GPU UUID to running process count
     */
    std::map<std::string, int> queryGPUProcessCounts() const;

    /**
     * @brief Query detailed GPU-related processes from the system
     * @return Pair of (GPU process records, whether the query succeeded)
     */
    std::pair<std::vector<GPUProcessInfo>, bool> queryGPUProcessesFromSystem() const;

    /**
     * @brief Evaluate whether a GPU should be marked busy under the current policy
     * @param memory_used_mb Current used memory
     * @param process_count Current running process count
     * @return true if the GPU should be treated as busy
     */
    bool evaluateBusy(size_t memory_used_mb, int process_count) const;

    /**
     * @brief Overlay allocation state onto a base GPU snapshot
     * @param gpus Base GPU status records
     * @param allocated_gpus Currently allocated GPU IDs
     * @return GPU snapshot with current allocation state applied
     */
    std::vector<GPUInfo> applyAllocationState(
        const std::vector<GPUInfo>& gpus,
        const std::set<int>& allocated_gpus) const;

    /**
     * @brief Invalidate the cached GPU status snapshot
     */
    void invalidateStatusCache();
    
    /// GPU memory threshold in MB
    size_t memory_threshold_mb_;

    /// Busy detection method for GPU status
    std::string busy_method_;

    /// Process threshold used by process-based busy methods
    int process_threshold_;
    
    /// Total number of GPUs in system
    int total_gpus_;

    /// Duration for continuous GPU availability checks
    int check_duration_ms_;

    /// Interval between GPU availability samples
    int check_interval_ms_;
    
    /// Set of GPU IDs allocated to tasks
    std::set<int> allocated_gpus_;
    
    /// Mutex for thread safety
    mutable std::mutex mutex_;
    
    /// Mock mode flag for testing
    bool mock_mode_ = false;
    
    /// Mock data for testing
    std::vector<GPUInfo> mock_data_;

    /// Optional nvidia-smi executor override used by tests
    std::function<std::string()> nvidia_smi_executor_;

    /// Optional GPU process-count provider override used by tests
    std::function<std::map<std::string, int>()> gpu_process_count_provider_;

    /// Optional GPU process-list provider override used by tests
    std::function<std::vector<GPUProcessInfo>()> gpu_process_list_provider_;

    /// Whether the most recent GPU process-list query completed successfully
    bool last_gpu_process_query_succeeded_ = true;

    /// Whether the most recent GPU process-list query completed with a degraded fallback
    bool last_gpu_process_query_degraded_ = false;

    /// Warning describing the most recent degraded GPU process query
    std::string last_gpu_process_query_warning_;

    /// Cached GPU status snapshot reused for repeated status queries
    std::vector<GPUInfo> cached_gpu_status_;

    /// Timestamp of the cached GPU status snapshot
    std::chrono::steady_clock::time_point cached_gpu_status_time_{};

    /// Cache TTL for GPU status snapshots
    int status_cache_ttl_ms_ = 1000;

    /// Number of times queryGPUs() refreshed the cache
    int status_query_count_ = 0;

    /// Users whose GPU processes should be ignored for busy detection
    std::unordered_set<std::string> ignored_gpu_users_;
};

} // namespace myqueue

#endif // MYQUEUE_GPU_MONITOR_H
