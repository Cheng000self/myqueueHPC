/**
 * @file server.cpp
 * @brief Implementation of Server class
 *
 * Main server daemon that integrates all myqueue components.
 */

#include "myqueue/server.h"
#include "myqueue/errors.h"
#include "myqueue/service_runtime.h"
#include "myqueue/log_manager.h"
#include "json.hpp"

#include <chrono>
#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <regex>
#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>

namespace myqueue {

// Global server instance for signal handling
Server* g_server_instance = nullptr;
volatile sig_atomic_t g_server_signal_requested = 0;

// Signal handler
static void signalHandler(int signum) {
    (void)signum;
    g_server_signal_requested = 1;
}

static std::string executeCommandCapture(const std::string& cmd) {
    FILE* pipe = popen(cmd.c_str(), "r");
    if (pipe == nullptr) {
        return "";
    }

    std::string output;
    char buffer[256];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        output += buffer;
    }

    int rc = pclose(pipe);
    if (rc == -1) {
        return "";
    }

    return output;
}

static std::pair<std::string, std::string> queryNvidiaRuntimeVersions() {
    const std::string output = executeCommandCapture("nvidia-smi 2>/dev/null");
    if (output.empty()) {
        return {"", ""};
    }

    std::smatch match;
    std::string driver_version;
    std::string cuda_version;

    if (std::regex_search(output, match, std::regex("Driver Version:\\s*([0-9.]+)"))) {
        driver_version = match[1].str();
    }
    if (std::regex_search(output, match, std::regex("CUDA Version:\\s*([0-9.]+)"))) {
        cuda_version = match[1].str();
    }

    return {driver_version, cuda_version};
}

static std::string normalizeSystemLogScope(const std::string& scope) {
    if (scope == "server") {
        return "worker";
    }
    return scope;
}

static std::string formatGpuList(const std::vector<int>& gpus) {
    std::ostringstream oss;
    for (size_t i = 0; i < gpus.size(); ++i) {
        if (i > 0) {
            oss << ",";
        }
        oss << gpus[i];
    }
    return oss.str();
}

static std::string formatPidList(const std::vector<pid_t>& pids) {
    std::ostringstream oss;
    for (size_t i = 0; i < pids.size(); ++i) {
        if (i > 0) {
            oss << ",";
        }
        oss << pids[i];
    }
    return oss.str();
}

static std::string formatGpuProcessList(const std::vector<GPUProcessInfo>& processes) {
    std::ostringstream oss;
    for (size_t i = 0; i < processes.size(); ++i) {
        if (i > 0) {
            oss << ", ";
        }
        oss << "pid=" << processes[i].pid
            << ",user=" << (processes[i].username.empty() ? "?" : processes[i].username)
            << ",gpu=" << processes[i].device_id
            << ",type="
            << (processes[i].process_type.empty() ? "unknown" : processes[i].process_type);
    }
    return oss.str();
}

static bool isIgnoredGpuProcessUser(const Config& config, const GPUProcessInfo& process) {
    return !process.username.empty() &&
           config.ignored_gpu_users.count(process.username) > 0;
}

static bool isManagedMyQueueProcess(const Executor& executor,
                                    const std::vector<Task>& running_tasks,
                                    pid_t pid) {
    if (pid <= 0) {
        return false;
    }

    for (const auto& task : running_tasks) {
        if (task.pid <= 0) {
            continue;
        }
        if (executor.isTaskOwnedProcess(task.pid, pid)) {
            return true;
        }
        if (executor.processHasEnvironmentValue(pid,
                                                "MYQUEUE_TASK_ID",
                                                std::to_string(task.id))) {
            return true;
        }
        if (!task.allocated_gpus.empty() &&
            executor.processHasEnvironmentValue(pid,
                                                "MYQUEUE_GPUS",
                                                Executor::buildGpuString(task.allocated_gpus))) {
            return true;
        }
    }

    return false;
}

static void writeServiceStatusFile(const Config& config,
                                   pid_t pid,
                                   bool running,
                                   const std::string& detail = "") {
    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config.socket_path);
    if (runtime_paths.runtime_dir.empty()) {
        return;
    }
    if (!createDirectoryRecursive(runtime_paths.runtime_dir, 0700)) {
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

Server::Server(const Config& config)
    : config_(config) {
    // Create data directory if needed
    struct stat st;
    if (stat(config_.data_dir.c_str(), &st) != 0) {
        (void)createDirectoryRecursive(config_.data_dir);
    }

    // Create log directory if logging is enabled
    if (config_.enable_logging && !config_.log_dir.empty()) {
        createLogDirectory(config_.log_dir);
        log_manager_ = std::make_unique<LogManager>(
            config_.log_management,
            config_.log_dir,
            "server.log",
            [this](const std::string& level, const std::string& message) {
                log(level, "[LogManager] " + message);
            });
    }

    // Initialize components
    queue_ = std::make_unique<TaskQueue>(config_.data_dir);
    monitor_ = std::make_unique<ResourceMonitor>(config_);

    // Set excluded resources
    if (!config_.excluded_cpus.empty()) {
        monitor_->setExcludedCPUs(config_.excluded_cpus);
    }
    if (!config_.excluded_gpus.empty()) {
        monitor_->setExcludedGPUs(config_.excluded_gpus);
    }

    executor_ = std::make_unique<Executor>(config_.log_dir, config_.enable_job_log);
    scheduler_ = std::make_unique<Scheduler>(
        *queue_, *monitor_, *executor_,
        config_.scheduling_interval_ms,
        config_.process_check_interval_ms);
    ipc_server_ = std::make_unique<IPCServer>(config_.socket_path);
    remote_control_service_ = std::make_unique<RemoteControlService>(
        config_,
        [this](MsgType type, const std::string& data) {
            return handleRequest(type, data);
        },
        [this]() {
            return buildResourceSnapshot();
        },
        [this]() {
            return buildRemoteControlTaskSnapshots();
        },
        [this]() {
            return buildServiceStatusResponse();
        });

    log("INFO", "Server initialized");

    // Build excluded resources string for logging
    std::string excpus_str = "";
    if (!config_.excluded_cpus.empty()) {
        for (size_t i = 0; i < config_.excluded_cpus.size(); ++i) {
            if (i > 0) excpus_str += ",";
            excpus_str += std::to_string(config_.excluded_cpus[i]);
        }
    }
    std::string exgpus_str = "";
    if (!config_.excluded_gpus.empty()) {
        for (size_t i = 0; i < config_.excluded_gpus.size(); ++i) {
            if (i > 0) exgpus_str += ",";
            exgpus_str += std::to_string(config_.excluded_gpus[i]);
        }
    }

    log("DEBUG", "Config: socket_path=" + config_.socket_path +
        ", data_dir=" + config_.data_dir +
        ", log_dir=" + config_.log_dir +
        ", gpu_memory_threshold=" + std::to_string(config_.gpu_memory_threshold_mb) + "MB" +
        ", cpu_util_threshold=" + std::to_string(config_.cpu_util_threshold) + "%" +
        (excpus_str.empty() ? "" : ", excluded_cpus=" + excpus_str) +
        (exgpus_str.empty() ? "" : ", excluded_gpus=" + exgpus_str));
}

Server::~Server() {
    log("INFO", "Server shutting down");
    stop();
    if (g_server_instance == this) {
        g_server_instance = nullptr;
    }
}

bool Server::start() {
    if (running_.exchange(true)) {
        return true;  // Already running
    }

    shutdown_requested_ = false;
    g_server_signal_requested = 0;

    log("INFO", "Starting server...");

    // Set global instance for signal handling
    g_server_instance = this;

    // Set up signal handlers
    setupSignalHandlers();

    // Load task queue from disk
    queue_->load();
    log("INFO", "Task queue loaded");

    // Restore resource allocations for running tasks
    auto running_tasks = queue_->getRunningTasks();
    log("DEBUG", "Found " + std::to_string(running_tasks.size()) + " running tasks from previous session");

    for (const auto& task : running_tasks) {
        if (executor_->isProcessAlive(task.pid)) {
            monitor_->markAllocated(task.allocated_cpus, task.allocated_gpus);
            log("INFO", "Task " + std::to_string(task.id) + " (PID " + std::to_string(task.pid) + ") is still running");
        } else {
            // Process died while server was down - mark as failed
            log("WARN", "Task " + std::to_string(task.id) + " (PID " + std::to_string(task.pid) + ") died while server was down");
            queue_->setTaskFailed(task.id, -1);
        }
    }

    // Start scheduler
    scheduler_->start();
    log("INFO", "Scheduler started");

    // Start IPC server with request handler
    ipc_server_->start([this](MsgType type, const std::string& data) {
        return handleRequest(type, data);
    });
    log("INFO", "IPC server started on " + config_.socket_path);

    if (remote_control_service_ && config_.remote_control_enabled) {
        if (remote_control_service_->start()) {
            log("INFO", "Remote control service started");
        } else {
            const std::string start_error = remote_control_service_->lastStartError();
            log("WARN",
                "Failed to start remote control service" +
                    (start_error.empty() ? std::string() : ": " + start_error));
        }
    }

    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config_.socket_path);
    if (!runtime_paths.runtime_dir.empty()) {
        (void)createDirectoryRecursive(runtime_paths.runtime_dir, 0700);
        (void)writePidFile(runtime_paths.pid_file, getpid());
        writeServiceStatusFile(config_, getpid(), true);
    }

    if (!config_.status_snapshot_file.empty() && config_.status_snapshot_write_interval_ms > 0) {
        status_thread_ = std::thread(&Server::statusSnapshotLoop, this);
        log("INFO", "Status snapshot writer started: " + config_.status_snapshot_file);
    }

    if (config_.auto_pause_on_foreign_process) {
        log("INFO",
            "Automatic GPU conflict pause monitor enabled: auto_resume_policy=" +
                config_.auto_resume_policy +
                ", confirm_samples=" +
                std::to_string(std::max(1, config_.foreign_process_confirm_samples)) +
                ", confirm_interval_ms=" +
                std::to_string(std::max(1, config_.foreign_process_confirm_interval_ms)) +
                ", resume_check_interval_ms=" +
                std::to_string(std::max(1, config_.auto_resume_check_interval_ms)));
        auto_pause_thread_ = std::thread(&Server::autoPauseLoop, this);
        log("INFO", "Automatic GPU conflict pause monitor started");
    } else {
        log("INFO", "Automatic GPU conflict pause monitor disabled");
    }

    // Start log manager if enabled
    if (log_manager_ && config_.log_management.enabled) {
        if (log_manager_->start()) {
            log("INFO", "Log manager started for server.log");
        } else {
            log("WARN", "Failed to start log manager");
        }
    }

    log("INFO", "Server started successfully");
    return true;
}

void Server::stop() {
    if (!running_.exchange(false)) {
        return;  // Already stopped
    }

    log("INFO", "Stopping server...");
    shutdown_requested_ = true;

    // Stop IPC server first (stop accepting new requests)
    if (ipc_server_) {
        ipc_server_->stop();
        log("DEBUG", "IPC server stopped");
    }

    // Stop scheduler
    if (scheduler_) {
        scheduler_->stop();
        log("DEBUG", "Scheduler stopped");
    }

    if (remote_control_service_) {
        remote_control_service_->stop();
        log("DEBUG", "Remote control service stopped");
    }

    if (status_thread_.joinable()) {
        status_thread_.join();
        log("DEBUG", "Status snapshot writer stopped");
    }

    if (auto_pause_thread_.joinable()) {
        auto_pause_thread_.join();
        log("DEBUG", "Automatic GPU conflict pause monitor stopped");
    }

    // Stop log manager
    if (log_manager_) {
        log_manager_->stop();
        log("DEBUG", "Log manager stopped");
    }

    // Save task queue to disk
    if (queue_) {
        queue_->save();
        log("DEBUG", "Task queue saved");
    }

    if (!config_.status_snapshot_file.empty()) {
        std::remove(config_.status_snapshot_file.c_str());
    }

    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config_.socket_path);
    writeServiceStatusFile(config_, getpid(), false, "stopped");
    (void)removeFileIfExists(runtime_paths.pid_file);

    log("INFO", "Server stopped");
    g_server_signal_requested = 0;
}

bool Server::isRunning() const {
    return running_.load();
}

void Server::run() {
    if (!start()) {
        return;
    }

    // Wait for shutdown signal
    while (running_.load() && !shutdown_requested_.load()) {
        if (g_server_signal_requested != 0) {
            shutdown_requested_ = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    stop();
}

bool Server::daemonize() {
    pid_t pid = fork();

    if (pid < 0) {
        return false;  // Fork failed
    }

    if (pid > 0) {
        // Parent process - exit
        _exit(0);
    }

    // Child process - become session leader
    if (setsid() < 0) {
        return false;
    }

    // Fork again to prevent acquiring a controlling terminal
    pid = fork();
    if (pid < 0) {
        return false;
    }
    if (pid > 0) {
        _exit(0);
    }

    // Change working directory to root
    if (chdir("/") != 0) {
        // Continue anyway, not critical
    }

    // Close standard file descriptors
    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);

    // Redirect to /dev/null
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

const Config& Server::getConfig() const {
    return config_;
}

TaskQueue& Server::getTaskQueue() {
    return *queue_;
}

ResourceMonitor& Server::getResourceMonitor() {
    return *monitor_;
}

Scheduler& Server::getScheduler() {
    return *scheduler_;
}

std::string Server::handleRequest(MsgType type, const std::string& data) {
    log("DEBUG", "Received request: " + msgTypeToString(type));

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
            return handleGetServiceStatus();
        case MsgType::SHUTDOWN:
            return handleShutdown();
        default:
            nlohmann::json response;
            response["success"] = false;
            response["error"] = "Unknown message type";
            return response.dump();
    }
}

std::string Server::handleSubmit(const std::string& data) {
    auto req = SubmitRequest::fromJson(data);
    validateSubmitRequestOrThrow(req);

    log("INFO", "Submit request: script=" + req.script_path + ", workdir=" + req.workdir +
        ", ncpu=" + std::to_string(req.ncpu) + ", ngpu=" + std::to_string(req.ngpu));

    struct stat st;
    if (stat(req.script_path.c_str(), &st) != 0) {
        log("WARN", "Submit failed: script not found: " + req.script_path);
        throw MyQueueException(ErrorCode::TASK_SCRIPT_NOT_FOUND,
                               "Script file not found: " + req.script_path);
    }

    if (stat(req.workdir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        log("WARN", "Submit failed: workdir not found: " + req.workdir);
        throw MyQueueException(ErrorCode::WORKDIR_NOT_FOUND,
                               "Working directory not found: " + req.workdir);
    }

    uint64_t id = queue_->submit(req);
    queue_->save();

    log("INFO", "Task " + std::to_string(id) + " submitted successfully");

    SubmitResponse response;
    response.task_id = id;
    return response.toJson();
}

std::string Server::handleQueryQueue(bool include_completed) {
    QueueResponse qr;

    // Get current time for duration calculation
    auto now = std::chrono::system_clock::now();
    auto formatTime = [](const std::chrono::system_clock::time_point& tp) -> std::string {
        auto time_t_val = std::chrono::system_clock::to_time_t(tp);
        std::tm tm_val;
        localtime_r(&time_t_val, &tm_val);
        std::ostringstream oss;
        oss << std::put_time(&tm_val, "%Y-%m-%d %H:%M:%S");
        return oss.str();
    };

    // Get running tasks
    auto running = queue_->getRunningTasks();
    for (const auto& task : running) {
        TaskInfo info;
        info.id = task.id;
        info.status = "running";
        info.script = task.script_path;
        info.workdir = task.workdir;
        info.cpus = task.allocated_cpus;
        info.gpus = task.allocated_gpus;
        info.exit_code = 0;
        info.preferred_node = task.preferred_node;
        info.assigned_node = task.assigned_node;
        info.last_error = task.last_error;
        info.pause_reason = task.pause_reason;
        info.auto_paused = task.auto_paused;
        info.paused_from_status = task.paused_from_status;
        info.pause_conflicting_gpus = task.pause_conflicting_gpus;
        if (task.pause_time.has_value()) {
            info.pause_time = formatTime(*task.pause_time);
        }

        // Calculate running duration
        if (task.start_time.has_value()) {
            auto duration = std::chrono::duration_cast<std::chrono::seconds>(
                now - *task.start_time);
            info.duration_seconds = duration.count();
        } else {
            info.duration_seconds = 0;
        }

        qr.running.push_back(info);
    }

    // Get pending tasks
    auto pending = queue_->getPendingTasks();
    for (const auto& task : pending) {
        TaskInfo info;
        info.id = task.id;
        info.status = "pending";
        info.script = task.script_path;
        info.workdir = task.workdir;
        info.cpus = task.specific_cpus;
        info.gpus = task.specific_gpus;
        info.exit_code = 0;
        info.duration_seconds = 0;
        info.preferred_node = task.preferred_node;
        info.assigned_node = task.assigned_node;
        info.last_error = task.last_error;
        info.auto_paused = task.auto_paused;
        info.paused_from_status = task.paused_from_status;
        info.pause_conflicting_gpus = task.pause_conflicting_gpus;
        qr.pending.push_back(info);
    }

    auto paused = queue_->getPausedTasks();
    for (const auto& task : paused) {
        TaskInfo info;
        info.id = task.id;
        info.status = "paused";
        info.script = task.script_path;
        info.workdir = task.workdir;
        info.cpus = task.specific_cpus;
        info.gpus = task.specific_gpus;
        info.exit_code = 0;
        info.duration_seconds = 0;
        info.preferred_node = task.preferred_node;
        info.assigned_node = task.assigned_node;
        info.last_error = task.last_error;
        info.pause_reason = task.pause_reason;
        info.auto_paused = task.auto_paused;
        info.paused_from_status = task.paused_from_status;
        info.pause_conflicting_gpus = task.pause_conflicting_gpus;
        if (task.pause_time.has_value()) {
            info.pause_time = formatTime(*task.pause_time);
        }
        qr.paused.push_back(info);
    }

    // Get completed tasks (only if requested)
    if (include_completed) {
        auto all_tasks = queue_->getAllTasks();
        for (const auto& task : all_tasks) {
            if (task.status == TaskStatus::COMPLETED ||
                task.status == TaskStatus::FAILED ||
                task.status == TaskStatus::CANCELLED) {
                TaskInfo info;
                info.id = task.id;
                info.status = taskStatusToString(task.status);
                info.script = task.script_path;
                info.workdir = task.workdir;
                info.cpus = task.allocated_cpus;
                info.gpus = task.allocated_gpus;
                info.exit_code = task.exit_code;
                info.preferred_node = task.preferred_node;
                info.assigned_node = task.assigned_node;
                info.last_error = task.last_error;
                info.pause_reason = task.pause_reason;
                info.auto_paused = task.auto_paused;
                info.paused_from_status = task.paused_from_status;
                info.pause_conflicting_gpus = task.pause_conflicting_gpus;
                if (task.pause_time.has_value()) {
                    info.pause_time = formatTime(*task.pause_time);
                }

                // Calculate duration
                if (task.start_time.has_value() && task.end_time.has_value()) {
                    auto duration = std::chrono::duration_cast<std::chrono::seconds>(
                        *task.end_time - *task.start_time);
                    info.duration_seconds = duration.count();
                }

                qr.completed.push_back(info);
            }
        }
    }

    return qr.toJson();
}

std::string Server::handlePause(const std::string& data) {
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

            bool paused = scheduler_->pauseTask(id, "Paused by user", false);
            results.push_back(paused);
            needs_save = needs_save || paused;
        }

        if (needs_save) {
            queue_->save();
        }
        response.results = results;
        return response.toJson();
    } catch (const std::exception& e) {
        log("ERROR", "Pause failed: " + std::string(e.what()));
        ErrorResponse err;
        err.code = static_cast<int>(ErrorCode::FILE_PARSE_ERROR);
        err.message = std::string("Failed to parse request: ") + e.what();
        return err.toJson();
    }
}

std::string Server::handleResume(const std::string& data) {
    ResumeResponse response;

    try {
        auto req = ResumeRequest::fromJson(data);
        std::vector<bool> results;
        bool needs_save = false;

        for (uint64_t id : req.task_ids) {
            bool resumed = queue_->resumeTask(id);
            results.push_back(resumed);
            needs_save = needs_save || resumed;
        }

        if (needs_save) {
            queue_->save();
        }
        response.results = results;
        return response.toJson();
    } catch (const std::exception& e) {
        log("ERROR", "Resume failed: " + std::string(e.what()));
        ErrorResponse err;
        err.code = static_cast<int>(ErrorCode::FILE_PARSE_ERROR);
        err.message = std::string("Failed to parse request: ") + e.what();
        return err.toJson();
    }
}

std::string Server::handleDelete(const std::string& data) {
    DeleteResponse response;

    try {
        auto req = DeleteRequest::fromJson(data);

        log("INFO", "Delete request for " + std::to_string(req.task_ids.size()) + " task(s)");

        std::vector<bool> results;
        bool needs_save = false;

        for (uint64_t id : req.task_ids) {
            bool success = false;

            auto task = queue_->getTask(id);
            if (!task.has_value()) {
                log("WARN", "Delete task " + std::to_string(id) + ": not found");
            } else if (task->status == TaskStatus::RUNNING) {
                // Terminate running task
                log("INFO", "Terminating running task " + std::to_string(id));
                bool terminated = scheduler_->terminateTask(id, false);
                if (!terminated) {
                    // Force kill
                    log("WARN", "Force killing task " + std::to_string(id));
                    terminated = scheduler_->terminateTask(id, true);
                }
                success = terminated;
                if (terminated) {
                    log("INFO", "Task " + std::to_string(id) + " terminated");
                }
            } else if (task->status == TaskStatus::PENDING ||
                       task->status == TaskStatus::PAUSED) {
                // Delete non-running active task
                bool deleted = queue_->deleteTask(id);
                log("INFO", "Deleted paused/pending task " + std::to_string(id));
                success = deleted;
                needs_save = needs_save || deleted;
            } else {
                // Task is in terminal state
                bool deleted = queue_->deleteTask(id);
                log("DEBUG", "Deleted completed task " + std::to_string(id));
                success = deleted;
                needs_save = needs_save || deleted;
            }

            results.push_back(success);
        }

        if (needs_save) {
            queue_->save();
        }
        response.results = results;

    } catch (const std::exception& e) {
        log("ERROR", "Delete failed: " + std::string(e.what()));
        ErrorResponse err;
        err.code = static_cast<int>(ErrorCode::FILE_PARSE_ERROR);
        err.message = std::string("Failed to parse request: ") + e.what();
        return err.toJson();
    }

    return response.toJson();
}

std::string Server::handleShutdown() {
    log("INFO", "Shutdown request received");

    nlohmann::json response;
    response["success"] = true;
    response["message"] = "Server shutting down";

    // Request shutdown (will be processed after response is sent)
    shutdown_requested_ = true;

    return response.dump();
}

std::string Server::handleDeleteAll() {
    log("INFO", "Delete all tasks request received");

    DeleteAllResponse resp;

    // Get all tasks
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

    bool needs_save = false;

    auto delete_task = [&](const Task& task) {
        if (task.status == TaskStatus::RUNNING) {
            // Terminate running task
            log("INFO", "Terminating running task " + std::to_string(task.id));
            bool terminated = scheduler_->terminateTask(task.id, false);
            if (!terminated) {
                terminated = scheduler_->terminateTask(task.id, true);
            }
            if (terminated) {
                resp.running_terminated++;
                resp.deleted_count++;
            } else {
                resp.delete_failed_count++;
                resp.failed_task_ids.push_back(task.id);
            }
        } else if (task.status == TaskStatus::PENDING || task.status == TaskStatus::PAUSED) {
            if (queue_->deleteTask(task.id)) {
                resp.pending_deleted++;
                resp.deleted_count++;
                needs_save = true;
            } else {
                resp.delete_failed_count++;
                resp.failed_task_ids.push_back(task.id);
            }
        } else {
            // Completed/Failed/Cancelled
            if (queue_->deleteTask(task.id)) {
                resp.completed_deleted++;
                resp.deleted_count++;
                needs_save = true;
            } else {
                resp.delete_failed_count++;
                resp.failed_task_ids.push_back(task.id);
            }
        }
    };

    for (const auto& task : non_running_tasks) {
        delete_task(task);
    }
    for (const auto& task : running_tasks) {
        delete_task(task);
    }

    if (needs_save) {
        queue_->save();
    }

    log("INFO", "Deleted " + std::to_string(resp.deleted_count) + " tasks");

    return resp.toJson();
}

std::string Server::handleGetTaskInfo(const std::string& data) {
    TaskDetailResponse resp;

    try {
        auto req = TaskInfoRequest::fromJson(data);
        auto task = queue_->getTask(req.task_id);

        if (!task.has_value()) {
            resp.found = false;
            resp.id = req.task_id;
            return resp.toJson();
        }
        resp = buildTaskDetailResponse(*task);

    } catch (const std::exception& e) {
        log("ERROR", "GetTaskInfo failed: " + std::string(e.what()));
        resp.found = false;
    }

    return resp.toJson();
}

std::string Server::handleGetTaskLog(const std::string& data) {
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

        resp.task_id = task->id;

        // Determine log file path
        std::string log_path;
        if (!task->log_file.empty()) {
            log_path = task->workdir + "/" + task->log_file;
        } else if (config_.enable_job_log) {
            log_path = task->workdir + "/job.log";
        } else {
            // Check server log directory
            if (!config_.log_dir.empty()) {
                log_path = config_.log_dir + "/task_" + std::to_string(task->id) + ".out";
            }
        }

        if (log_path.empty()) {
            resp.found = false;
            resp.error = "No log file configured for this task";
            return resp.toJson();
        }

        resp.log_path = log_path;

        // Read log file
        std::ifstream file(log_path);
        if (!file.is_open()) {
            resp.found = false;
            resp.error = "Log file not found: " + log_path;
            return resp.toJson();
        }

        resp.found = true;

        if (req.tail_lines > 0) {
            // Read last N lines
            std::vector<std::string> lines;
            std::string line;
            while (std::getline(file, line)) {
                lines.push_back(line);
                if (static_cast<int>(lines.size()) > req.tail_lines) {
                    lines.erase(lines.begin());
                }
            }
            for (const auto& l : lines) {
                resp.content += l + "\n";
            }
        } else {
            // Read entire file
            std::ostringstream ss;
            ss << file.rdbuf();
            resp.content = ss.str();
        }

    } catch (const std::exception& e) {
        log("ERROR", "GetTaskLog failed: " + std::string(e.what()));
        resp.found = false;
        resp.error = e.what();
    }

    return resp.toJson();
}

std::string Server::handleGetSystemLog(const std::string& data) {
    SystemLogResponse resp;

    try {
        const SystemLogRequest req = SystemLogRequest::fromJson(data);
        const std::string scope = normalizeSystemLogScope(req.scope);

        if (scope != "worker") {
            resp.error = "Worker service only serves worker/server system logs";
            return resp.toJson();
        }

        if (!config_.enable_logging || config_.log_dir.empty() || !log_manager_) {
            resp.error = "System logging is not enabled on this worker";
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
    } catch (const std::exception& e) {
        log("ERROR", "GetSystemLog failed: " + std::string(e.what()));
        resp.found = false;
        resp.error = e.what();
    }

    return resp.toJson();
}

std::string Server::handleGetResourceStatus() {
    ResourceStatusResponse resp;
    resp.mode = "worker";
    resp.nodes.push_back(buildResourceSnapshot());
    return resp.toJson();
}

std::string Server::handleGetServiceStatus() {
    return buildServiceStatusResponse().toJson();
}

NodeResourceSnapshot Server::buildResourceSnapshot() {
    NodeResourceSnapshot snapshot;

    char hostname[256] = {0};
    if (gethostname(hostname, sizeof(hostname)) == 0) {
        snapshot.hostname = hostname;
        snapshot.node_name =
            config_.cluster_node_name.empty() ? hostname : config_.cluster_node_name;
    } else {
        snapshot.hostname = "unknown";
        snapshot.node_name =
            config_.cluster_node_name.empty() ? "unknown" : config_.cluster_node_name;
    }

    snapshot.online = true;
    snapshot.total_cpus = config_.total_cpus;
    snapshot.total_gpus = config_.total_gpus;

    auto resource_snapshot = monitor_->captureResourceSnapshot();
    if (!resource_snapshot.cpu_status.empty()) {
        double total_util = 0.0;
        for (const auto& cpu : resource_snapshot.cpu_status) {
            total_util += cpu.utilization;
        }
        snapshot.avg_cpu_utilization =
            total_util / static_cast<double>(resource_snapshot.cpu_status.size());
    }

    snapshot.available_cpus = resource_snapshot.available_cpus;
    auto allocated_cpu_set = resource_snapshot.allocated_cpus;
    snapshot.allocated_cpus.assign(allocated_cpu_set.begin(), allocated_cpu_set.end());
    snapshot.available_gpus = resource_snapshot.available_gpus;
    auto allocated_gpu_set = resource_snapshot.allocated_gpus;
    snapshot.allocated_gpus.assign(allocated_gpu_set.begin(), allocated_gpu_set.end());
    snapshot.updated_at = getTimestamp();

    auto [driver_version, cuda_version] = queryNvidiaRuntimeVersions();
    snapshot.driver_version = driver_version;
    snapshot.cuda_version = cuda_version;

    for (const auto& gpu : resource_snapshot.gpu_status) {
        GPUResourceInfo info;
        info.device_id = gpu.device_id;
        info.name = "";
        info.memory_total_mb = static_cast<int>(gpu.memory_total_mb);
        info.memory_used_mb = static_cast<int>(gpu.memory_used_mb);
        info.process_count = gpu.process_count;
        info.is_busy = gpu.is_busy;
        info.allocated = allocated_gpu_set.count(gpu.device_id) > 0;
        snapshot.gpus.push_back(info);
    }

    return snapshot;
}

ServiceStatusResponse Server::buildServiceStatusResponse() const {
    LocalServiceQueueSummary queue_summary;
    queue_summary.connectable = true;

    int running_tasks = 0;
    int pending_tasks = 0;
    int completed_tasks = 0;
    for (const auto& task : queue_->getAllTasks()) {
        if (task.status == TaskStatus::RUNNING) {
            ++running_tasks;
        } else if (task.status == TaskStatus::PENDING) {
            ++pending_tasks;
        } else if (task.status != TaskStatus::PAUSED) {
            ++completed_tasks;
        }
    }

    queue_summary.running_tasks = running_tasks;
    queue_summary.pending_tasks = pending_tasks;
    queue_summary.completed_tasks = completed_tasks;

    return buildLocalServiceStatus(config_,
                                   "worker",
                                   true,
                                   queue_summary);
}

TaskDetailResponse Server::buildTaskDetailResponse(const Task& task) const {
    TaskDetailResponse resp;
    resp.found = true;
    resp.id = task.id;
    resp.status = taskStatusToString(task.status);
    resp.script = task.script_path;
    resp.workdir = task.workdir;
    resp.ncpu = task.ncpu;
    resp.ngpu = task.ngpu;
    resp.specific_cpus = task.specific_cpus;
    resp.specific_gpus = task.specific_gpus;
    resp.allocated_cpus = task.allocated_cpus;
    resp.allocated_gpus = task.allocated_gpus;
    resp.log_file = task.log_file;
    resp.exit_code = task.exit_code;
    resp.pid = task.pid;
    resp.preferred_node = task.preferred_node;
    resp.assigned_node = task.assigned_node;
    resp.remote_task_id = task.remote_task_id;
    resp.last_error = task.last_error;
    resp.pause_reason = task.pause_reason;
    resp.auto_paused = task.auto_paused;
    resp.paused_from_status = task.paused_from_status;
    resp.pause_conflicting_gpus = task.pause_conflicting_gpus;

    auto formatTime = [](const std::chrono::system_clock::time_point& tp) -> std::string {
        auto time_t_val = std::chrono::system_clock::to_time_t(tp);
        std::tm tm_val;
        localtime_r(&time_t_val, &tm_val);
        std::ostringstream oss;
        oss << std::put_time(&tm_val, "%Y-%m-%d %H:%M:%S");
        return oss.str();
    };

    resp.submit_time = formatTime(task.submit_time);
    if (task.pause_time.has_value()) {
        resp.pause_time = formatTime(*task.pause_time);
    }
    if (task.start_time.has_value()) {
        resp.start_time = formatTime(*task.start_time);
    }
    if (task.end_time.has_value()) {
        resp.end_time = formatTime(*task.end_time);
    }
    if (task.start_time.has_value()) {
        const auto end = task.end_time.has_value()
            ? *task.end_time
            : std::chrono::system_clock::now();
        resp.duration_seconds =
            std::chrono::duration_cast<std::chrono::seconds>(end - *task.start_time).count();
    }

    return resp;
}

std::vector<TaskDetailResponse> Server::buildRemoteControlTaskSnapshots() const {
    std::vector<TaskDetailResponse> snapshots;
    for (const auto& task : queue_->getAllTasks()) {
        snapshots.push_back(buildTaskDetailResponse(task));
    }
    return snapshots;
}

void Server::statusSnapshotLoop() {
    while (running_.load()) {
        writeStatusSnapshot();
        std::this_thread::sleep_for(
            std::chrono::milliseconds(config_.status_snapshot_write_interval_ms));
    }
}

void Server::writeStatusSnapshot() {
    if (config_.status_snapshot_file.empty()) {
        return;
    }

    NodeResourceSnapshot snapshot = buildResourceSnapshot();
    myqueue::writeFileAtomically(config_.status_snapshot_file, snapshot.toJson());
}

void Server::autoPauseLoop() {
    const auto pause_interval = std::chrono::milliseconds(
        std::max(1, config_.foreign_process_confirm_interval_ms));
    const auto resume_interval = std::chrono::milliseconds(
        std::max(1, config_.auto_resume_check_interval_ms));

    auto next_pause_check = std::chrono::steady_clock::now();
    auto next_resume_check = next_pause_check;

    while (running_.load()) {
        const auto now = std::chrono::steady_clock::now();

        if (now >= next_pause_check) {
            checkRunningTasksForAutoPause();
            next_pause_check = now + pause_interval;
        }

        if (config_.auto_resume_policy == "automatic" && now >= next_resume_check) {
            checkPausedTasksForAutoResume();
            next_resume_check = now + resume_interval;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void Server::checkRunningTasksForAutoPause() {
    auto running_tasks = queue_->getRunningTasks();
    std::set<uint64_t> running_ids;
    std::vector<Task> gpu_running_tasks;

    for (const auto& task : running_tasks) {
        running_ids.insert(task.id);
        if (task.pid > 0) {
            gpu_running_tasks.push_back(task);
        }
    }

    const std::vector<GPUProcessInfo> gpu_processes =
        monitor_->gpuMonitor().queryGPUProcesses();
    const bool process_query_succeeded =
        monitor_->gpuMonitor().lastGPUProcessQuerySucceeded();
    const bool process_query_degraded =
        monitor_->gpuMonitor().lastGPUProcessQueryWasDegraded();
    const std::string process_query_warning =
        monitor_->gpuMonitor().lastGPUProcessQueryWarning();

    if (process_query_succeeded && process_query_degraded && !process_query_warning.empty() &&
        !gpu_process_query_degraded_warning_logged_) {
        log("WARN", "GPU process inspection degraded: " + process_query_warning);
        gpu_process_query_degraded_warning_logged_ = true;
    } else if (!process_query_degraded) {
        gpu_process_query_degraded_warning_logged_ = false;
    }

    for (const auto& task : running_tasks) {
        if (task.pid <= 0 || task.allocated_gpus.empty()) {
            auto_pause_hits_.erase(task.id);
            continue;
        }

        if (!process_query_succeeded) {
            auto_pause_hits_.erase(task.id);
            if (auto_pause_query_warnings_.insert(task.id).second) {
                log("WARN",
                    "Task " + std::to_string(task.id) +
                        " auto-pause GPU process query failed; unable to inspect allocated GPUs [" +
                        formatGpuList(task.allocated_gpus) + "]");
            }
            continue;
        }
        auto_pause_query_warnings_.erase(task.id);

        std::set<int> task_gpus(task.allocated_gpus.begin(), task.allocated_gpus.end());
        std::set<int> conflicting_gpu_set;
        std::vector<pid_t> foreign_pids;
        std::vector<GPUProcessInfo> foreign_processes;

        for (const auto& process : gpu_processes) {
            if (task_gpus.count(process.device_id) == 0) {
                continue;
            }
            if (isIgnoredGpuProcessUser(config_, process)) {
                continue;
            }
            if (isManagedMyQueueProcess(*executor_, gpu_running_tasks, process.pid)) {
                continue;
            }
            conflicting_gpu_set.insert(process.device_id);
            foreign_pids.push_back(process.pid);
            foreign_processes.push_back(process);
        }

        const std::vector<int> conflicts(conflicting_gpu_set.begin(), conflicting_gpu_set.end());
        if (conflicts.empty()) {
            auto_pause_hits_.erase(task.id);
            continue;
        }

        int& hit_count = auto_pause_hits_[task.id];
        hit_count++;
        if (hit_count < std::max(1, config_.foreign_process_confirm_samples)) {
            continue;
        }

        std::ostringstream reason;
        reason << "Automatically paused: external GPU process detected on GPU";
        if (conflicts.size() > 1) {
            reason << "s";
        }
        reason << " ";
        for (size_t i = 0; i < conflicts.size(); ++i) {
            if (i > 0) {
                reason << ",";
            }
            reason << conflicts[i];
        }

        if (scheduler_->pauseTask(task.id, reason.str(), true, conflicts)) {
            log("WARN",
                "Task " + std::to_string(task.id) +
                    " automatically paused due to foreign GPU process: task_pid=" +
                    std::to_string(task.pid) + ", allocated_gpus=[" +
                    formatGpuList(task.allocated_gpus) + "], conflicting_gpus=[" +
                    formatGpuList(conflicts) + "], foreign_pids=[" +
                    formatPidList(foreign_pids) + "], foreign_processes=[" +
                    formatGpuProcessList(foreign_processes) + "]");
        }
        auto_pause_hits_.erase(task.id);
    }

    for (auto it = auto_pause_hits_.begin(); it != auto_pause_hits_.end();) {
        if (running_ids.count(it->first) == 0) {
            it = auto_pause_hits_.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = auto_pause_query_warnings_.begin();
         it != auto_pause_query_warnings_.end();) {
        if (running_ids.count(*it) == 0) {
            it = auto_pause_query_warnings_.erase(it);
        } else {
            ++it;
        }
    }
}

void Server::checkPausedTasksForAutoResume() {
    auto paused_tasks = queue_->getPausedTasks();
    auto running_tasks = queue_->getRunningTasks();
    std::vector<Task> managed_running_tasks;
    for (const auto& task : running_tasks) {
        if (task.pid > 0) {
            managed_running_tasks.push_back(task);
        }
    }

    const std::vector<GPUProcessInfo> gpu_processes =
        monitor_->gpuMonitor().queryGPUProcesses();
    const bool process_query_succeeded =
        monitor_->gpuMonitor().lastGPUProcessQuerySucceeded();
    const bool process_query_degraded =
        monitor_->gpuMonitor().lastGPUProcessQueryWasDegraded();
    const std::string process_query_warning =
        monitor_->gpuMonitor().lastGPUProcessQueryWarning();

    if (!process_query_succeeded) {
        return;
    }
    if (process_query_degraded && !process_query_warning.empty() &&
        !gpu_process_query_degraded_warning_logged_) {
        log("WARN", "GPU process inspection degraded during auto-resume: " + process_query_warning);
        gpu_process_query_degraded_warning_logged_ = true;
    } else if (!process_query_degraded) {
        gpu_process_query_degraded_warning_logged_ = false;
    }

    for (const auto& task : paused_tasks) {
        if (!task.auto_paused || task.pause_conflicting_gpus.empty()) {
            continue;
        }

        std::set<int> blocked_gpus;
        for (const auto& process : gpu_processes) {
            if (isIgnoredGpuProcessUser(config_, process)) {
                continue;
            }
            if (isManagedMyQueueProcess(*executor_, managed_running_tasks, process.pid)) {
                continue;
            }
            if (std::find(task.pause_conflicting_gpus.begin(),
                          task.pause_conflicting_gpus.end(),
                          process.device_id) != task.pause_conflicting_gpus.end()) {
                blocked_gpus.insert(process.device_id);
            }
        }

        if (!blocked_gpus.empty()) {
            continue;
        }

        if (queue_->resumeTask(task.id)) {
            queue_->save();
            log("INFO", "Task " + std::to_string(task.id) +
                        " automatically resumed after GPU conflict cleared");
        }
    }
}

void Server::setupSignalHandlers() {
    struct sigaction sa;
    sa.sa_handler = signalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    // Ignore SIGPIPE (broken pipe)
    signal(SIGPIPE, SIG_IGN);
}

std::string Server::getTimestamp() {
    auto now = std::chrono::system_clock::now();
    auto time_t_now = std::chrono::system_clock::to_time_t(now);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()) % 1000;

    std::tm tm_now;
    localtime_r(&time_t_now, &tm_now);

    std::ostringstream oss;
    oss << std::put_time(&tm_now, "%Y-%m-%d %H:%M:%S")
        << '.' << std::setfill('0') << std::setw(3) << ms.count();
    return oss.str();
}

bool Server::createLogDirectory(const std::string& path) {
    if (path.empty()) {
        return false;
    }

    // Create directory recursively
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

void Server::log(const std::string& level, const std::string& message) {
    if (!config_.enable_logging || config_.log_dir.empty()) {
        return;
    }

    std::string log_path = config_.log_dir + "/server.log";
    std::ofstream log_file(log_path, std::ios::app);

    if (log_file.is_open()) {
        log_file << "[" << getTimestamp() << "] [" << level << "] " << message << "\n";
        log_file.flush();
    }
}

} // namespace myqueue
