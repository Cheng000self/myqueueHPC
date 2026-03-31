/**
 * @file task_queue.cpp
 * @brief Implementation of TaskQueue class
 * 
 * Provides thread-safe task management with persistence support.
 */

#include "myqueue/task_queue.h"
#include "myqueue/errors.h"
#include "myqueue/service_runtime.h"
#include "json.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>
#include <sys/stat.h>

namespace myqueue {

TaskQueue::TaskQueue(const std::string& data_dir)
    : data_dir_(data_dir), next_id_(1) {
}

uint64_t TaskQueue::submit(const SubmitRequest& req) {
    std::lock_guard<std::mutex> lock(mutex_);
    
    Task task;
    task.id = next_id_++;
    task.script_path = req.script_path;
    task.workdir = req.workdir;
    task.ncpu = req.ncpu;
    task.ngpu = req.ngpu;
    task.specific_cpus = req.specific_cpus;
    task.specific_gpus = req.specific_gpus;
    task.log_file = req.log_file;
    task.preferred_node = req.preferred_node;
    task.status = TaskStatus::PENDING;
    task.submit_time = std::chrono::system_clock::now();
    
    tasks_[task.id] = task;
    
    return task.id;
}

std::vector<uint64_t> TaskQueue::submitBatch(const std::string& script,
                                              const std::vector<std::string>& workdirs,
                                              int ncpu, int ngpu) {
    std::vector<uint64_t> ids;
    ids.reserve(workdirs.size());
    
    for (const auto& workdir : workdirs) {
        SubmitRequest req;
        req.script_path = script;
        req.workdir = workdir;
        req.ncpu = ncpu;
        req.ngpu = ngpu;
        
        ids.push_back(submit(req));
    }
    
    return ids;
}

std::pair<std::vector<uint64_t>, std::vector<std::string>>
TaskQueue::submitBatchFromFile(const std::string& script,
                                const std::string& workdirs_file,
                                int ncpu, int ngpu) {
    auto [valid_dirs, invalid_dirs] = parseWorkdirsFile(workdirs_file);
    
    auto ids = submitBatch(script, valid_dirs, ncpu, ngpu);
    
    return {ids, invalid_dirs};
}

std::pair<std::vector<std::string>, std::vector<std::string>>
TaskQueue::parseWorkdirsFile(const std::string& filepath) {
    std::vector<std::string> valid_dirs;
    std::vector<std::string> invalid_dirs;
    
    std::ifstream file(filepath);
    if (!file.is_open()) {
        return {valid_dirs, invalid_dirs};
    }
    
    std::string line;
    while (std::getline(file, line)) {
        // Trim leading whitespace
        size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos) {
            // Empty line or whitespace only
            continue;
        }
        line = line.substr(start);
        
        // Trim trailing whitespace
        size_t end = line.find_last_not_of(" \t\r\n");
        if (end != std::string::npos) {
            line = line.substr(0, end + 1);
        }
        
        // Skip empty lines
        if (line.empty()) {
            continue;
        }
        
        // Skip comments (lines starting with #)
        if (line[0] == '#') {
            continue;
        }
        
        // Check if directory exists
        struct stat st;
        if (stat(line.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            valid_dirs.push_back(line);
        } else {
            invalid_dirs.push_back(line);
        }
    }
    
    return {valid_dirs, invalid_dirs};
}

std::optional<Task> TaskQueue::getTask(uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    
    auto it = tasks_.find(id);
    if (it != tasks_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::vector<Task> TaskQueue::getPendingTasks() const {
    std::lock_guard<std::mutex> lock(mutex_);
    
    std::vector<Task> pending;
    for (const auto& entry : tasks_) {
        const auto& task = entry.second;
        if (task.status == TaskStatus::PENDING) {
            pending.push_back(task);
        }
    }
    
    // Sort by submission time (FIFO order)
    std::sort(pending.begin(), pending.end(),
              [](const Task& a, const Task& b) {
                  return a.submit_time < b.submit_time;
              });
    
    return pending;
}

std::vector<Task> TaskQueue::getPausedTasks() const {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<Task> paused;
    for (const auto& [id, task] : tasks_) {
        (void)id;
        if (task.status == TaskStatus::PAUSED) {
            paused.push_back(task);
        }
    }

    std::sort(paused.begin(), paused.end(),
              [](const Task& a, const Task& b) {
                  if (a.pause_time.has_value() && b.pause_time.has_value()) {
                      return a.pause_time < b.pause_time;
                  }
                  if (a.pause_time.has_value() != b.pause_time.has_value()) {
                      return a.pause_time.has_value();
                  }
                  return a.id < b.id;
              });

    return paused;
}

std::vector<Task> TaskQueue::getDispatchableTasks() const {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<Task> pending;
    for (const auto& [id, task] : tasks_) {
        (void)id;
        if (task.status == TaskStatus::PENDING && !task.isDispatched()) {
            pending.push_back(task);
        }
    }

    std::sort(pending.begin(), pending.end(),
              [](const Task& a, const Task& b) {
                  return a.submit_time < b.submit_time;
              });

    return pending;
}

std::vector<Task> TaskQueue::getRunningTasks() const {
    std::lock_guard<std::mutex> lock(mutex_);
    
    std::vector<Task> running;
    for (const auto& entry : tasks_) {
        const auto& task = entry.second;
        if (task.status == TaskStatus::RUNNING) {
            running.push_back(task);
        }
    }
    
    return running;
}

std::vector<Task> TaskQueue::getActiveDispatchedTasks() const {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<Task> active_dispatched;
    for (const auto& [id, task] : tasks_) {
        (void)id;
        if (task.isDispatched() && !task.isTerminal()) {
            active_dispatched.push_back(task);
        }
    }

    return active_dispatched;
}

std::vector<Task> TaskQueue::getAllTasks() const {
    std::lock_guard<std::mutex> lock(mutex_);
    
    std::vector<Task> all;
    all.reserve(tasks_.size());
    for (const auto& entry : tasks_) {
        const auto& task = entry.second;
        all.push_back(task);
    }
    
    return all;
}

bool TaskQueue::setTaskRunning(uint64_t id, pid_t pid,
                                const std::vector<int>& cpus,
                                const std::vector<int>& gpus) {
    std::lock_guard<std::mutex> lock(mutex_);
    
    auto it = tasks_.find(id);
    if (it == tasks_.end()) {
        return false;
    }
    
    Task& task = it->second;
    
    // Can only transition from PENDING to RUNNING
    if (task.status != TaskStatus::PENDING) {
        return false;
    }
    
    task.status = TaskStatus::RUNNING;
    task.pid = pid;
    task.allocated_cpus = cpus;
    task.allocated_gpus = gpus;
    task.start_time = std::chrono::system_clock::now();
    
    return true;
}

bool TaskQueue::setTaskCompleted(uint64_t id, int exit_code) {
    std::lock_guard<std::mutex> lock(mutex_);
    
    auto it = tasks_.find(id);
    if (it == tasks_.end()) {
        return false;
    }
    
    Task& task = it->second;
    
    // Can only transition from RUNNING to COMPLETED
    if (task.status != TaskStatus::RUNNING) {
        return false;
    }
    
    task.status = TaskStatus::COMPLETED;
    task.exit_code = exit_code;
    task.end_time = std::chrono::system_clock::now();
    
    return true;
}

bool TaskQueue::setTaskFailed(uint64_t id, int exit_code) {
    std::lock_guard<std::mutex> lock(mutex_);
    
    auto it = tasks_.find(id);
    if (it == tasks_.end()) {
        return false;
    }
    
    Task& task = it->second;
    
    // Can transition from PENDING or RUNNING to FAILED
    if (task.status != TaskStatus::PENDING && task.status != TaskStatus::RUNNING) {
        return false;
    }
    
    task.status = TaskStatus::FAILED;
    task.exit_code = exit_code;
    task.end_time = std::chrono::system_clock::now();
    
    return true;
}

bool TaskQueue::setTaskPaused(uint64_t id,
                              const std::string& reason,
                              bool automatic,
                              const std::vector<int>& conflicting_gpus) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = tasks_.find(id);
    if (it == tasks_.end()) {
        return false;
    }

    Task& task = it->second;
    if (task.isTerminal()) {
        return false;
    }

    if (task.status == TaskStatus::PAUSED) {
        return true;
    }

    task.paused_from_status = taskStatusToString(task.status);
    task.status = TaskStatus::PAUSED;
    task.pid = 0;
    task.exit_code = 0;
    task.allocated_cpus.clear();
    task.allocated_gpus.clear();
    task.start_time.reset();
    task.end_time.reset();
    task.pause_reason = reason;
    task.auto_paused = automatic;
    task.pause_time = std::chrono::system_clock::now();
    task.pause_conflicting_gpus = conflicting_gpus;

    return true;
}

bool TaskQueue::resumeTask(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = tasks_.find(id);
    if (it == tasks_.end()) {
        return false;
    }

    Task& task = it->second;
    if (task.status != TaskStatus::PAUSED) {
        return false;
    }

    task.status = TaskStatus::PENDING;
    task.pid = 0;
    task.exit_code = 0;
    task.allocated_cpus.clear();
    task.allocated_gpus.clear();
    task.start_time.reset();
    task.end_time.reset();
    task.pause_reason.clear();
    task.auto_paused = false;
    task.paused_from_status.clear();
    task.pause_time.reset();
    task.pause_conflicting_gpus.clear();

    return true;
}

bool TaskQueue::setTaskDispatched(uint64_t id,
                                  const std::string& assigned_node,
                                  uint64_t remote_task_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = tasks_.find(id);
    if (it == tasks_.end()) {
        return false;
    }

    Task& task = it->second;
    if (task.status != TaskStatus::PENDING) {
        return false;
    }

    task.assigned_node = assigned_node;
    task.remote_task_id = remote_task_id;
    task.last_error.clear();
    return true;
}

bool TaskQueue::setTaskLastError(uint64_t id, const std::string& last_error) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = tasks_.find(id);
    if (it == tasks_.end()) {
        return false;
    }

    if (it->second.last_error == last_error) {
        return false;
    }

    it->second.last_error = last_error;
    return true;
}

bool TaskQueue::syncRemoteState(
    uint64_t id,
    TaskStatus status,
    pid_t pid,
    const std::vector<int>& cpus,
    const std::vector<int>& gpus,
    int exit_code,
    const std::optional<std::chrono::system_clock::time_point>& start_time,
    const std::optional<std::chrono::system_clock::time_point>& end_time,
    const std::string& last_error,
    const std::string& pause_reason,
    bool auto_paused,
    const std::string& paused_from_status,
    const std::optional<std::chrono::system_clock::time_point>& pause_time,
    const std::vector<int>& pause_conflicting_gpus) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = tasks_.find(id);
    if (it == tasks_.end()) {
        return false;
    }

    Task& task = it->second;
    task.status = status;
    task.pid = pid;
    task.allocated_cpus = cpus;
    task.allocated_gpus = gpus;
    task.exit_code = exit_code;
    task.last_error = last_error;
    if (status == TaskStatus::PAUSED) {
        task.pause_reason = pause_reason;
        task.auto_paused = auto_paused;
        if (!paused_from_status.empty()) {
            task.paused_from_status = paused_from_status;
        } else if (task.paused_from_status.empty()) {
            task.paused_from_status = "running";
        }
        task.pause_conflicting_gpus = pause_conflicting_gpus;
    } else {
        task.paused_from_status.clear();
        task.pause_reason.clear();
        task.auto_paused = false;
        task.pause_time.reset();
        task.pause_conflicting_gpus.clear();
    }

    if (start_time.has_value()) {
        task.start_time = start_time;
    } else if (status == TaskStatus::RUNNING && !task.start_time.has_value()) {
        task.start_time = std::chrono::system_clock::now();
    } else if (status != TaskStatus::RUNNING) {
        task.start_time.reset();
    }

    if (end_time.has_value()) {
        task.end_time = end_time;
    } else if ((status == TaskStatus::COMPLETED ||
                status == TaskStatus::FAILED ||
                status == TaskStatus::CANCELLED) &&
               !task.end_time.has_value()) {
        task.end_time = std::chrono::system_clock::now();
    } else if (status != TaskStatus::COMPLETED &&
               status != TaskStatus::FAILED &&
               status != TaskStatus::CANCELLED) {
        task.end_time.reset();
    }

    if (pause_time.has_value()) {
        task.pause_time = pause_time;
    } else if (status == TaskStatus::PAUSED && !task.pause_time.has_value()) {
        task.pause_time = std::chrono::system_clock::now();
    }

    return true;
}

bool TaskQueue::deleteTask(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    
    auto it = tasks_.find(id);
    if (it == tasks_.end()) {
        return false;
    }
    
    // Mark as cancelled if not already terminal
    if (!it->second.isTerminal()) {
        it->second.status = TaskStatus::CANCELLED;
        it->second.end_time = std::chrono::system_clock::now();
    }
    
    tasks_.erase(it);
    return true;
}

std::vector<bool> TaskQueue::deleteTasks(const std::vector<uint64_t>& ids) {
    std::vector<bool> results;
    results.reserve(ids.size());
    
    // Note: We don't hold the lock for the entire operation to avoid
    // long lock times. Each deleteTask call acquires its own lock.
    for (uint64_t id : ids) {
        results.push_back(deleteTask(id));
    }
    
    return results;
}

std::vector<uint64_t> TaskQueue::parseIdRange(const std::string& range_str) {
    std::vector<uint64_t> ids;
    
    // Check if it's a range (contains '-')
    size_t dash_pos = range_str.find('-');
    if (dash_pos != std::string::npos && dash_pos > 0 && dash_pos < range_str.length() - 1) {
        // It's a range like "1-10"
        try {
            uint64_t start = std::stoull(range_str.substr(0, dash_pos));
            uint64_t end = std::stoull(range_str.substr(dash_pos + 1));
            
            if (start <= end) {
                for (uint64_t i = start; i <= end; ++i) {
                    ids.push_back(i);
                }
            }
        } catch (const std::exception&) {
            // Invalid format, return empty
        }
    } else {
        // Single ID
        try {
            ids.push_back(std::stoull(range_str));
        } catch (const std::exception&) {
            // Invalid format, return empty
        }
    }
    
    return ids;
}

void TaskQueue::save() {
    if (data_dir_.empty()) {
        return;
    }

    // Create data directory if it doesn't exist
    struct stat st;
    if (stat(data_dir_.c_str(), &st) != 0) {
        if (!createDirectoryRecursive(data_dir_)) {
            return;
        }
    }

    uint64_t next_id_snapshot = 1;
    std::map<uint64_t, Task> tasks_snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        next_id_snapshot = next_id_;
        tasks_snapshot = tasks_;
    }

    nlohmann::json j;
    j["next_id"] = next_id_snapshot;

    nlohmann::json tasks_array = nlohmann::json::array();
    for (const auto& [id, task] : tasks_snapshot) {
        (void)id;
        tasks_array.push_back(task.toJsonValue());
    }
    j["tasks"] = tasks_array;

    std::string filepath = getTasksFilePath();
    (void)writeFileAtomically(filepath, j.dump(2));
}

void TaskQueue::load() {
    if (data_dir_.empty()) {
        return;
    }
    
    std::lock_guard<std::mutex> lock(mutex_);
    
    std::string filepath = getTasksFilePath();
    std::ifstream file(filepath);
    if (!file.is_open()) {
        // File doesn't exist, start with empty queue
        return;
    }
    
    try {
        std::stringstream buffer;
        buffer << file.rdbuf();
        file.close();

        nlohmann::json j = nlohmann::json::parse(buffer.str());
        uint64_t loaded_next_id = j.at("next_id").get<uint64_t>();

        std::map<uint64_t, Task> loaded_tasks;
        for (const auto& task_json : j.at("tasks")) {
            Task task = Task::fromJsonValue(task_json);
            loaded_tasks[task.id] = task;
        }

        tasks_ = std::move(loaded_tasks);
        next_id_ = loaded_next_id;
    } catch (const std::exception&) {
        const std::string backup_path =
            filepath + ".corrupt." + currentTimestamp();
        if (std::rename(filepath.c_str(), backup_path.c_str()) != 0) {
            std::cerr << "Failed to back up corrupt task queue file: "
                      << filepath << "\n";
        } else {
            std::cerr << "Backed up corrupt task queue file to: "
                      << backup_path << "\n";
        }

        tasks_.clear();
        next_id_ = 1;
    }
}

uint64_t TaskQueue::getNextId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return next_id_;
}

size_t TaskQueue::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tasks_.size();
}

bool TaskQueue::empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tasks_.empty();
}

void TaskQueue::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    tasks_.clear();
    next_id_ = 1;
}

std::string TaskQueue::getTasksFilePath() const {
    if (data_dir_.empty()) {
        return "";
    }
    return data_dir_ + "/tasks.json";
}

} // namespace myqueue
