/**
 * @file cluster_server.cpp
 * @brief Central server for management-node cluster mode
 */

#include "myqueue/cluster_server.h"
#include "myqueue/base64.h"
#include "myqueue/errors.h"
#include "myqueue/protocol.h"
#include "myqueue/service_runtime.h"
#include "json.hpp"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace myqueue {

namespace {

volatile sig_atomic_t g_cluster_signal_requested = 0;

void clusterSignalHandler(int signum) {
    (void)signum;
    g_cluster_signal_requested = 1;
}

void writeServiceStatusFile(const Config& config,
                            pid_t pid,
                            bool running,
                            const std::string& detail = "") {
    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config.socket_path);
    if (runtime_paths.runtime_dir.empty()) {
        return;
    }
    if (!myqueue::createDirectoryRecursive(runtime_paths.runtime_dir, 0700)) {
        return;
    }

    nlohmann::json j;
    j["pid"] = pid;
    j["running"] = running;
    j["socket_path"] = config.socket_path;
    j["data_dir"] = config.data_dir;
    j["log_dir"] = config.log_dir;
    j["updated_at"] = currentTimestamp();
    if (!detail.empty()) {
        j["detail"] = detail;
    }

    (void)myqueue::writeFileAtomically(runtime_paths.status_file, j.dump(2));
}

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

std::string normalizeSystemLogScope(const std::string& scope) {
    if (scope == "server") {
        return "worker";
    }
    return scope;
}

std::optional<std::chrono::system_clock::time_point> parseLocalTime(
    const std::string& value) {
    if (value.empty()) {
        return std::nullopt;
    }

    std::tm tm_val = {};
    std::istringstream iss(value);
    iss >> std::get_time(&tm_val, "%Y-%m-%d %H:%M:%S");
    if (iss.fail()) {
        return std::nullopt;
    }

    time_t time_value = mktime(&tm_val);
    if (time_value == static_cast<time_t>(-1)) {
        return std::nullopt;
    }

    return std::chrono::system_clock::from_time_t(time_value);
}

std::optional<NodeResourceSnapshot> readSharedSnapshotFile(
    const ClusterConfig& cluster_config,
    const ClusterNodeConfig& node,
    std::string& error_message) {
    const std::string path = cluster_config.workerStatusFileForHost(node.hostname);

    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        error_message = "Shared status file not found";
        return std::nullopt;
    }

    const auto now = std::chrono::system_clock::now();
    const auto mtime = std::chrono::system_clock::from_time_t(st.st_mtime);
    const auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - mtime).count();
    if (age_ms > cluster_config.status_sync.shared_file.stale_after_ms) {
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

RemoteCommandExecutionResult runSshCommand(const ClusterNodeConfig& node,
                                           int connect_timeout_sec,
                                           const std::string& remote_command) {
    RemoteCommandExecutionResult result;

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
        result.raw_output = "Failed to start ssh command";
        return result;
    }

    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        result.raw_output += buffer;
    }

    int rc = pclose(pipe);
    if (rc >= 0) {
        result.exit_code = WEXITSTATUS(rc);
    }

    static const std::string kMarker = "MYQUEUE_JSON_BEGIN\n";
    std::size_t marker_pos = result.raw_output.rfind(kMarker);
    if (marker_pos != std::string::npos) {
        result.has_json = true;
        result.json_payload = result.raw_output.substr(marker_pos + kMarker.size());
        while (!result.json_payload.empty() &&
               (result.json_payload.back() == '\n' || result.json_payload.back() == '\r')) {
            result.json_payload.pop_back();
        }
    }

    return result;
}

RemoteCommandExecutionResult runStatusSyncSshCommand(
    const ClusterNodeConfig& node,
    const ClusterStatusSyncConfig::SSHConfig& ssh_config,
    const std::string& remote_command) {
    RemoteCommandExecutionResult result;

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
        result.raw_output = "Failed to start ssh command";
        return result;
    }

    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        result.raw_output += buffer;
    }

    int rc = pclose(pipe);
    if (rc >= 0 && WIFEXITED(rc)) {
        result.exit_code = WEXITSTATUS(rc);
    }

    static const std::string kMarker = "MYQUEUE_JSON_BEGIN\n";
    std::size_t marker_pos = result.raw_output.rfind(kMarker);
    if (marker_pos != std::string::npos) {
        result.has_json = true;
        result.json_payload = result.raw_output.substr(marker_pos + kMarker.size());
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

bool containsAllResources(const std::vector<int>& available,
                          const std::vector<int>& requested) {
    return std::all_of(
        requested.begin(), requested.end(),
        [&available](int resource_id) {
            return std::find(available.begin(), available.end(), resource_id) != available.end();
        });
}

struct NodeReservation {
    int reserved_cpu_slots = 0;
    int reserved_gpu_slots = 0;
    std::set<int> reserved_cpu_ids;
    std::set<int> reserved_gpu_ids;
};

struct EffectiveNodeAvailability {
    std::vector<int> available_cpus;
    std::vector<int> available_gpus;
    size_t effective_cpu_slots = 0;
    size_t effective_gpu_slots = 0;
};

std::vector<int> subtractReservedResources(const std::vector<int>& available,
                                           const std::set<int>& reserved_ids) {
    std::vector<int> filtered;
    filtered.reserve(available.size());

    for (int resource_id : available) {
        if (reserved_ids.count(resource_id) == 0) {
            filtered.push_back(resource_id);
        }
    }

    return filtered;
}

size_t saturatingSubtract(size_t value, size_t decrement) {
    return value > decrement ? value - decrement : 0;
}

bool snapshotAccountsForResourceIds(const std::vector<int>& snapshot_available,
                                    const std::vector<int>& snapshot_allocated,
                                    const std::vector<int>& expected_ids) {
    if (expected_ids.empty()) {
        return false;
    }

    return std::all_of(
        expected_ids.begin(), expected_ids.end(),
        [&snapshot_available, &snapshot_allocated](int resource_id) {
            return std::find(snapshot_allocated.begin(),
                             snapshot_allocated.end(),
                             resource_id) != snapshot_allocated.end() ||
                   std::find(snapshot_available.begin(),
                             snapshot_available.end(),
                             resource_id) == snapshot_available.end();
        });
}

void reserveRequestedResources(const Task& task, NodeReservation& reservation) {
    if (!task.specific_gpus.empty()) {
        reservation.reserved_gpu_ids.insert(task.specific_gpus.begin(), task.specific_gpus.end());
    } else if (task.ngpu > 0) {
        reservation.reserved_gpu_slots += task.ngpu;
    }

    if (!task.specific_cpus.empty()) {
        reservation.reserved_cpu_ids.insert(task.specific_cpus.begin(), task.specific_cpus.end());
    } else if (task.ncpu > 0) {
        reservation.reserved_cpu_slots += task.ncpu;
    }
}

void reserveRunningResourcesIfNeeded(const Task& task,
                                     const NodeResourceSnapshot& snapshot,
                                     NodeReservation& reservation) {
    const bool snapshot_accounts_for_gpus =
        snapshotAccountsForResourceIds(snapshot.available_gpus,
                                      snapshot.allocated_gpus,
                                      task.allocated_gpus);
    const bool snapshot_accounts_for_cpus =
        snapshotAccountsForResourceIds(snapshot.available_cpus,
                                      snapshot.allocated_cpus,
                                      task.allocated_cpus);

    if (!snapshot_accounts_for_gpus) {
        if (!task.allocated_gpus.empty()) {
            reservation.reserved_gpu_ids.insert(task.allocated_gpus.begin(),
                                                task.allocated_gpus.end());
        } else if (task.ngpu > 0) {
            reservation.reserved_gpu_slots += task.ngpu;
        }
    }

    if (!snapshot_accounts_for_cpus) {
        if (!task.allocated_cpus.empty()) {
            reservation.reserved_cpu_ids.insert(task.allocated_cpus.begin(),
                                                task.allocated_cpus.end());
        } else if (task.ncpu > 0) {
            reservation.reserved_cpu_slots += task.ncpu;
        }
    }
}

std::map<std::string, NodeReservation> buildNodeReservationsFromTasks(
    const std::vector<Task>& tasks,
    const std::map<std::string, NodeResourceSnapshot>& snapshots) {
    std::map<std::string, NodeReservation> reservations;

    for (const auto& task : tasks) {
        if (!task.isDispatched() || task.assigned_node.empty() || task.isTerminal()) {
            continue;
        }
        if (task.status == TaskStatus::PAUSED) {
            continue;
        }

        NodeReservation& reservation = reservations[task.assigned_node];

        auto snapshot_it = snapshots.find(task.assigned_node);
        const NodeResourceSnapshot* snapshot =
            snapshot_it == snapshots.end() ? nullptr : &snapshot_it->second;

        if (task.status == TaskStatus::RUNNING && snapshot != nullptr) {
            reserveRunningResourcesIfNeeded(task, *snapshot, reservation);
            continue;
        }

        reserveRequestedResources(task, reservation);
    }

    return reservations;
}

EffectiveNodeAvailability computeEffectiveAvailability(
    const NodeResourceSnapshot& snapshot,
    const NodeReservation& reservation) {
    EffectiveNodeAvailability availability;
    availability.available_cpus =
        subtractReservedResources(snapshot.available_cpus, reservation.reserved_cpu_ids);
    availability.available_gpus =
        subtractReservedResources(snapshot.available_gpus, reservation.reserved_gpu_ids);
    availability.effective_cpu_slots = saturatingSubtract(
        availability.available_cpus.size(),
        static_cast<size_t>(std::max(0, reservation.reserved_cpu_slots)));
    availability.effective_gpu_slots = saturatingSubtract(
        availability.available_gpus.size(),
        static_cast<size_t>(std::max(0, reservation.reserved_gpu_slots)));
    return availability;
}

bool snapshotCanSatisfyTask(const Task& task,
                            const ClusterNodeConfig& node,
                            const NodeResourceSnapshot& snapshot,
                            const NodeReservation& reservation) {
    if (!node.enabled || node.maintenance || !snapshot.online) {
        return false;
    }
    if (!task.preferred_node.empty() && task.preferred_node != node.name) {
        return false;
    }
    const EffectiveNodeAvailability availability =
        computeEffectiveAvailability(snapshot, reservation);

    if (task.ngpu > static_cast<int>(availability.effective_gpu_slots)) {
        return false;
    }
    if (task.ncpu > static_cast<int>(availability.effective_cpu_slots)) {
        return false;
    }
    if (!task.specific_gpus.empty() &&
        (!containsAllResources(availability.available_gpus, task.specific_gpus) ||
         availability.effective_gpu_slots < task.specific_gpus.size())) {
        return false;
    }
    if (!task.specific_cpus.empty() &&
        (!containsAllResources(availability.available_cpus, task.specific_cpus) ||
         availability.effective_cpu_slots < task.specific_cpus.size())) {
        return false;
    }
    return true;
}

void reserveTaskInReservation(const Task& task, NodeReservation& reservation) {
    reserveRequestedResources(task, reservation);
}

std::vector<const ClusterNodeConfig*> buildDispatchNodeOrder(
    const ClusterConfig& cluster_config,
    const std::map<std::string, NodeResourceSnapshot>& snapshots,
    const std::map<std::string, NodeReservation>& reservations) {
    std::vector<const ClusterNodeConfig*> ordered;

    for (const auto& node : cluster_config.nodes) {
        if (snapshots.find(node.name) == snapshots.end()) {
            continue;
        }
        ordered.push_back(&node);
    }

    std::sort(ordered.begin(), ordered.end(),
              [&snapshots, &reservations](const ClusterNodeConfig* lhs,
                                          const ClusterNodeConfig* rhs) {
                  const auto& lhs_snapshot = snapshots.at(lhs->name);
                  const auto& rhs_snapshot = snapshots.at(rhs->name);
                  auto lhs_reservation_it = reservations.find(lhs->name);
                  auto rhs_reservation_it = reservations.find(rhs->name);
                  const NodeReservation empty_reservation;
                  const NodeReservation& lhs_reservation =
                      lhs_reservation_it == reservations.end()
                          ? empty_reservation
                          : lhs_reservation_it->second;
                  const NodeReservation& rhs_reservation =
                      rhs_reservation_it == reservations.end()
                          ? empty_reservation
                          : rhs_reservation_it->second;
                  const EffectiveNodeAvailability lhs_availability =
                      computeEffectiveAvailability(lhs_snapshot, lhs_reservation);
                  const EffectiveNodeAvailability rhs_availability =
                      computeEffectiveAvailability(rhs_snapshot, rhs_reservation);

                  if (lhs_availability.effective_gpu_slots != rhs_availability.effective_gpu_slots) {
                      return lhs_availability.effective_gpu_slots >
                             rhs_availability.effective_gpu_slots;
                  }
                  if (lhs_availability.effective_cpu_slots != rhs_availability.effective_cpu_slots) {
                      return lhs_availability.effective_cpu_slots >
                             rhs_availability.effective_cpu_slots;
                  }

                  return lhs->name < rhs->name;
              });

    return ordered;
}

const ClusterNodeConfig* selectDispatchNodeFromOrder(
    const Task& task,
    const std::vector<const ClusterNodeConfig*>& node_order,
    const std::map<std::string, NodeResourceSnapshot>& snapshots,
    const std::map<std::string, NodeReservation>& reservations) {
    for (const ClusterNodeConfig* node : node_order) {
        auto snapshot_it = snapshots.find(node->name);
        if (snapshot_it == snapshots.end()) {
            continue;
        }
        auto reservation_it = reservations.find(node->name);
        const NodeReservation empty_reservation;
        const NodeReservation& reservation =
            reservation_it == reservations.end() ? empty_reservation : reservation_it->second;
        if (snapshotCanSatisfyTask(task, *node, snapshot_it->second, reservation)) {
            return node;
        }
    }

    return nullptr;
}

} // namespace

ClusterServer::ClusterServer(const Config& config,
                             const ClusterConfig& cluster_config,
                             const std::string& executable_path,
                             const std::string& cluster_config_path)
    : config_(config)
    , cluster_config_(cluster_config)
    , executable_path_(executable_path)
    , cluster_config_path_(cluster_config_path) {
    createDirectoryRecursive(config_.data_dir);
    if (config_.enable_logging && !config_.log_dir.empty()) {
        createDirectoryRecursive(config_.log_dir);
        log_manager_ = std::make_unique<LogManager>(
            config_.log_management,
            config_.log_dir,
            "central.log",
            [this](const std::string& level, const std::string& message) {
                log(level, "[LogManager] " + message);
            });
    }

    queue_ = std::make_unique<TaskQueue>(config_.data_dir);
    ipc_server_ = std::make_unique<IPCServer>(config_.socket_path);
    if (cluster_config_.control_plane.mode == "persistent_tcp" ||
        cluster_config_.control_plane.mode == "auto") {
        remote_transport_ = createPersistentRemoteTransport(cluster_config_);
    }
}

ClusterServer::~ClusterServer() {
    stop();
}

bool ClusterServer::start() {
    if (running_.exchange(true)) {
        return true;
    }

    shutdown_requested_ = false;
    g_cluster_signal_requested = 0;
    setupSignalHandlers();

    queue_->load();

    ipc_server_->start([this](MsgType type, const std::string& data) {
        return handleRequest(type, data);
    });

    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config_.socket_path);
    if (!runtime_paths.runtime_dir.empty()) {
        (void)myqueue::createDirectoryRecursive(runtime_paths.runtime_dir, 0700);
        (void)writePidFile(runtime_paths.pid_file, getpid());
        writeServiceStatusFile(config_, getpid(), true);
    }

    if (remote_transport_ && !remote_transport_->start()) {
        log("WARN", "Persistent control-plane transport failed to start");
    }

    refreshAllNodeSnapshots();

    scheduler_thread_ = std::thread(&ClusterServer::schedulingLoop, this);
    monitor_thread_ = std::thread(&ClusterServer::monitoringLoop, this);

    // Start log manager if enabled
    if (log_manager_ && config_.log_management.enabled) {
        if (log_manager_->start()) {
            log("INFO", "Log manager started for central.log");
        } else {
            log("WARN", "Failed to start log manager");
        }
    }

    log("INFO", "Central cluster server started");
    return true;
}

void ClusterServer::stop() {
    if (!running_.exchange(false)) {
        return;
    }

    shutdown_requested_ = true;

    if (ipc_server_) {
        ipc_server_->stop();
    }
    if (scheduler_thread_.joinable()) {
        scheduler_thread_.join();
    }
    if (monitor_thread_.joinable()) {
        monitor_thread_.join();
    }
    if (remote_transport_) {
        remote_transport_->stop();
    }
    if (log_manager_) {
        log_manager_->stop();
    }
    if (queue_) {
        queue_->save();
    }

    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config_.socket_path);
    writeServiceStatusFile(config_, getpid(), false, "stopped");
    (void)removeFileIfExists(runtime_paths.pid_file);
    g_cluster_signal_requested = 0;
}

bool ClusterServer::isRunning() const {
    return running_.load();
}

void ClusterServer::run() {
    if (!start()) {
        return;
    }

    while (running_.load() && !shutdown_requested_.load()) {
        if (g_cluster_signal_requested != 0) {
            shutdown_requested_ = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    stop();
}

bool ClusterServer::daemonize() {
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

std::string ClusterServer::handleRequest(MsgType type, const std::string& data) {
    switch (type) {
        case MsgType::SUBMIT:
            return handleSubmit(data);
        case MsgType::QUERY_QUEUE:
            return handleQueryQueue(false);
        case MsgType::QUERY_QUEUE_ALL:
            return handleQueryQueue(true);
        case MsgType::DELETE_TASK:
            return handleDelete(data);
        case MsgType::PAUSE_TASK:
            return handlePause(data);
        case MsgType::RESUME_TASK:
            return handleResume(data);
        case MsgType::DELETE_ALL:
            return handleDeleteAll();
        case MsgType::GET_TASK_INFO:
            return handleGetTaskInfo(data);
        case MsgType::GET_TASK_LOG:
            return handleGetTaskLog(data);
        case MsgType::GET_SYSTEM_LOG:
            return handleGetSystemLog(data);
        case MsgType::GET_RESOURCE_STATUS:
            return handleGetResourceStatus();
        case MsgType::GET_SERVICE_STATUS:
            return handleGetServiceStatus(data);
        case MsgType::SHUTDOWN:
            return handleShutdown();
        default: {
            ErrorResponse error;
            error.code = static_cast<int>(ErrorCode::IPC_PROTOCOL_ERROR);
            error.message = "Unknown message type";
            return error.toJson();
        }
    }
}

std::string ClusterServer::handleSubmit(const std::string& data) {
    auto req = SubmitRequest::fromJson(data);
    validateSubmitRequestOrThrow(req);
    log("INFO", "Submit request: script=" + req.script_path +
                ", workdir=" + req.workdir +
                ", ncpu=" + std::to_string(req.ncpu) +
                ", ngpu=" + std::to_string(req.ngpu) +
                (req.preferred_node.empty() ? "" : ", node=" + req.preferred_node));

    if (!req.preferred_node.empty()) {
        const ClusterNodeConfig* node = cluster_config_.findNodeByName(req.preferred_node);
        if (node == nullptr) {
            throw MyQueueException(ErrorCode::RESOURCE_INVALID_SPEC,
                                   "Unknown node: " + req.preferred_node);
        }
        if (!node->enabled) {
            throw MyQueueException(ErrorCode::RESOURCE_INVALID_SPEC,
                                   "Node is disabled in cluster config: " + req.preferred_node);
        }
        if (node->maintenance) {
            throw MyQueueException(ErrorCode::RESOURCE_INVALID_SPEC,
                                   "Node is in maintenance mode: " + req.preferred_node);
        }
    }

    struct stat st;
    if (stat(req.script_path.c_str(), &st) != 0) {
        throw MyQueueException(ErrorCode::TASK_SCRIPT_NOT_FOUND,
                               "Script file not found: " + req.script_path);
    }
    if (stat(req.workdir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        throw MyQueueException(ErrorCode::WORKDIR_NOT_FOUND,
                               "Working directory not found: " + req.workdir);
    }

    uint64_t id = queue_->submit(req);
    queue_->save();

    SubmitResponse response;
    response.task_id = id;
    return response.toJson();
}

std::string ClusterServer::handleQueryQueue(bool include_completed) {
    QueueResponse qr;
    auto now = std::chrono::system_clock::now();
    auto formatTime = [](const std::chrono::system_clock::time_point& tp) -> std::string {
        auto time_t_val = std::chrono::system_clock::to_time_t(tp);
        std::tm tm_val;
        localtime_r(&time_t_val, &tm_val);
        std::ostringstream oss;
        oss << std::put_time(&tm_val, "%Y-%m-%d %H:%M:%S");
        return oss.str();
    };

    auto all_tasks = queue_->getAllTasks();
    for (const auto& task : all_tasks) {
        TaskInfo info;
        info.id = task.id;
        info.status = taskStatusToString(task.status);
        info.script = task.script_path;
        info.workdir = task.workdir;
        info.cpus = task.allocated_cpus.empty() ? task.specific_cpus : task.allocated_cpus;
        info.gpus = task.allocated_gpus.empty() ? task.specific_gpus : task.allocated_gpus;
        info.exit_code = task.exit_code;
        info.preferred_node = task.preferred_node;
        info.assigned_node = task.assigned_node;
        info.remote_task_id = task.remote_task_id;
        info.last_error = task.last_error;
        info.pause_reason = task.pause_reason;
        info.auto_paused = task.auto_paused;
        info.paused_from_status = task.paused_from_status;
        info.pause_conflicting_gpus = task.pause_conflicting_gpus;
        if (task.pause_time.has_value()) {
            info.pause_time = formatTime(*task.pause_time);
        }

        if (task.start_time.has_value()) {
            auto end_time = task.end_time.has_value() ? *task.end_time : now;
            auto duration = std::chrono::duration_cast<std::chrono::seconds>(end_time - *task.start_time);
            info.duration_seconds = duration.count();
        }

        if (task.status == TaskStatus::RUNNING) {
            qr.running.push_back(info);
        } else if (task.status == TaskStatus::PENDING) {
            qr.pending.push_back(info);
        } else if (task.status == TaskStatus::PAUSED) {
            qr.paused.push_back(info);
        } else if (include_completed) {
            qr.completed.push_back(info);
        }
    }

    return qr.toJson();
}

std::string ClusterServer::handleDelete(const std::string& data) {
    DeleteResponse response;

    try {
        auto req = DeleteRequest::fromJson(data);
        std::vector<bool> results;

        for (uint64_t id : req.task_ids) {
            auto task = queue_->getTask(id);
            if (!task.has_value()) {
                results.push_back(false);
                continue;
            }

            bool remote_deleted = true;
            std::string error_message;
            bool deleted = deleteRemoteTaskIfNeeded(*task, &remote_deleted, &error_message) &&
                           queue_->deleteTask(id);
            if (!deleted && !error_message.empty()) {
                (void)recordTaskError(id, error_message);
            }
            results.push_back(deleted);
        }

        queue_->save();
        response.results = results;
        return response.toJson();
    } catch (const std::exception& e) {
        ErrorResponse err;
        err.code = static_cast<int>(ErrorCode::FILE_PARSE_ERROR);
        err.message = e.what();
        return err.toJson();
    }
}

std::string ClusterServer::handlePause(const std::string& data) {
    PauseResponse response;

    try {
        auto req = PauseRequest::fromJson(data);
        std::vector<bool> results;
        bool needs_save = false;

        for (uint64_t id : req.task_ids) {
            auto task = queue_->getTask(id);
            if (!task.has_value()) {
                results.push_back(false);
                continue;
            }

            if (task->status == TaskStatus::PAUSED) {
                results.push_back(true);
                continue;
            }

            if (!task->isDispatched() || task->assigned_node.empty()) {
                const bool paused = queue_->setTaskPaused(id, "Paused by user", false);
                results.push_back(paused);
                needs_save = needs_save || paused;
                continue;
            }

            const auto* node = cluster_config_.findNodeByName(task->assigned_node);
            if (node == nullptr) {
                results.push_back(false);
                continue;
            }

            try {
                std::string response_payload;
                bool handled_via_persistent = false;

                if (canUsePersistentControlForNode(*node)) {
                    PauseRequest pause_req;
                    pause_req.task_ids = {task->remote_task_id};

                    MsgType response_type = MsgType::ERROR;
                    std::string error_message;
                    if (requestPersistent(*node,
                                          MsgType::PAUSE_TASK,
                                          pause_req.toJson(),
                                          response_type,
                                          response_payload,
                                          error_message)) {
                        handled_via_persistent = true;
                        if (response_type == MsgType::ERROR) {
                            results.push_back(false);
                            (void)recordTaskError(id, "Remote pause failed: " + response_payload);
                            continue;
                        }

                        auto pause_resp = PauseResponse::fromJson(response_payload);
                        if (pause_resp.results.empty() || !pause_resp.results[0]) {
                            results.push_back(false);
                            (void)recordTaskError(id, "Remote pause failed");
                            continue;
                        }

                        TaskInfoRequest info_req;
                        info_req.task_id = task->remote_task_id;
                        if (!requestPersistent(*node,
                                               MsgType::GET_TASK_INFO,
                                               info_req.toJson(),
                                               response_type,
                                               response_payload,
                                               error_message) ||
                            response_type == MsgType::ERROR) {
                            results.push_back(false);
                            (void)recordTaskError(
                                id,
                                "Remote pause info failed: " +
                                (error_message.empty() ? response_payload : error_message));
                            continue;
                        }
                    } else if (cluster_config_.control_plane.mode == "persistent_tcp" ||
                               !cluster_config_.control_plane.fallback_to_ssh) {
                        results.push_back(false);
                        (void)recordTaskError(id, "Remote pause failed: " + error_message);
                        continue;
                    }
                }

                if (!handled_via_persistent) {
                    std::ostringstream remote_cmd;
                    remote_cmd << shellQuote(executable_path_) << " workerctl pause "
                               << shellQuote(std::to_string(task->remote_task_id))
                               << " --config " << shellQuote(cluster_config_path_)
                               << " --json";

                    auto result = executeRemoteCommand(*node, cluster_config_.ssh_connect_timeout_sec, remote_cmd.str());
                    if (!result.has_json) {
                        results.push_back(false);
                        (void)recordTaskError(id, "Remote pause failed: " + result.raw_output);
                        continue;
                    }
                    response_payload = result.json_payload;
                }

                auto info = TaskDetailResponse::fromJson(response_payload);
                if (!info.found) {
                    results.push_back(false);
                    (void)recordTaskError(id, "Remote pause failed: task not found");
                    continue;
                }

                const auto status = taskStatusFromString(info.status);
                const auto start_time = parseLocalTime(info.start_time);
                const auto end_time = parseLocalTime(info.end_time);
                const auto pause_time = parseLocalTime(info.pause_time);

                bool paused = queue_->syncRemoteState(id,
                                                      status,
                                                      info.pid,
                                                      info.allocated_cpus,
                                                      info.allocated_gpus,
                                                      info.exit_code,
                                                      start_time,
                                                      end_time,
                                                      info.last_error,
                                                      info.pause_reason,
                                                      info.auto_paused,
                                                      info.paused_from_status,
                                                      pause_time,
                                                      info.pause_conflicting_gpus);
                if (paused) {
                    needs_save = true;
                }
                results.push_back(paused);
            } catch (const std::exception& e) {
                results.push_back(false);
                (void)recordTaskError(id, std::string("Remote pause parse failed: ") + e.what());
            }
        }

        if (needs_save) {
            queue_->save();
        }
        response.results = results;
        return response.toJson();
    } catch (const std::exception& e) {
        ErrorResponse err;
        err.code = static_cast<int>(ErrorCode::FILE_PARSE_ERROR);
        err.message = e.what();
        return err.toJson();
    }
}

std::string ClusterServer::handleResume(const std::string& data) {
    ResumeResponse response;

    try {
        auto req = ResumeRequest::fromJson(data);
        std::vector<bool> results;
        bool needs_save = false;

        for (uint64_t id : req.task_ids) {
            auto task = queue_->getTask(id);
            if (!task.has_value() || task->status != TaskStatus::PAUSED) {
                results.push_back(false);
                continue;
            }

            if (!task->isDispatched() || task->assigned_node.empty()) {
                const bool resumed = queue_->resumeTask(id);
                results.push_back(resumed);
                needs_save = needs_save || resumed;
                continue;
            }

            const auto* node = cluster_config_.findNodeByName(task->assigned_node);
            if (node == nullptr) {
                results.push_back(false);
                continue;
            }

            try {
                std::string response_payload;
                bool handled_via_persistent = false;

                if (canUsePersistentControlForNode(*node)) {
                    ResumeRequest resume_req;
                    resume_req.task_ids = {task->remote_task_id};

                    MsgType response_type = MsgType::ERROR;
                    std::string error_message;
                    if (requestPersistent(*node,
                                          MsgType::RESUME_TASK,
                                          resume_req.toJson(),
                                          response_type,
                                          response_payload,
                                          error_message)) {
                        handled_via_persistent = true;
                        if (response_type == MsgType::ERROR) {
                            results.push_back(false);
                            (void)recordTaskError(id, "Remote resume failed: " + response_payload);
                            continue;
                        }

                        auto resume_resp = ResumeResponse::fromJson(response_payload);
                        if (resume_resp.results.empty() || !resume_resp.results[0]) {
                            results.push_back(false);
                            (void)recordTaskError(id, "Remote resume failed");
                            continue;
                        }

                        TaskInfoRequest info_req;
                        info_req.task_id = task->remote_task_id;
                        if (!requestPersistent(*node,
                                               MsgType::GET_TASK_INFO,
                                               info_req.toJson(),
                                               response_type,
                                               response_payload,
                                               error_message) ||
                            response_type == MsgType::ERROR) {
                            results.push_back(false);
                            (void)recordTaskError(
                                id,
                                "Remote resume info failed: " +
                                (error_message.empty() ? response_payload : error_message));
                            continue;
                        }
                    } else if (cluster_config_.control_plane.mode == "persistent_tcp" ||
                               !cluster_config_.control_plane.fallback_to_ssh) {
                        results.push_back(false);
                        (void)recordTaskError(id, "Remote resume failed: " + error_message);
                        continue;
                    }
                }

                if (!handled_via_persistent) {
                    std::ostringstream remote_cmd;
                    remote_cmd << shellQuote(executable_path_) << " workerctl resume "
                               << shellQuote(std::to_string(task->remote_task_id))
                               << " --config " << shellQuote(cluster_config_path_)
                               << " --json";

                    auto result = executeRemoteCommand(*node, cluster_config_.ssh_connect_timeout_sec, remote_cmd.str());
                    if (!result.has_json) {
                        results.push_back(false);
                        (void)recordTaskError(id, "Remote resume failed: " + result.raw_output);
                        continue;
                    }
                    response_payload = result.json_payload;
                }

                auto info = TaskDetailResponse::fromJson(response_payload);
                if (!info.found) {
                    results.push_back(false);
                    (void)recordTaskError(id, "Remote resume failed: task not found");
                    continue;
                }

                const auto status = taskStatusFromString(info.status);
                const auto start_time = parseLocalTime(info.start_time);
                const auto end_time = parseLocalTime(info.end_time);
                const auto pause_time = parseLocalTime(info.pause_time);

                bool resumed = queue_->syncRemoteState(id,
                                                       status,
                                                       info.pid,
                                                       info.allocated_cpus,
                                                       info.allocated_gpus,
                                                       info.exit_code,
                                                       start_time,
                                                       end_time,
                                                       info.last_error,
                                                       info.pause_reason,
                                                       info.auto_paused,
                                                       info.paused_from_status,
                                                       pause_time,
                                                       info.pause_conflicting_gpus);
                if (resumed) {
                    needs_save = true;
                }
                results.push_back(resumed);
            } catch (const std::exception& e) {
                results.push_back(false);
                (void)recordTaskError(id, std::string("Remote resume parse failed: ") + e.what());
            }
        }

        if (needs_save) {
            queue_->save();
        }
        response.results = results;
        return response.toJson();
    } catch (const std::exception& e) {
        ErrorResponse err;
        err.code = static_cast<int>(ErrorCode::FILE_PARSE_ERROR);
        err.message = e.what();
        return err.toJson();
    }
}

std::string ClusterServer::handleDeleteAll() {
    DeleteAllResponse resp;
    auto all_tasks = queue_->getAllTasks();
    std::vector<Task> non_running_tasks;
    std::vector<Task> running_tasks;
    non_running_tasks.reserve(all_tasks.size());
    running_tasks.reserve(all_tasks.size());

    for (const auto& task : all_tasks) {
        if (task.status == TaskStatus::RUNNING) {
            running_tasks.push_back(task);
        } else {
            non_running_tasks.push_back(task);
        }
    }

    auto delete_task = [&](const Task& task) {
        bool remote_deleted = true;
        std::string error_message;
        if (deleteRemoteTaskIfNeeded(task, &remote_deleted, &error_message) &&
            queue_->deleteTask(task.id)) {
            resp.deleted_count++;
            if (task.status == TaskStatus::PENDING || task.status == TaskStatus::PAUSED) {
                resp.pending_deleted++;
            } else if (task.status == TaskStatus::RUNNING) {
                resp.running_terminated++;
            } else {
                resp.completed_deleted++;
            }
        } else {
            resp.delete_failed_count++;
            resp.failed_task_ids.push_back(task.id);
            if (!remote_deleted) {
                resp.remote_delete_failures++;
            }
            if (!error_message.empty()) {
                (void)recordTaskError(task.id, error_message);
            }
        }
    };

    for (const auto& task : non_running_tasks) {
        delete_task(task);
    }
    for (const auto& task : running_tasks) {
        delete_task(task);
    }

    queue_->save();
    return resp.toJson();
}

std::string ClusterServer::handleGetTaskInfo(const std::string& data) {
    TaskDetailResponse resp;

    try {
        auto req = TaskInfoRequest::fromJson(data);
        auto task = queue_->getTask(req.task_id);
        if (!task.has_value()) {
            resp.found = false;
            resp.id = req.task_id;
            return resp.toJson();
        }

        // Opportunistically refresh remote state before responding.
        if (task->isDispatched() && !task->isTerminal()) {
            syncTaskFromRemote(*task);
            task = queue_->getTask(req.task_id);
        }

        if (!task.has_value()) {
            resp.found = false;
            resp.id = req.task_id;
            return resp.toJson();
        }

        auto formatTime = [](const std::chrono::system_clock::time_point& tp) -> std::string {
            auto time_t_val = std::chrono::system_clock::to_time_t(tp);
            std::tm tm_val;
            localtime_r(&time_t_val, &tm_val);
            std::ostringstream oss;
            oss << std::put_time(&tm_val, "%Y-%m-%d %H:%M:%S");
            return oss.str();
        };

        resp.found = true;
        resp.id = task->id;
        resp.status = taskStatusToString(task->status);
        resp.script = task->script_path;
        resp.workdir = task->workdir;
        resp.ncpu = task->ncpu;
        resp.ngpu = task->ngpu;
        resp.specific_cpus = task->specific_cpus;
        resp.specific_gpus = task->specific_gpus;
        resp.allocated_cpus = task->allocated_cpus;
        resp.allocated_gpus = task->allocated_gpus;
        resp.log_file = task->log_file;
        resp.exit_code = task->exit_code;
        resp.pid = task->pid;
        resp.preferred_node = task->preferred_node;
        resp.assigned_node = task->assigned_node;
        resp.remote_task_id = task->remote_task_id;
        resp.last_error = task->last_error;
        resp.pause_reason = task->pause_reason;
        resp.auto_paused = task->auto_paused;
        resp.paused_from_status = task->paused_from_status;
        resp.pause_conflicting_gpus = task->pause_conflicting_gpus;
        resp.submit_time = formatTime(task->submit_time);
        if (task->pause_time.has_value()) {
            resp.pause_time = formatTime(*task->pause_time);
        }
        if (task->start_time.has_value()) {
            resp.start_time = formatTime(*task->start_time);
        }
        if (task->end_time.has_value()) {
            resp.end_time = formatTime(*task->end_time);
        }
        if (task->start_time.has_value()) {
            auto end = task->end_time.has_value() ? *task->end_time : std::chrono::system_clock::now();
            resp.duration_seconds =
                std::chrono::duration_cast<std::chrono::seconds>(end - *task->start_time).count();
        }
    } catch (const std::exception&) {
        resp.found = false;
    }

    return resp.toJson();
}

std::string ClusterServer::handleGetTaskLog(const std::string& data) {
    TaskLogResponse resp;

    try {
        auto req = TaskLogRequest::fromJson(data);
        auto task = queue_->getTask(req.task_id);
        if (!task.has_value()) {
            resp.found = false;
            resp.task_id = req.task_id;
            resp.error = "Task not found";
            return resp.toJson();
        }

        if (!task->isDispatched() || task->assigned_node.empty()) {
            resp.found = false;
            resp.task_id = task->id;
            resp.error = "Task has not been dispatched to a worker";
            return resp.toJson();
        }

        const auto* node = cluster_config_.findNodeByName(task->assigned_node);
        if (node == nullptr) {
            resp.found = false;
            resp.task_id = task->id;
            resp.error = "Assigned node not found in cluster config";
            return resp.toJson();
        }

        if (canUsePersistentControlForNode(*node)) {
            TaskLogRequest log_req;
            log_req.task_id = task->remote_task_id;
            log_req.tail_lines = req.tail_lines;

            MsgType response_type = MsgType::ERROR;
            std::string response_payload;
            std::string error_message;
            if (requestPersistent(*node,
                                  MsgType::GET_TASK_LOG,
                                  log_req.toJson(),
                                  response_type,
                                  response_payload,
                                  error_message)) {
                if (response_type == MsgType::ERROR) {
                    resp.found = false;
                    resp.task_id = task->id;
                    resp.error = "Failed to fetch remote log: " + response_payload;
                    return resp.toJson();
                }
                return response_payload;
            }

            if (cluster_config_.control_plane.mode == "persistent_tcp" ||
                !cluster_config_.control_plane.fallback_to_ssh) {
                resp.found = false;
                resp.task_id = task->id;
                resp.error = "Failed to fetch remote log: " + error_message;
                return resp.toJson();
            }
        }

        std::ostringstream remote_cmd;
        remote_cmd << shellQuote(executable_path_) << " workerctl log "
                   << shellQuote(std::to_string(task->remote_task_id))
                   << " --config " << shellQuote(cluster_config_path_);
        if (req.tail_lines > 0) {
            remote_cmd << " --tail " << req.tail_lines;
        }
        remote_cmd << " --json";

        auto result = executeRemoteCommand(*node, cluster_config_.ssh_connect_timeout_sec, remote_cmd.str());
        if (!result.has_json) {
            resp.found = false;
            resp.task_id = task->id;
            resp.error = "Failed to fetch remote log: " + result.raw_output;
            return resp.toJson();
        }

        return result.json_payload;
    } catch (const std::exception& e) {
        resp.found = false;
        resp.error = e.what();
        return resp.toJson();
    }
}

std::string ClusterServer::handleGetSystemLog(const std::string& data) {
    SystemLogResponse resp;

    try {
        const SystemLogRequest req = SystemLogRequest::fromJson(data);
        const std::string scope = normalizeSystemLogScope(req.scope);

        if (scope == "central") {
            if (!config_.enable_logging || config_.log_dir.empty() || !log_manager_) {
                resp.error = "System logging is not enabled on central";
                return resp.toJson();
            }

            const SystemLogReadResult read_result =
                log_manager_->readSystemLog(req.tail_lines, req.include_archives);
            resp.found = read_result.found;
            resp.log_path = read_result.log_path;
            resp.content = read_result.content;
            resp.source = "local_file";
            resp.archived = read_result.archived;
            resp.error = read_result.error;
            return resp.toJson();
        }

        if (scope != "worker") {
            resp.error = "Unsupported system log scope: " + req.scope;
            return resp.toJson();
        }

        if (req.node_name.empty()) {
            resp.error = "Worker system log requests require node_name";
            return resp.toJson();
        }

        const ClusterNodeConfig* node = cluster_config_.findNodeByName(req.node_name);
        if (node == nullptr) {
            resp.error = "Worker node not found in cluster config: " + req.node_name;
            return resp.toJson();
        }

        SystemLogRequest remote_req;
        remote_req.scope = "server";
        remote_req.tail_lines = req.tail_lines;
        remote_req.include_archives = req.include_archives;

        if (canUsePersistentControlForNode(*node)) {
            MsgType response_type = MsgType::ERROR;
            std::string response_payload;
            std::string error_message;
            if (requestPersistent(*node,
                                  MsgType::GET_SYSTEM_LOG,
                                  remote_req.toJson(),
                                  response_type,
                                  response_payload,
                                  error_message)) {
                if (response_type == MsgType::ERROR) {
                    const std::string parsed_error = extractJsonErrorMessage(response_payload);
                    resp.error = "Failed to fetch remote system log: " +
                                 (parsed_error.empty() ? response_payload : parsed_error);
                    return resp.toJson();
                }

                SystemLogResponse remote_resp = SystemLogResponse::fromJson(response_payload);
                remote_resp.source = "persistent_tcp";
                return remote_resp.toJson();
            }

            if (cluster_config_.control_plane.mode == "persistent_tcp" ||
                !cluster_config_.control_plane.fallback_to_ssh) {
                resp.error = "Failed to fetch remote system log: " + error_message;
                return resp.toJson();
            }
        }

        std::ostringstream remote_cmd;
        remote_cmd << shellQuote(executable_path_) << " workerctl log "
                   << "--system server "
                   << "--config " << shellQuote(cluster_config_path_);
        if (req.tail_lines > 0) {
            remote_cmd << " --tail " << req.tail_lines;
        }
        if (!req.include_archives) {
            remote_cmd << " --active-only";
        }
        remote_cmd << " --json";

        auto result = executeRemoteCommand(*node,
                                           cluster_config_.ssh_connect_timeout_sec,
                                           remote_cmd.str());
        if (!result.has_json) {
            resp.error = "Failed to fetch remote system log: " + result.raw_output;
            return resp.toJson();
        }

        SystemLogResponse remote_resp = SystemLogResponse::fromJson(result.json_payload);
        remote_resp.source = "ssh_fallback";
        return remote_resp.toJson();
    } catch (const std::exception& e) {
        resp.found = false;
        resp.error = e.what();
        return resp.toJson();
    }
}

std::string ClusterServer::handleGetResourceStatus() {
    ResourceStatusResponse resp;
    resp.mode = "central";

    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    for (const auto& [name, snapshot] : node_snapshots_) {
        (void)name;
        resp.nodes.push_back(snapshot);
    }
    return resp.toJson();
}

std::string ClusterServer::handleGetServiceStatus(const std::string& data) {
    ServiceStatusQueryRequest query;
    if (!data.empty()) {
        try {
            query = ServiceStatusQueryRequest::fromJson(data);
        } catch (const std::exception& e) {
            ErrorResponse err;
            err.code = static_cast<int>(ErrorCode::FILE_PARSE_ERROR);
            err.message = e.what();
            return err.toJson();
        }
    }

    const std::string effective_mode =
        (query.control_plane_mode == "ssh" ||
         query.control_plane_mode == "persistent_tcp" ||
         query.control_plane_mode == "auto")
        ? query.control_plane_mode
        : cluster_config_.control_plane.mode;
    const bool prefer_persistent =
        effective_mode == "persistent_tcp" || effective_mode == "auto";
    const bool allow_ssh_fallback =
        (effective_mode == "ssh")
            ? true
            : (query.control_plane_mode.empty()
                ? cluster_config_.control_plane.fallback_to_ssh
                : query.fallback_to_ssh);
    const auto now = std::chrono::system_clock::now();
    const auto stale_after = std::chrono::milliseconds(
        std::max(3000, cluster_config_.control_plane.heartbeat_interval_ms * 3));

    auto finalize_status = [](ServiceStatusResponse& status,
                              const ClusterNodeConfig& node) {
        if (status.node_name.empty()) {
            status.node_name = node.name;
        }
        if (status.hostname.empty()) {
            status.hostname = node.hostname;
        }
        if (status.role.empty()) {
            status.role = "worker";
        }
    };

    auto build_node_status = [&](const ClusterNodeConfig& node,
                                 const ServiceStatusResponse& status,
                                 const std::string& query_source,
                                 bool stale,
                                 const std::string& transport_error) {
        ClusterNodeServiceStatus node_status;
        node_status.node_name = node.name;
        node_status.hostname = node.hostname;
        node_status.query_source = query_source;
        node_status.stale = stale;
        node_status.transport_error = transport_error;
        node_status.status = status;
        finalize_status(node_status.status, node);
        return node_status;
    };

    ClusterServiceStatusResponse response;
    response.mode = "central";
    response.updated_at = currentTimestamp();

    for (const auto& node : cluster_config_.nodes) {
        if (!node.enabled) {
            response.nodes.push_back(buildUnavailableNodeServiceStatus(
                node,
                "unavailable",
                "Node disabled in cluster config"));
            continue;
        }

        const bool persistent_capable =
            prefer_persistent &&
            remote_transport_ != nullptr &&
            node.control_enabled &&
            cluster_config_.controlPortForNode(node) > 0;

        std::optional<ServiceStatusResponse> cached_status;
        bool heartbeat_stale = false;
        if (persistent_capable) {
            cached_status = remote_transport_->getCachedServiceStatus(node.name);
            auto heartbeat = remote_transport_->getLastHeartbeat(node.name);
            if (heartbeat.has_value() &&
                std::chrono::duration_cast<std::chrono::milliseconds>(now - *heartbeat) > stale_after) {
                heartbeat_stale = true;
            }
        }

        if (persistent_capable && cached_status.has_value() && !heartbeat_stale) {
            response.nodes.push_back(build_node_status(
                node,
                *cached_status,
                "persistent_tcp",
                false,
                ""));
            continue;
        }

        if (persistent_capable && !heartbeat_stale) {
            MsgType response_type = MsgType::ERROR;
            std::string response_payload;
            std::string error_message;
            if (requestPersistent(node,
                                  MsgType::GET_SERVICE_STATUS,
                                  "{}",
                                  response_type,
                                  response_payload,
                                  error_message)) {
                if (response_type != MsgType::ERROR) {
                    try {
                        auto status = ServiceStatusResponse::fromJson(response_payload);
                        response.nodes.push_back(build_node_status(
                            node,
                            status,
                            "persistent_tcp",
                            false,
                            ""));
                        continue;
                    } catch (const std::exception& e) {
                        error_message = e.what();
                    }
                } else {
                    const std::string parsed_error = extractJsonErrorMessage(response_payload);
                    error_message = parsed_error.empty() ? response_payload : parsed_error;
                }
            }

            if (!allow_ssh_fallback) {
                response.nodes.push_back(buildUnavailableNodeServiceStatus(
                    node,
                    "unavailable",
                    error_message.empty()
                        ? "Persistent control-plane service-status query failed"
                        : error_message));
                continue;
            }
        } else if (prefer_persistent && !allow_ssh_fallback) {
            if (cached_status.has_value()) {
                response.nodes.push_back(build_node_status(
                    node,
                    *cached_status,
                    "stale_cache",
                    true,
                    heartbeat_stale
                        ? "Persistent control-plane heartbeat stale"
                        : "Persistent control-plane session unavailable"));
            } else {
                std::string error_message = "Persistent control plane not available for node";
                if (!node.control_enabled || cluster_config_.controlPortForNode(node) <= 0) {
                    error_message = "Persistent control plane disabled for node";
                } else if (remote_transport_ == nullptr) {
                    error_message = "Persistent control plane is not enabled on the central server";
                }
                response.nodes.push_back(buildUnavailableNodeServiceStatus(
                    node,
                    "unavailable",
                    error_message));
            }
            continue;
        }

        std::ostringstream remote_cmd;
        remote_cmd << shellQuote(executable_path_) << " workerctl status "
                   << "--config " << shellQuote(cluster_config_path_)
                   << " --json";
        auto ssh_result = executeRemoteCommand(
            node,
            cluster_config_.ssh_connect_timeout_sec,
            remote_cmd.str());
        if (ssh_result.has_json) {
            try {
                auto status = ServiceStatusResponse::fromJson(ssh_result.json_payload);
                response.nodes.push_back(build_node_status(
                    node,
                    status,
                    "ssh_fallback",
                    false,
                    ""));
                continue;
            } catch (const std::exception& e) {
                ssh_result.raw_output = e.what();
            }
        }

        if (cached_status.has_value()) {
            response.nodes.push_back(build_node_status(
                node,
                *cached_status,
                "stale_cache",
                true,
                heartbeat_stale
                    ? "Persistent control-plane heartbeat stale"
                    : (ssh_result.raw_output.empty()
                        ? "SSH service-status query failed"
                        : ssh_result.raw_output)));
            continue;
        }

        response.nodes.push_back(buildUnavailableNodeServiceStatus(
            node,
            "unavailable",
            ssh_result.raw_output.empty()
                ? "Worker status query failed"
                : ssh_result.raw_output));
    }

    return response.toJson();
}

std::string ClusterServer::handleShutdown() {
    nlohmann::json response;
    response["success"] = true;
    response["message"] = "Central server shutting down";
    shutdown_requested_ = true;
    return response.dump();
}

void ClusterServer::schedulingLoop() {
    while (running_.load()) {
        (void)dispatchPendingTasksOnce();

        std::this_thread::sleep_for(
            std::chrono::milliseconds(cluster_config_.dispatch_interval_ms));
    }
}

bool ClusterServer::dispatchPendingTasksOnce() {
    auto pending = queue_->getDispatchableTasks();
    if (pending.empty()) {
        return false;
    }

    // In control-plane push mode, snapshots live in the transport cache and can
    // arrive between monitoring ticks. Refresh before each dispatch round so a
    // batch does not get packed using stale/incomplete node headroom.
    bool snapshots_empty = false;
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        snapshots_empty = node_snapshots_.empty();
    }

    if ((controlPlaneEnabled() &&
         cluster_config_.status_sync.mode == "control_plane_push" &&
         remote_transport_ != nullptr) ||
        snapshots_empty) {
        refreshAllNodeSnapshots();
    }

    std::map<std::string, NodeResourceSnapshot> working_snapshots;
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        working_snapshots = node_snapshots_;
    }

    std::map<std::string, NodeReservation> working_reservations =
        buildNodeReservationsFromTasks(queue_->getActiveDispatchedTasks(), working_snapshots);
    const auto node_order =
        buildDispatchNodeOrder(cluster_config_, working_snapshots, working_reservations);
    bool dispatched_any = false;

    for (const auto& task : pending) {
        const ClusterNodeConfig* node =
            selectDispatchNodeFromOrder(task, node_order, working_snapshots, working_reservations);
        if (node == nullptr) {
            (void)recordTaskError(task.id,
                                  "No eligible cluster node currently satisfies the request");
            continue;
        }

        NodeReservation reservation_before = working_reservations[node->name];
        reserveTaskInReservation(task, working_reservations[node->name]);

        if (dispatchPendingTaskToNode(task, *node)) {
            dispatched_any = true;
            continue;
        }

        working_reservations[node->name] = std::move(reservation_before);
    }

    return dispatched_any;
}

void ClusterServer::monitoringLoop() {
    while (running_.load()) {
        refreshAllNodeSnapshots();

        auto tasks = queue_->getActiveDispatchedTasks();
        for (const auto& task : tasks) {
            (void)syncTaskFromRemote(task);
        }

        std::this_thread::sleep_for(
            std::chrono::milliseconds(cluster_config_.monitor_interval_ms));
    }
}

void ClusterServer::refreshAllNodeSnapshots() {
    std::map<std::string, NodeResourceSnapshot> updated;

    auto refreshSnapshotViaSsh = [&](const ClusterNodeConfig& node,
                                     NodeResourceSnapshot& snapshot) -> bool {
        std::ostringstream remote_cmd;
        remote_cmd << shellQuote(executable_path_) << " workerctl resources "
                   << "--config " << shellQuote(cluster_config_path_) << " --json";
        auto result =
            runStatusSyncSshCommand(node, cluster_config_.status_sync.ssh, remote_cmd.str());

        if (!result.has_json) {
            snapshot.online = false;
            if (result.exit_code == 124) {
                snapshot.error = "SSH status query timed out";
            } else {
                snapshot.error = result.raw_output.empty() ? "Worker unreachable" : result.raw_output;
            }
            return false;
        }

        auto resp = ResourceStatusResponse::fromJson(result.json_payload);
        if (resp.nodes.empty()) {
            snapshot.online = false;
            const std::string json_error = extractJsonErrorMessage(result.json_payload);
            snapshot.error = json_error.empty()
                ? "Worker returned empty resource snapshot"
                : json_error;
            return false;
        }

        snapshot = resp.nodes.front();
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
        return true;
    };

    if (controlPlaneEnabled() &&
        cluster_config_.status_sync.mode == "control_plane_push" &&
        remote_transport_) {
        const auto cached_snapshots = remote_transport_->getCachedSnapshots();
        const auto now = std::chrono::system_clock::now();
        const auto stale_after = std::chrono::milliseconds(
            std::max(3000, cluster_config_.control_plane.heartbeat_interval_ms * 3));

        for (const auto& node : cluster_config_.nodes) {
            NodeResourceSnapshot snapshot;
            snapshot.node_name = node.name;
            snapshot.hostname = node.hostname;
            snapshot.maintenance = node.maintenance;
            snapshot.total_cpus = node.total_cpus;
            snapshot.total_gpus = cluster_config_.totalGpusForNode(node);
            snapshot.driver_version = node.driver_version;
            snapshot.cuda_version = node.cuda_version;
            snapshot.updated_at = getTimestamp();

            if (!node.enabled) {
                snapshot.online = false;
                snapshot.error = "Node disabled in cluster config";
                updated[node.name] = snapshot;
                continue;
            }

            const auto heartbeat = remote_transport_->getLastHeartbeat(node.name);
            if (heartbeat.has_value() &&
                std::chrono::duration_cast<std::chrono::milliseconds>(now - *heartbeat) > stale_after) {
                if (!cluster_config_.control_plane.fallback_to_ssh ||
                    !refreshSnapshotViaSsh(node, snapshot)) {
                    snapshot.online = false;
                    snapshot.error = "Persistent control-plane heartbeat stale";
                }
                updated[node.name] = snapshot;
                continue;
            }

            auto cache_it = cached_snapshots.find(node.name);
            if (cache_it != cached_snapshots.end()) {
                snapshot = cache_it->second;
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
            } else if (remote_transport_->isNodeConnected(node.name)) {
                if (!cluster_config_.control_plane.fallback_to_ssh ||
                    !refreshSnapshotViaSsh(node, snapshot)) {
                    snapshot.online = false;
                    snapshot.error = "Waiting for initial control-plane snapshot";
                }
            } else {
                if (!cluster_config_.control_plane.fallback_to_ssh ||
                    !refreshSnapshotViaSsh(node, snapshot)) {
                    snapshot.online = false;
                    snapshot.error = remote_transport_->getLastError(node.name);
                    if (snapshot.error.empty()) {
                        snapshot.error = "Worker control-plane session unavailable";
                    }
                }
            }

            updated[node.name] = snapshot;
        }

        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        node_snapshots_ = std::move(updated);
        return;
    }

    for (const auto& node : cluster_config_.nodes) {
        NodeResourceSnapshot snapshot;
        snapshot.node_name = node.name;
        snapshot.hostname = node.hostname;
        snapshot.maintenance = node.maintenance;
        snapshot.total_cpus = node.total_cpus;
        snapshot.total_gpus = cluster_config_.totalGpusForNode(node);
        snapshot.driver_version = node.driver_version;
        snapshot.cuda_version = node.cuda_version;
        snapshot.updated_at = getTimestamp();

        if (!node.enabled) {
            snapshot.online = false;
            snapshot.error = "Node disabled in cluster config";
            updated[node.name] = snapshot;
            continue;
        }

        try {
            if (cluster_config_.status_sync.mode == "shared_file") {
                std::string error_message;
                auto shared_snapshot = readSharedSnapshotFile(cluster_config_, node, error_message);
                if (shared_snapshot.has_value()) {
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
                } else {
                    snapshot.online = false;
                    snapshot.error = error_message;
                }
            } else {
                if (!refreshSnapshotViaSsh(node, snapshot)) {
                    updated[node.name] = snapshot;
                    if (!cluster_config_.status_sync.ssh.continue_on_error) {
                        break;
                    }
                    continue;
                }
            }

            if (snapshot.online) {
                snapshot.node_name = node.name;
                snapshot.maintenance = node.maintenance;
                if (snapshot.driver_version.empty()) {
                    snapshot.driver_version = node.driver_version;
                }
                if (snapshot.cuda_version.empty()) {
                    snapshot.cuda_version = node.cuda_version;
                }
            }
        } catch (const std::exception& e) {
            snapshot.online = false;
            snapshot.error = e.what();
        }

        updated[node.name] = snapshot;
    }

    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    node_snapshots_ = std::move(updated);
}

bool ClusterServer::dispatchPendingTask(const Task& task) {
    std::map<std::string, NodeResourceSnapshot> working_snapshots;
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        working_snapshots = node_snapshots_;
    }

    const std::map<std::string, NodeReservation> reservations =
        buildNodeReservationsFromTasks(queue_->getActiveDispatchedTasks(), working_snapshots);
    const auto node_order =
        buildDispatchNodeOrder(cluster_config_, working_snapshots, reservations);
    const ClusterNodeConfig* node =
        selectDispatchNodeFromOrder(task, node_order, working_snapshots, reservations);
    if (node == nullptr) {
        (void)recordTaskError(task.id, "No eligible cluster node currently satisfies the request");
        return false;
    }

    return dispatchPendingTaskToNode(task, *node);
}

bool ClusterServer::dispatchPendingTaskToNode(const Task& task, const ClusterNodeConfig& node) {
    SubmitRequest req;
    req.script_path = task.script_path;
    req.workdir = task.workdir;
    req.ncpu = task.ncpu;
    req.ngpu = task.ngpu;
    req.specific_cpus = task.specific_cpus;
    req.specific_gpus = task.specific_gpus;
    req.log_file = task.log_file;
    std::string response_payload;
    bool handled_via_persistent = false;

    if (canUsePersistentControlForNode(node)) {
        MsgType response_type = MsgType::ERROR;
        std::string error_message;
        if (requestPersistent(node,
                              MsgType::SUBMIT,
                              req.toJson(),
                              response_type,
                              response_payload,
                              error_message)) {
            handled_via_persistent = true;
            if (response_type == MsgType::ERROR) {
                log("WARN", "Persistent dispatch failed for task " +
                            std::to_string(task.id) + " on " + node.name +
                            ": " + response_payload);
                (void)recordTaskError(task.id, "Dispatch failed: " + response_payload);
                return false;
            }
        } else if (cluster_config_.control_plane.mode == "persistent_tcp" ||
                   !cluster_config_.control_plane.fallback_to_ssh) {
            log("WARN", "Persistent dispatch transport failed for task " +
                        std::to_string(task.id) + " on " + node.name +
                        ": " + error_message);
            (void)recordTaskError(task.id, "Dispatch failed: " + error_message);
            return false;
        }
    }

    if (!handled_via_persistent) {
        std::string payload_b64 = base64Encode(req.toJson());

        std::ostringstream remote_cmd;
        remote_cmd << shellQuote(executable_path_) << " workerctl submit "
                   << "--config " << shellQuote(cluster_config_path_)
                   << " --payload-b64 " << shellQuote(payload_b64)
                   << " --json";

        auto result = executeRemoteCommand(node, cluster_config_.ssh_connect_timeout_sec, remote_cmd.str());
        if (!result.has_json) {
            log("WARN", "Dispatch failed for task " + std::to_string(task.id) +
                        " on " + node.name + ": " + result.raw_output);
            (void)recordTaskError(task.id, "Dispatch failed: " + result.raw_output);
            return false;
        }
        response_payload = result.json_payload;
    }

    try {
        auto submit = SubmitResponse::fromJson(response_payload);
        if (!queue_->setTaskDispatched(task.id, node.name, submit.task_id)) {
            (void)recordTaskError(task.id, "Failed to mark task as dispatched locally");
            return false;
        }
        queue_->save();
        log("INFO", "Dispatched task " + std::to_string(task.id) + " to " +
                    node.name + " as remote task " + std::to_string(submit.task_id));
        auto dispatched_task = queue_->getTask(task.id);
        if (!dispatched_task.has_value()) {
            (void)recordTaskError(task.id, "Task disappeared after dispatch");
            return false;
        }

        // A successful remote submit already consumes node headroom even when the
        // worker has not yet transitioned the task to RUNNING. Treat the dispatch
        // itself as success and perform the initial sync on a best-effort basis;
        // otherwise the caller rolls back the in-round reservation and can
        // over-pack the same node with more pending-dispatched tasks.
        (void)syncTaskFromRemote(*dispatched_task);
        return true;
    } catch (const std::exception& e) {
        (void)recordTaskError(task.id, std::string("Invalid remote submit response: ") + e.what());
        return false;
    }
}

void ClusterServer::setNodeSnapshotsForTesting(
    const std::map<std::string, NodeResourceSnapshot>& snapshots) {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    node_snapshots_ = snapshots;
}

bool ClusterServer::syncTaskFromRemote(const Task& task) {
    const auto* node = cluster_config_.findNodeByName(task.assigned_node);
    if (node == nullptr) {
        (void)recordTaskError(task.id, "Assigned node missing from cluster config");
        return false;
    }

    try {
        TaskDetailResponse info;
        bool have_info = false;

        if (canUsePersistentControlForNode(*node) && remote_transport_) {
            auto cached = remote_transport_->getCachedTaskInfo(task.assigned_node,
                                                               task.remote_task_id);
            if (cached.has_value()) {
                info = *cached;
                have_info = true;
            }

            if (!have_info) {
                TaskInfoRequest req;
                req.task_id = task.remote_task_id;

                MsgType response_type = MsgType::ERROR;
                std::string response_payload;
                std::string error_message;
                if (requestPersistent(*node,
                                      MsgType::GET_TASK_INFO,
                                      req.toJson(),
                                      response_type,
                                      response_payload,
                                      error_message)) {
                    if (response_type == MsgType::ERROR) {
                        log("WARN", "Persistent remote info failed for task " +
                                    std::to_string(task.id) + " on " + task.assigned_node +
                                    ": " + response_payload);
                        (void)recordTaskError(task.id, "Remote info failed: " + response_payload);
                        return false;
                    }
                    info = TaskDetailResponse::fromJson(response_payload);
                    have_info = true;
                } else if (cluster_config_.control_plane.mode == "persistent_tcp" ||
                           !cluster_config_.control_plane.fallback_to_ssh) {
                    log("WARN", "Persistent remote info transport failed for task " +
                                std::to_string(task.id) + " on " + task.assigned_node +
                                ": " + error_message);
                    (void)recordTaskError(task.id, "Remote info failed: " + error_message);
                    return false;
                }
            }
        }

        if (!have_info) {
            std::ostringstream remote_cmd;
            remote_cmd << shellQuote(executable_path_) << " workerctl info "
                       << shellQuote(std::to_string(task.remote_task_id))
                       << " --config " << shellQuote(cluster_config_path_)
                       << " --json";

            auto result = executeRemoteCommand(*node, cluster_config_.ssh_connect_timeout_sec, remote_cmd.str());
            if (!result.has_json) {
                log("WARN", "Remote info failed for task " + std::to_string(task.id) +
                            " on " + task.assigned_node + ": " + result.raw_output);
                (void)recordTaskError(task.id, "Remote info failed: " + result.raw_output);
                return false;
            }
            info = TaskDetailResponse::fromJson(result.json_payload);
        }

        if (!info.found) {
            log("WARN", "Remote task " + std::to_string(task.remote_task_id) +
                        " not found on node " + task.assigned_node);
            if (task.last_error == "Remote task not found") {
                const std::optional<std::chrono::system_clock::time_point> end_time =
                    std::chrono::system_clock::now();
                if (queue_->syncRemoteState(task.id,
                                            TaskStatus::FAILED,
                                            0,
                                            {},
                                            {},
                                            1,
                                            task.start_time,
                                            end_time,
                                            "Remote task not found",
                                            "",
                                            false,
                                            "",
                                            std::nullopt)) {
                    queue_->save();
                    return true;
                }
                return false;
            }
            return recordTaskError(task.id, "Remote task not found");
        }

        auto status = taskStatusFromString(info.status);
        auto start_time = parseLocalTime(info.start_time);
        auto end_time = parseLocalTime(info.end_time);
        auto pause_time = parseLocalTime(info.pause_time);

        const bool state_changed =
            task.status != status ||
            task.pid != info.pid ||
            task.allocated_cpus != info.allocated_cpus ||
            task.allocated_gpus != info.allocated_gpus ||
            task.exit_code != info.exit_code ||
            task.last_error != info.last_error ||
            task.pause_reason != info.pause_reason ||
            task.auto_paused != info.auto_paused ||
            task.paused_from_status != info.paused_from_status ||
            task.pause_conflicting_gpus != info.pause_conflicting_gpus ||
            task.start_time != start_time ||
            task.end_time != end_time ||
            task.pause_time != pause_time;

        if (!state_changed) {
            return false;
        }

        if (queue_->syncRemoteState(task.id,
                                    status,
                                    info.pid,
                                    info.allocated_cpus,
                                    info.allocated_gpus,
                                    info.exit_code,
                                    start_time,
                                    end_time,
                                    info.last_error,
                                    info.pause_reason,
                                    info.auto_paused,
                                    info.paused_from_status,
                                    pause_time,
                                    info.pause_conflicting_gpus)) {
            queue_->save();
            return true;
        }
        return false;
    } catch (const std::exception& e) {
        (void)recordTaskError(task.id, std::string("Failed to parse remote task info: ") + e.what());
        return false;
    }
}

RemoteCommandExecutionResult ClusterServer::executeRemoteCommand(
    const ClusterNodeConfig& node,
    int connect_timeout_sec,
    const std::string& remote_command) const {
    return runSshCommand(node, connect_timeout_sec, remote_command);
}

bool ClusterServer::controlPlaneEnabled() const {
    return remote_transport_ != nullptr &&
           (cluster_config_.control_plane.mode == "persistent_tcp" ||
            cluster_config_.control_plane.mode == "auto");
}

bool ClusterServer::canUsePersistentControlForNode(const ClusterNodeConfig& node) const {
    return controlPlaneEnabled() &&
           node.control_enabled &&
           cluster_config_.controlPortForNode(node) > 0;
}

bool ClusterServer::requestPersistent(const ClusterNodeConfig& node,
                                      MsgType request_type,
                                      const std::string& request_payload,
                                      MsgType& response_type,
                                      std::string& response_payload,
                                      std::string& error_message) {
    if (!canUsePersistentControlForNode(node) || !remote_transport_) {
        error_message = "Persistent control plane not enabled";
        return false;
    }

    return remote_transport_->request(node,
                                      request_type,
                                      request_payload,
                                      response_type,
                                      response_payload,
                                      error_message);
}

ClusterNodeServiceStatus ClusterServer::buildUnavailableNodeServiceStatus(
    const ClusterNodeConfig& node,
    const std::string& source,
    const std::string& error_message,
    bool stale) const {
    ClusterNodeServiceStatus status;
    status.node_name = node.name;
    status.hostname = node.hostname;
    status.query_source = source;
    status.stale = stale;
    status.transport_error = error_message;
    status.status.success = false;
    status.status.role = "worker";
    status.status.hostname = node.hostname;
    status.status.node_name = node.name;
    status.status.error = error_message;
    status.status.updated_at = currentTimestamp();
    return status;
}

bool ClusterServer::recordTaskError(uint64_t task_id, const std::string& message) {
    if (!queue_ || !queue_->setTaskLastError(task_id, message)) {
        return false;
    }

    queue_->save();
    return true;
}

bool ClusterServer::deleteRemoteTaskIfNeeded(const Task& task,
                                             bool* remote_deleted,
                                             std::string* error_message) {
    if (remote_deleted != nullptr) {
        *remote_deleted = true;
    }
    if (error_message != nullptr) {
        error_message->clear();
    }

    if (!task.isDispatched() || task.assigned_node.empty() || task.isTerminal()) {
        return true;
    }

    const auto* node = cluster_config_.findNodeByName(task.assigned_node);
    if (node == nullptr) {
        if (remote_deleted != nullptr) {
            *remote_deleted = false;
        }
        if (error_message != nullptr) {
            *error_message = "Assigned node missing from cluster config";
        }
        return false;
    }

    if (canUsePersistentControlForNode(*node)) {
        DeleteRequest req;
        req.task_ids = {task.remote_task_id};

        MsgType response_type = MsgType::ERROR;
        std::string response_payload;
        std::string transport_error;
        if (requestPersistent(*node,
                              MsgType::DELETE_TASK,
                              req.toJson(),
                              response_type,
                              response_payload,
                              transport_error)) {
            if (response_type != MsgType::ERROR) {
                try {
                    auto response = DeleteResponse::fromJson(response_payload);
                    if (!response.results.empty() && response.results[0]) {
                        return true;
                    }
                } catch (...) {
                }
            }

            if (remote_deleted != nullptr) {
                *remote_deleted = false;
            }
            if (error_message != nullptr) {
                *error_message = "Remote delete failed: " +
                                 (transport_error.empty() ? response_payload : transport_error);
            }
            return false;
        }

        if (cluster_config_.control_plane.mode == "persistent_tcp" ||
            !cluster_config_.control_plane.fallback_to_ssh) {
            if (remote_deleted != nullptr) {
                *remote_deleted = false;
            }
            if (error_message != nullptr) {
                *error_message = "Remote delete failed: " + transport_error;
            }
            return false;
        }
    }

    std::ostringstream remote_cmd;
    remote_cmd << shellQuote(executable_path_) << " workerctl delete "
               << shellQuote(std::to_string(task.remote_task_id))
               << " --config " << shellQuote(cluster_config_path_)
               << " --json";

    auto result = executeRemoteCommand(*node,
                                       cluster_config_.ssh_connect_timeout_sec,
                                       remote_cmd.str());
    if (result.exit_code == 0) {
        return true;
    }

    if (remote_deleted != nullptr) {
        *remote_deleted = false;
    }

    std::string detail = extractJsonErrorMessage(result.json_payload);
    if (detail.empty()) {
        detail = result.raw_output.empty() ? "remote delete failed" : result.raw_output;
    }
    if (error_message != nullptr) {
        *error_message = "Remote delete failed: " + detail;
    }
    return false;
}

void ClusterServer::setupSignalHandlers() {
    struct sigaction sa;
    sa.sa_handler = clusterSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

std::string ClusterServer::getTimestamp() {
    auto now = std::chrono::system_clock::now();
    auto time_t_now = std::chrono::system_clock::to_time_t(now);
    std::tm tm_now;
    localtime_r(&time_t_now, &tm_now);

    std::ostringstream oss;
    oss << std::put_time(&tm_now, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

bool ClusterServer::createDirectoryRecursive(const std::string& path) {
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

void ClusterServer::log(const std::string& level, const std::string& message) const {
    if (!config_.enable_logging || config_.log_dir.empty()) {
        return;
    }

    std::ofstream out(config_.log_dir + "/central.log", std::ios::app);
    if (!out.is_open()) {
        return;
    }

    out << "[" << getTimestamp() << "] [" << level << "] " << message << "\n";
}

} // namespace myqueue
