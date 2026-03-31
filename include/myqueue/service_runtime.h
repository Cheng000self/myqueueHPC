#ifndef MYQUEUE_SERVICE_RUNTIME_H
#define MYQUEUE_SERVICE_RUNTIME_H

#include "myqueue/config.h"
#include "myqueue/protocol.h"

#include <optional>
#include <string>
#include <sys/types.h>

namespace myqueue {

struct ServiceRuntimePaths {
    std::string runtime_dir;
    std::string pid_file;
    std::string status_file;
    std::string supervisor_pid_file;
    std::string supervisor_status_file;
};

struct LocalServiceQueueSummary {
    bool connectable = false;
    int running_tasks = -1;
    int pending_tasks = -1;
    int completed_tasks = -1;
    std::string queue_error;
};

ServiceRuntimePaths buildServiceRuntimePaths(const std::string& socket_path);

bool createDirectoryRecursive(const std::string& path, mode_t mode = 0755);
bool writeFileAtomically(const std::string& path, const std::string& content);
bool removeFileIfExists(const std::string& path);
bool writePidFile(const std::string& path, pid_t pid);
std::optional<pid_t> readPidFile(const std::string& path);
bool isProcessAlive(pid_t pid);
std::string currentTimestamp();
ServiceStatusResponse buildLocalServiceStatus(
    const Config& config,
    const std::string& role,
    bool include_supervisor,
    const std::optional<LocalServiceQueueSummary>& queue_summary = std::nullopt);

} // namespace myqueue

#endif // MYQUEUE_SERVICE_RUNTIME_H
