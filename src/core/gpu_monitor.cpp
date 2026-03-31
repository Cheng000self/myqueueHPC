/**
 * @file gpu_monitor.cpp
 * @brief Implementation of GPU monitoring functionality
 *
 * Implements GPU status detection by calling nvidia-smi and parsing
 * its output to determine GPU memory usage and availability.
 */

#include "myqueue/gpu_monitor.h"
#include "myqueue/errors.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <pwd.h>
#include <sstream>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>

namespace myqueue {

namespace {

struct CommandResult {
    std::string output;
    bool success = false;
};

struct GPUProcessQueryResult {
    std::vector<GPUProcessInfo> processes;
    bool success = false;
    bool degraded = false;
    std::string warning;
};

std::string trimString(const std::string& value) {
    size_t start = value.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        return "";
    }
    size_t end = value.find_last_not_of(" \t\r\n");
    return value.substr(start, end - start + 1);
}

CommandResult executeCommandWithStatus(const char* cmd) {
    FILE* pipe = popen(cmd, "r");
    if (pipe == nullptr) {
        return {};
    }

    CommandResult result;
    std::array<char, 256> buffer;
    while (fgets(buffer.data(), buffer.size(), pipe) != nullptr) {
        result.output += buffer.data();
    }

    int status = pclose(pipe);
    result.success = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    return result;
}

std::string executeCommand(const char* cmd) {
    CommandResult result = executeCommandWithStatus(cmd);
    if (!result.success) {
        return "";
    }

    return result.output;
}

std::map<std::string, int> queryGpuUuidToIndexMapFromSystem() {
    std::map<std::string, int> uuid_to_index;

    const char* cmd =
        "nvidia-smi --query-gpu=index,uuid "
        "--format=csv,noheader,nounits 2>/dev/null";

    std::string output = executeCommand(cmd);
    if (output.empty()) {
        return uuid_to_index;
    }

    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        line = trimString(line);
        if (line.empty()) {
            continue;
        }

        std::istringstream line_stream(line);
        std::string index_token;
        std::string uuid_token;
        if (!std::getline(line_stream, index_token, ',')) {
            continue;
        }
        if (!std::getline(line_stream, uuid_token, ',')) {
            continue;
        }

        try {
            uuid_to_index[trimString(uuid_token)] = std::stoi(trimString(index_token));
        } catch (const std::exception&) {
        }
    }

    return uuid_to_index;
}

std::map<int, std::string> invertGpuUuidToIndexMap(
    const std::map<std::string, int>& uuid_to_index) {
    std::map<int, std::string> index_to_uuid;
    for (const auto& [uuid, index] : uuid_to_index) {
        index_to_uuid[index] = uuid;
    }
    return index_to_uuid;
}

/// Resolve a PID's owner username via /proc/<pid>/status -> Uid -> getpwuid.
std::string resolveProcessUsername(pid_t pid) {
    std::string status_path = "/proc/" + std::to_string(pid) + "/status";
    std::ifstream status_file(status_path);
    if (!status_file.is_open()) {
        return "";
    }

    std::string line;
    uid_t uid = static_cast<uid_t>(-1);
    while (std::getline(status_file, line)) {
        // Uid line looks like: "Uid:\t1000\t1000\t1000\t1000"
        if (line.compare(0, 4, "Uid:") == 0) {
            std::istringstream iss(line.substr(4));
            unsigned long uid_val = 0;
            if (iss >> uid_val) {
                uid = static_cast<uid_t>(uid_val);
            }
            break;
        }
    }

    if (uid == static_cast<uid_t>(-1)) {
        return "";
    }

    struct passwd* pw = getpwuid(uid);
    if (pw != nullptr && pw->pw_name != nullptr) {
        return std::string(pw->pw_name);
    }

    // Fallback: return UID as string
    return std::to_string(uid);
}

bool parseIntegerToken(const std::string& token, int& value) {
    try {
        value = std::stoi(trimString(token));
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool parsePidToken(const std::string& token, pid_t& value) {
    try {
        value = static_cast<pid_t>(std::stol(trimString(token)));
        return value > 0;
    } catch (const std::exception&) {
        return false;
    }
}

std::string normalizeGpuProcessType(const std::string& raw_type) {
    std::string normalized;
    normalized.reserve(raw_type.size());
    for (char ch : raw_type) {
        normalized.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
    }

    const bool has_compute = normalized.find('C') != std::string::npos;
    const bool has_graphics = normalized.find('G') != std::string::npos;
    const bool has_mps = normalized.find('M') != std::string::npos;

    if (has_compute && has_graphics) {
        return "compute+graphics";
    }
    if (has_compute) {
        return "compute";
    }
    if (has_graphics) {
        return "graphics";
    }
    if (has_mps) {
        return "mps";
    }
    return "unknown";
}

std::string mergeGpuProcessType(const std::string& current, const std::string& incoming) {
    if (current.empty() || current == "unknown") {
        return incoming.empty() ? "unknown" : incoming;
    }
    if (incoming.empty() || incoming == "unknown" || current == incoming) {
        return current;
    }
    if (current == "compute+graphics" || incoming == "compute+graphics") {
        return "compute+graphics";
    }
    const bool has_compute =
        current.find("compute") != std::string::npos ||
        incoming.find("compute") != std::string::npos;
    const bool has_graphics =
        current.find("graphics") != std::string::npos ||
        incoming.find("graphics") != std::string::npos;
    if (has_compute && has_graphics) {
        return "compute+graphics";
    }
    return current;
}

std::string buildGpuProcessKey(const GPUProcessInfo& info) {
    if (info.device_id >= 0) {
        return std::to_string(info.device_id) + ":" + std::to_string(info.pid);
    }
    if (!info.gpu_uuid.empty()) {
        return info.gpu_uuid + ":" + std::to_string(info.pid);
    }
    return "pid:" + std::to_string(info.pid);
}

void mergeGpuProcessRecord(GPUProcessInfo& existing, const GPUProcessInfo& incoming) {
    if (existing.device_id < 0 && incoming.device_id >= 0) {
        existing.device_id = incoming.device_id;
    }
    if (existing.gpu_uuid.empty() && !incoming.gpu_uuid.empty()) {
        existing.gpu_uuid = incoming.gpu_uuid;
    }
    if (existing.username.empty() && !incoming.username.empty()) {
        existing.username = incoming.username;
    }
    existing.process_type = mergeGpuProcessType(existing.process_type, incoming.process_type);
}

std::vector<GPUProcessInfo> parseComputeProcessOutput(
    const std::string& output,
    const std::map<std::string, int>& uuid_to_index) {
    std::vector<GPUProcessInfo> processes;
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        line = trimString(line);
        if (line.empty() || line.find("No running processes found") != std::string::npos) {
            continue;
        }

        std::istringstream line_stream(line);
        std::string uuid_token;
        std::string pid_token;
        if (!std::getline(line_stream, uuid_token, ',')) {
            continue;
        }
        if (!std::getline(line_stream, pid_token, ',')) {
            continue;
        }

        GPUProcessInfo info;
        info.gpu_uuid = trimString(uuid_token);
        if (!parsePidToken(pid_token, info.pid)) {
            continue;
        }
        auto it = uuid_to_index.find(info.gpu_uuid);
        if (it != uuid_to_index.end()) {
            info.device_id = it->second;
        }
        info.process_type = "compute";
        processes.push_back(info);
    }

    return processes;
}

std::vector<GPUProcessInfo> parsePmonProcessOutput(
    const std::string& output,
    const std::map<int, std::string>& index_to_uuid) {
    std::vector<GPUProcessInfo> processes;
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        line = trimString(line);
        if (line.empty() || line[0] == '#') {
            continue;
        }

        std::istringstream line_stream(line);
        std::string gpu_token;
        std::string pid_token;
        std::string type_token;
        if (!(line_stream >> gpu_token >> pid_token >> type_token)) {
            continue;
        }

        GPUProcessInfo info;
        if (!parseIntegerToken(gpu_token, info.device_id) ||
            !parsePidToken(pid_token, info.pid)) {
            continue;
        }
        info.process_type = normalizeGpuProcessType(type_token);
        auto it = index_to_uuid.find(info.device_id);
        if (it != index_to_uuid.end()) {
            info.gpu_uuid = it->second;
        }
        processes.push_back(info);
    }

    return processes;
}

GPUProcessQueryResult queryGPUProcessesFromSystemDetailed() {
    GPUProcessQueryResult result;

    const auto uuid_to_index = queryGpuUuidToIndexMapFromSystem();
    const auto index_to_uuid = invertGpuUuidToIndexMap(uuid_to_index);

    const CommandResult compute_result = executeCommandWithStatus(
        "nvidia-smi --query-compute-apps=gpu_uuid,pid "
        "--format=csv,noheader,nounits 2>/dev/null");
    const CommandResult pmon_result =
        executeCommandWithStatus("nvidia-smi pmon -c 1 2>/dev/null");

    const bool compute_success = compute_result.success;
    const bool pmon_success = pmon_result.success;
    if (!compute_success && !pmon_success) {
        return result;
    }

    std::map<std::string, GPUProcessInfo> merged;
    auto merge_processes = [&merged](const std::vector<GPUProcessInfo>& processes) {
        for (const auto& process : processes) {
            const std::string key = buildGpuProcessKey(process);
            auto it = merged.find(key);
            if (it == merged.end()) {
                merged.emplace(key, process);
            } else {
                mergeGpuProcessRecord(it->second, process);
            }
        }
    };

    if (pmon_success) {
        merge_processes(parsePmonProcessOutput(pmon_result.output, index_to_uuid));
    }
    if (compute_success) {
        merge_processes(parseComputeProcessOutput(compute_result.output, uuid_to_index));
    }

    std::map<pid_t, std::string> username_cache;
    result.processes.reserve(merged.size());
    for (auto& [key, process] : merged) {
        (void)key;
        auto username_it = username_cache.find(process.pid);
        if (username_it == username_cache.end()) {
            username_it = username_cache.emplace(process.pid, resolveProcessUsername(process.pid)).first;
        }
        process.username = username_it->second;
        result.processes.push_back(process);
    }

    std::sort(result.processes.begin(), result.processes.end(),
              [](const GPUProcessInfo& lhs, const GPUProcessInfo& rhs) {
                  if (lhs.device_id != rhs.device_id) {
                      return lhs.device_id < rhs.device_id;
                  }
                  return lhs.pid < rhs.pid;
              });

    result.success = true;
    result.degraded = compute_success != pmon_success;
    if (result.degraded) {
        result.warning = pmon_success
            ? "nvidia-smi compute-apps query failed; using pmon GPU process view"
            : "nvidia-smi pmon query failed; falling back to compute-only GPU process view";
    }
    return result;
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
    return "memory_or_process";
}

} // namespace

GPUMonitor::GPUMonitor(const Config& config)
    : memory_threshold_mb_(config.gpu_memory_threshold_mb)
    , busy_method_(normalizeGpuBusyMethod(config.gpu_busy_method))
    , process_threshold_(config.gpu_process_threshold < 1 ? 1 : config.gpu_process_threshold)
    , total_gpus_(config.total_gpus)
    , check_duration_ms_(config.gpu_check_duration_ms)
    , check_interval_ms_(config.gpu_check_interval_ms)
    , ignored_gpu_users_(config.ignored_gpu_users) {
}

GPUMonitor::GPUMonitor(size_t memory_threshold_mb, int total_gpus)
    : memory_threshold_mb_(memory_threshold_mb)
    , busy_method_("memory_or_process")
    , process_threshold_(1)
    , total_gpus_(total_gpus)
    , check_duration_ms_(3000)
    , check_interval_ms_(500) {
}

void GPUMonitor::setMemoryThreshold(size_t threshold_mb) {
    std::lock_guard<std::mutex> lock(mutex_);
    memory_threshold_mb_ = threshold_mb;
    invalidateStatusCache();
}

void GPUMonitor::setMockMode(bool enable) {
    std::lock_guard<std::mutex> lock(mutex_);
    mock_mode_ = enable;
    invalidateStatusCache();
}

void GPUMonitor::setMockData(const std::vector<GPUInfo>& mock_data) {
    std::lock_guard<std::mutex> lock(mutex_);
    mock_data_ = mock_data;
    invalidateStatusCache();
}

void GPUMonitor::setStatusCacheTTL(int ttl_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    status_cache_ttl_ms_ = std::max(0, ttl_ms);
    invalidateStatusCache();
}

int GPUMonitor::getStatusCacheTTL() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_cache_ttl_ms_;
}

void GPUMonitor::setNvidiaSmiExecutorForTesting(
    const std::function<std::string()>& executor) {
    std::lock_guard<std::mutex> lock(mutex_);
    nvidia_smi_executor_ = executor;
    invalidateStatusCache();
}

void GPUMonitor::clearNvidiaSmiExecutorForTesting() {
    std::lock_guard<std::mutex> lock(mutex_);
    nvidia_smi_executor_ = nullptr;
    invalidateStatusCache();
}

void GPUMonitor::setGPUProcessCountProviderForTesting(
    const std::function<std::map<std::string, int>()>& provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    gpu_process_count_provider_ = provider;
    invalidateStatusCache();
}

void GPUMonitor::clearGPUProcessCountProviderForTesting() {
    std::lock_guard<std::mutex> lock(mutex_);
    gpu_process_count_provider_ = nullptr;
    invalidateStatusCache();
}

void GPUMonitor::setGPUProcessListProviderForTesting(
    const std::function<std::vector<GPUProcessInfo>()>& provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    gpu_process_list_provider_ = provider;
    invalidateStatusCache();
}

void GPUMonitor::clearGPUProcessListProviderForTesting() {
    std::lock_guard<std::mutex> lock(mutex_);
    gpu_process_list_provider_ = nullptr;
    invalidateStatusCache();
}

int GPUMonitor::getStatusQueryCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_query_count_;
}

bool GPUMonitor::isNvidiaSmiAvailable() {
    FILE* pipe = popen("nvidia-smi --query-gpu=index --format=csv,noheader,nounits 2>/dev/null", "r");
    if (pipe == nullptr) {
        return false;
    }

    std::array<char, 128> buffer;
    std::string result;
    while (fgets(buffer.data(), buffer.size(), pipe) != nullptr) {
        result += buffer.data();
    }

    int status = pclose(pipe);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 && !result.empty();
}

void GPUMonitor::setIgnoredGPUUsers(const std::unordered_set<std::string>& users) {
    std::lock_guard<std::mutex> lock(mutex_);
    ignored_gpu_users_ = users;
    invalidateStatusCache();
}

std::unordered_set<std::string> GPUMonitor::getIgnoredGPUUsers() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ignored_gpu_users_;
}

std::string GPUMonitor::executeNvidiaSmi() {
    std::function<std::string()> executor_override;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        executor_override = nvidia_smi_executor_;
    }

    if (executor_override) {
        return executor_override();
    }

    const char* cmd = "nvidia-smi --query-gpu=index,memory.used,memory.total,uuid "
                      "--format=csv,noheader,nounits 2>/dev/null";

    return executeCommand(cmd);
}

std::map<std::string, int> GPUMonitor::queryGPUProcessCounts() const {
    std::function<std::map<std::string, int>()> provider_override;
    std::function<std::vector<GPUProcessInfo>()> list_provider_override;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        provider_override = gpu_process_count_provider_;
        list_provider_override = gpu_process_list_provider_;
    }

    if (provider_override) {
        return provider_override();
    }

    std::unordered_set<std::string> ignored;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ignored = ignored_gpu_users_;
    }

    if (list_provider_override) {
        std::map<std::string, int> process_counts;
        for (const auto& process : list_provider_override()) {
            if (!process.gpu_uuid.empty()) {
                if (!process.username.empty() && ignored.count(process.username) > 0) {
                    continue;
                }
                process_counts[process.gpu_uuid]++;
            }
        }
        return process_counts;
    }

    std::map<std::string, int> filtered_counts;
    const GPUProcessQueryResult result = queryGPUProcessesFromSystemDetailed();
    if (!result.success) {
        return filtered_counts;
    }

    for (const auto& process : result.processes) {
        if (process.gpu_uuid.empty()) {
            continue;
        }
        if (!process.username.empty() && ignored.count(process.username) > 0) {
            continue;
        }
        filtered_counts[process.gpu_uuid]++;
    }

    return filtered_counts;
}

std::pair<std::vector<GPUProcessInfo>, bool> GPUMonitor::queryGPUProcessesFromSystem() const {
    const GPUProcessQueryResult result = queryGPUProcessesFromSystemDetailed();
    return {result.processes, result.success};
}

std::vector<GPUProcessInfo> GPUMonitor::queryGPUProcesses() {
    std::function<std::vector<GPUProcessInfo>()> provider_override;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        provider_override = gpu_process_list_provider_;
    }

    if (provider_override) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            last_gpu_process_query_succeeded_ = true;
            last_gpu_process_query_degraded_ = false;
            last_gpu_process_query_warning_.clear();
        }
        return provider_override();
    }

    const GPUProcessQueryResult result = queryGPUProcessesFromSystemDetailed();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_gpu_process_query_succeeded_ = result.success;
        last_gpu_process_query_degraded_ = result.degraded;
        last_gpu_process_query_warning_ = result.warning;
    }
    return result.processes;
}

bool GPUMonitor::lastGPUProcessQuerySucceeded() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_gpu_process_query_succeeded_;
}

bool GPUMonitor::lastGPUProcessQueryWasDegraded() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_gpu_process_query_degraded_;
}

std::string GPUMonitor::lastGPUProcessQueryWarning() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_gpu_process_query_warning_;
}

std::vector<GPUInfo> GPUMonitor::parseNvidiaSmiOutput(const std::string& output) {
    std::vector<GPUInfo> gpus;

    if (output.empty()) {
        return gpus;
    }

    std::map<std::string, int> process_counts = queryGPUProcessCounts();
    std::istringstream stream(output);
    std::string line;

    while (std::getline(stream, line)) {
        line = trimString(line);
        if (line.empty()) {
            continue;
        }

        GPUInfo info;

        std::istringstream line_stream(line);
        std::string token;
        int field = 0;
        std::string gpu_uuid;

        while (std::getline(line_stream, token, ',')) {
            token = trimString(token);

            try {
                switch (field) {
                    case 0:
                        info.device_id = std::stoi(token);
                        break;
                    case 1:
                        info.memory_used_mb = std::stoul(token);
                        break;
                    case 2:
                        info.memory_total_mb = std::stoul(token);
                        break;
                    case 3:
                        gpu_uuid = token;
                        break;
                }
            } catch (const std::exception&) {
                field = -1;
                break;
            }
            ++field;
        }

        if (field >= 4) {
            info.uuid = gpu_uuid;
            auto it = process_counts.find(gpu_uuid);
            info.process_count = (it != process_counts.end()) ? it->second : 0;
            info.is_busy = evaluateBusy(info.memory_used_mb, info.process_count);
            info.is_allocated = false;
            gpus.push_back(info);
        }
    }

    return gpus;
}

bool GPUMonitor::evaluateBusy(size_t memory_used_mb, int process_count) const {
    const bool memory_busy = memory_used_mb > memory_threshold_mb_;
    const bool process_busy = process_count >= process_threshold_;

    if (busy_method_ == "process_count") {
        return process_busy;
    }
    if (busy_method_ == "memory_or_process") {
        return memory_busy || process_busy;
    }

    return memory_busy;
}

std::vector<GPUInfo> GPUMonitor::applyAllocationState(
    const std::vector<GPUInfo>& gpus,
    const std::set<int>& allocated_gpus) const {
    std::vector<GPUInfo> updated = gpus;
    for (auto& gpu : updated) {
        gpu.is_allocated = allocated_gpus.count(gpu.device_id) > 0;
        gpu.is_busy = evaluateBusy(gpu.memory_used_mb, gpu.process_count) || gpu.is_allocated;
    }
    return updated;
}

std::vector<GPUInfo> GPUMonitor::queryGPUs() {
    std::set<int> allocated_gpus;
    std::vector<GPUInfo> mock_data;
    std::vector<GPUInfo> cached_gpu_status;
    bool mock_mode = false;
    int ttl_ms = 0;
    auto now = std::chrono::steady_clock::now();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        allocated_gpus = allocated_gpus_;
        mock_data = mock_data_;
        mock_mode = mock_mode_;
        ttl_ms = status_cache_ttl_ms_;

        if (!mock_mode &&
            !cached_gpu_status_.empty() &&
            ttl_ms > 0 &&
            std::chrono::duration_cast<std::chrono::milliseconds>(
                now - cached_gpu_status_time_).count() <= ttl_ms) {
            cached_gpu_status = cached_gpu_status_;
        }
    }

    if (mock_mode) {
        return applyAllocationState(mock_data, allocated_gpus);
    }

    if (!cached_gpu_status.empty()) {
        return applyAllocationState(cached_gpu_status, allocated_gpus);
    }

    std::string output = executeNvidiaSmi();
    std::vector<GPUInfo> gpus;

    if (output.empty()) {
        gpus.reserve(static_cast<size_t>(total_gpus_));
        for (int i = 0; i < total_gpus_; ++i) {
            GPUInfo info;
            info.device_id = i;
            info.memory_used_mb = memory_threshold_mb_ + 1;
            info.memory_total_mb = 0;
            info.process_count = 0;
            info.is_busy = true;
            info.is_allocated = false;
            gpus.push_back(info);
        }
    } else {
        gpus = parseNvidiaSmiOutput(output);
        for (auto& gpu : gpus) {
            gpu.is_allocated = false;
            gpu.is_busy = evaluateBusy(gpu.memory_used_mb, gpu.process_count);
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        cached_gpu_status_ = gpus;
        cached_gpu_status_time_ = std::chrono::steady_clock::now();
        status_query_count_++;
    }

    return applyAllocationState(gpus, allocated_gpus);
}

bool GPUMonitor::isGPUBusy(int device_id) {
    std::vector<GPUInfo> gpus = queryGPUs();
    for (const auto& gpu : gpus) {
        if (gpu.device_id == device_id) {
            return gpu.is_busy || gpu.is_allocated;
        }
    }

    return true;
}

std::vector<int> GPUMonitor::getAvailableGPUs() {
    std::vector<GPUInfo> gpus = queryGPUs();
    std::vector<int> available;

    for (int i = 0; i < total_gpus_; ++i) {
        bool found = false;
        bool is_available = false;

        for (const auto& gpu : gpus) {
            if (gpu.device_id == i) {
                found = true;
                is_available = !gpu.is_busy && !gpu.is_allocated;
                break;
            }
        }

        if (!found) {
            is_available = false;
        }

        if (is_available) {
            available.push_back(i);
        }
    }

    return available;
}

bool GPUMonitor::checkGPUAvailable(int device_id) {
    std::set<int> allocated_gpus;
    bool mock_mode = false;
    int check_duration_ms = 0;
    int check_interval_ms = 0;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        allocated_gpus = allocated_gpus_;
        mock_mode = mock_mode_;
        check_duration_ms = check_duration_ms_;
        check_interval_ms = check_interval_ms_;
    }

    if (allocated_gpus.count(device_id) > 0) {
        return false;
    }

    int check_count = 1;
    if (check_duration_ms > 0 && check_interval_ms > 0) {
        check_count = check_duration_ms / check_interval_ms;
        if (check_count < 1) {
            check_count = 1;
        }
    }

    for (int i = 0; i < check_count; ++i) {
        auto gpus = queryGPUs();
        bool found = false;
        for (const auto& gpu : gpus) {
            if (gpu.device_id != device_id) {
                continue;
            }

            found = true;
            if (gpu.is_busy || gpu.is_allocated) {
                return false;
            }
            break;
        }

        if (!found) {
            return false;
        }

        if (!mock_mode && i < check_count - 1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(check_interval_ms));
        }
    }

    return true;
}

void GPUMonitor::allocateGPUs(const std::vector<int>& gpu_ids) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (int id : gpu_ids) {
        allocated_gpus_.insert(id);
    }
}

void GPUMonitor::releaseGPUs(const std::vector<int>& gpu_ids) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (int id : gpu_ids) {
        allocated_gpus_.erase(id);
    }
}

std::set<int> GPUMonitor::getAllocatedGPUs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return allocated_gpus_;
}

void GPUMonitor::invalidateStatusCache() {
    cached_gpu_status_.clear();
    cached_gpu_status_time_ = std::chrono::steady_clock::time_point{};
}

} // namespace myqueue
