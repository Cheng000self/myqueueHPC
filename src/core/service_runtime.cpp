#include "myqueue/service_runtime.h"
#include "myqueue/ipc_client.h"
#include "json.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

namespace myqueue {

namespace {

std::string parentDirectory(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return "";
    }
    return path.substr(0, slash);
}

std::string getLocalHostnameString() {
    char hostname[256] = {0};
    if (gethostname(hostname, sizeof(hostname)) == 0) {
        return hostname;
    }
    return "unknown";
}

} // namespace

ServiceRuntimePaths buildServiceRuntimePaths(const std::string& socket_path) {
    ServiceRuntimePaths paths;
    paths.runtime_dir = parentDirectory(socket_path);
    paths.pid_file = paths.runtime_dir + "/service.pid";
    paths.status_file = paths.runtime_dir + "/service_status.json";
    paths.supervisor_pid_file = paths.runtime_dir + "/supervisor.pid";
    paths.supervisor_status_file = paths.runtime_dir + "/supervisor_status.json";
    return paths;
}

bool createDirectoryRecursive(const std::string& path, mode_t mode) {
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
                if (mkdir(current_path.c_str(), mode) != 0 && errno != EEXIST) {
                    return false;
                }
            }
        }
    }

    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        if (mkdir(path.c_str(), mode) != 0 && errno != EEXIST) {
            return false;
        }
    }

    return true;
}

bool writeFileAtomically(const std::string& path, const std::string& content) {
    const std::string tmp_path = path + ".tmp";
    {
        std::ofstream out(tmp_path, std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        out << content;
        if (!out.good()) {
            return false;
        }
    }

    return std::rename(tmp_path.c_str(), path.c_str()) == 0;
}

bool removeFileIfExists(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    return std::remove(path.c_str()) == 0 || errno == ENOENT;
}

bool writePidFile(const std::string& path, pid_t pid) {
    return writeFileAtomically(path, std::to_string(pid) + "\n");
}

std::optional<pid_t> readPidFile(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) {
        return std::nullopt;
    }

    long long pid_value = 0;
    in >> pid_value;
    if (!in.good() && !in.eof()) {
        return std::nullopt;
    }
    if (pid_value <= 0) {
        return std::nullopt;
    }

    return static_cast<pid_t>(pid_value);
}

bool isProcessAlive(pid_t pid) {
    if (pid <= 0) {
        return false;
    }
    return kill(pid, 0) == 0 || errno == EPERM;
}

std::string currentTimestamp() {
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

ServiceStatusResponse buildLocalServiceStatus(
    const Config& config,
    const std::string& role,
    bool include_supervisor,
    const std::optional<LocalServiceQueueSummary>& queue_summary) {
    const ServiceRuntimePaths runtime_paths = buildServiceRuntimePaths(config.socket_path);

    ServiceStatusResponse result;
    result.success = true;
    result.role = role;
    result.hostname = getLocalHostnameString();
    result.node_name = config.cluster_node_name.empty()
        ? result.hostname
        : config.cluster_node_name;
    result.socket_path = config.socket_path;
    result.data_dir = config.data_dir;
    result.log_dir = config.log_dir;
    result.runtime_dir = runtime_paths.runtime_dir;
    result.updated_at = currentTimestamp();

    pid_t service_pid = 0;
    nlohmann::json service_state = nlohmann::json::object();
    {
        std::ifstream status_in(runtime_paths.status_file);
        if (status_in.is_open()) {
            try {
                status_in >> service_state;
            } catch (...) {
                service_state = nlohmann::json::object();
            }
        }
    }

    auto pid_opt = readPidFile(runtime_paths.pid_file);
    if (pid_opt.has_value()) {
        service_pid = *pid_opt;
    } else if (service_state.contains("pid")) {
        service_pid = static_cast<pid_t>(service_state.value("pid", 0));
    }

    result.service.pid = service_pid;
    result.service.running = service_pid > 0 && isProcessAlive(service_pid);
    result.service.socket_exists = access(config.socket_path.c_str(), F_OK) == 0;
    result.service.pid_file = runtime_paths.pid_file;
    result.service.status_file = runtime_paths.status_file;
    result.service.detail = service_state.value("detail", "");
    result.service.last_update = service_state.value("updated_at", "");

    if (queue_summary.has_value()) {
        result.service.connectable = queue_summary->connectable;
        result.service.running_tasks = queue_summary->running_tasks;
        result.service.pending_tasks = queue_summary->pending_tasks;
        result.service.completed_tasks = queue_summary->completed_tasks;
        result.service.queue_error = queue_summary->queue_error;
    } else if (result.service.socket_exists) {
        IPCClient client(config.socket_path);
        if (client.connect()) {
            result.service.connectable = true;
            auto response = client.queryQueue(true);
            if (response.has_value()) {
                result.service.running_tasks = static_cast<int>(response->running.size());
                result.service.pending_tasks = static_cast<int>(response->pending.size());
                result.service.completed_tasks = static_cast<int>(response->completed.size());
            } else {
                result.service.queue_error = client.lastError();
            }
        } else {
            result.service.queue_error = client.lastError();
        }
    }

    if (!result.service.running && result.service.connectable) {
        result.service.running = true;
    }

    if (include_supervisor) {
        result.has_supervisor = true;
        nlohmann::json supervisor_state = nlohmann::json::object();
        {
            std::ifstream supervisor_in(runtime_paths.supervisor_status_file);
            if (supervisor_in.is_open()) {
                try {
                    supervisor_in >> supervisor_state;
                } catch (...) {
                    supervisor_state = nlohmann::json::object();
                }
            }
        }

        pid_t supervisor_pid = 0;
        auto supervisor_pid_opt = readPidFile(runtime_paths.supervisor_pid_file);
        if (supervisor_pid_opt.has_value()) {
            supervisor_pid = *supervisor_pid_opt;
        } else if (supervisor_state.contains("supervisor_pid")) {
            supervisor_pid = static_cast<pid_t>(supervisor_state.value("supervisor_pid", 0));
        }

        result.supervisor.pid = supervisor_pid;
        result.supervisor.running = supervisor_pid > 0 && isProcessAlive(supervisor_pid);
        result.supervisor.worker_pid = supervisor_state.value("worker_pid", 0);
        result.supervisor.worker_running = supervisor_state.value("worker_running", false);
        result.supervisor.restart_count = supervisor_state.value("restart_count", 0);
        result.supervisor.pid_file = runtime_paths.supervisor_pid_file;
        result.supervisor.status_file = runtime_paths.supervisor_status_file;
        result.supervisor.detail = supervisor_state.value("detail", "");
        result.supervisor.last_update = supervisor_state.value("updated_at", "");
    }

    return result;
}

} // namespace myqueue
