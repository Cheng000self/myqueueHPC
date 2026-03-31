/**
 * @file protocol.cpp
 * @brief Implementation of IPC protocol message serialization
 */

#include "myqueue/protocol.h"
#include "myqueue/errors.h"
#include "json.hpp"

#include <stdexcept>

namespace myqueue {

using json = nlohmann::json;

namespace {

json taskInfoToJsonValue(const TaskInfo& task) {
    json task_j;
    task_j["id"] = task.id;
    task_j["status"] = task.status;
    task_j["script"] = task.script;
    task_j["workdir"] = task.workdir;
    task_j["cpus"] = task.cpus;
    task_j["gpus"] = task.gpus;
    task_j["exit_code"] = task.exit_code;
    task_j["duration_seconds"] = task.duration_seconds;
    task_j["preferred_node"] = task.preferred_node;
    task_j["assigned_node"] = task.assigned_node;
    task_j["remote_task_id"] = task.remote_task_id;
    task_j["last_error"] = task.last_error;
    task_j["pause_reason"] = task.pause_reason;
    task_j["auto_paused"] = task.auto_paused;
    task_j["paused_from_status"] = task.paused_from_status;
    task_j["pause_conflicting_gpus"] = task.pause_conflicting_gpus;
    task_j["pause_time"] = task.pause_time;
    return task_j;
}

TaskInfo taskInfoFromJsonValue(const json& task_j) {
    TaskInfo info;
    info.id = task_j["id"].get<uint64_t>();
    info.status = task_j["status"].get<std::string>();
    info.script = task_j["script"].get<std::string>();
    info.workdir = task_j["workdir"].get<std::string>();
    if (task_j.contains("cpus")) {
        info.cpus = task_j["cpus"].get<std::vector<int>>();
    }
    if (task_j.contains("gpus")) {
        info.gpus = task_j["gpus"].get<std::vector<int>>();
    }
    info.exit_code = task_j.value("exit_code", 0);
    info.duration_seconds = task_j.value("duration_seconds", 0);
    info.preferred_node = task_j.value("preferred_node", "");
    info.assigned_node = task_j.value("assigned_node", "");
    info.remote_task_id = task_j.value("remote_task_id", 0ULL);
    info.last_error = task_j.value("last_error", "");
    info.pause_reason = task_j.value("pause_reason", "");
    info.auto_paused = task_j.value("auto_paused", false);
    info.paused_from_status = task_j.value("paused_from_status", "");
    info.pause_conflicting_gpus =
        task_j.value("pause_conflicting_gpus", std::vector<int>{});
    info.pause_time = task_j.value("pause_time", "");
    return info;
}

} // namespace

// ============================================================================
// MsgType conversion functions
// ============================================================================

std::string msgTypeToString(MsgType type) {
    switch (type) {
        case MsgType::SUBMIT:          return "SUBMIT";
        case MsgType::QUERY_QUEUE:     return "QUERY_QUEUE";
        case MsgType::DELETE_TASK:     return "DELETE_TASK";
        case MsgType::SHUTDOWN:        return "SHUTDOWN";
        case MsgType::DELETE_ALL:      return "DELETE_ALL";
        case MsgType::QUERY_QUEUE_ALL: return "QUERY_QUEUE_ALL";
        case MsgType::GET_TASK_INFO:   return "GET_TASK_INFO";
        case MsgType::GET_TASK_LOG:    return "GET_TASK_LOG";
        case MsgType::GET_RESOURCE_STATUS: return "GET_RESOURCE_STATUS";
        case MsgType::PAUSE_TASK:      return "PAUSE_TASK";
        case MsgType::RESUME_TASK:     return "RESUME_TASK";
        case MsgType::GET_SERVICE_STATUS: return "GET_SERVICE_STATUS";
        case MsgType::GET_SYSTEM_LOG:  return "GET_SYSTEM_LOG";
        case MsgType::OK:              return "OK";
        case MsgType::ERROR:           return "ERROR";
        default:                       return "UNKNOWN";
    }
}

MsgType msgTypeFromString(const std::string& str) {
    if (str == "SUBMIT")          return MsgType::SUBMIT;
    if (str == "QUERY_QUEUE")     return MsgType::QUERY_QUEUE;
    if (str == "DELETE_TASK")     return MsgType::DELETE_TASK;
    if (str == "SHUTDOWN")        return MsgType::SHUTDOWN;
    if (str == "DELETE_ALL")      return MsgType::DELETE_ALL;
    if (str == "QUERY_QUEUE_ALL") return MsgType::QUERY_QUEUE_ALL;
    if (str == "GET_TASK_INFO")   return MsgType::GET_TASK_INFO;
    if (str == "GET_TASK_LOG")    return MsgType::GET_TASK_LOG;
    if (str == "GET_RESOURCE_STATUS") return MsgType::GET_RESOURCE_STATUS;
    if (str == "PAUSE_TASK")      return MsgType::PAUSE_TASK;
    if (str == "RESUME_TASK")     return MsgType::RESUME_TASK;
    if (str == "GET_SERVICE_STATUS") return MsgType::GET_SERVICE_STATUS;
    if (str == "GET_SYSTEM_LOG")  return MsgType::GET_SYSTEM_LOG;
    if (str == "OK")              return MsgType::OK;
    if (str == "ERROR")           return MsgType::ERROR;
    throw std::invalid_argument("Unknown message type: " + str);
}

// ============================================================================
// SubmitRequest
// ============================================================================

std::string SubmitRequest::toJson() const {
    json j;
    j["script_path"] = script_path;
    j["workdir"] = workdir;
    j["ncpu"] = ncpu;
    j["ngpu"] = ngpu;
    j["specific_cpus"] = specific_cpus;
    j["specific_gpus"] = specific_gpus;
    j["log_file"] = log_file;
    j["preferred_node"] = preferred_node;
    return j.dump();
}

SubmitRequest SubmitRequest::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        
        SubmitRequest req;
        
        // Required fields
        if (!j.contains("script_path") || !j.contains("workdir")) {
            throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                "SubmitRequest missing required fields");
        }
        
        req.script_path = j["script_path"].get<std::string>();
        req.workdir = j["workdir"].get<std::string>();
        
        // Optional fields with defaults
        req.ncpu = j.value("ncpu", 1);
        req.ngpu = j.value("ngpu", 1);
        
        if (j.contains("specific_cpus")) {
            req.specific_cpus = j["specific_cpus"].get<std::vector<int>>();
        }
        if (j.contains("specific_gpus")) {
            req.specific_gpus = j["specific_gpus"].get<std::vector<int>>();
        }
        req.log_file = j.value("log_file", "");
        req.preferred_node = j.value("preferred_node", "");
        
        return req;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse SubmitRequest JSON: ") + e.what());
    }
}

bool SubmitRequest::operator==(const SubmitRequest& other) const {
    return script_path == other.script_path &&
           workdir == other.workdir &&
           ncpu == other.ncpu &&
           ngpu == other.ngpu &&
           specific_cpus == other.specific_cpus &&
           specific_gpus == other.specific_gpus &&
           log_file == other.log_file &&
           preferred_node == other.preferred_node;
}

void validateSubmitRequestOrThrow(const SubmitRequest& req) {
    auto validateIds = [](const std::vector<int>& ids, const char* label) {
        for (int id : ids) {
            if (id < 0) {
                throw MyQueueException(
                    ErrorCode::RESOURCE_INVALID_SPEC,
                    std::string(label) + " list contains a negative id");
            }
        }
    };

    if (req.script_path.empty()) {
        throw MyQueueException(ErrorCode::RESOURCE_INVALID_SPEC,
                               "Script path must not be empty");
    }
    if (req.workdir.empty()) {
        throw MyQueueException(ErrorCode::RESOURCE_INVALID_SPEC,
                               "Working directory must not be empty");
    }
    if (req.ncpu < 0) {
        throw MyQueueException(ErrorCode::RESOURCE_INVALID_SPEC,
                               "CPU count must be zero or greater");
    }
    if (req.ngpu < 0) {
        throw MyQueueException(ErrorCode::RESOURCE_INVALID_SPEC,
                               "GPU count must be zero or greater");
    }

    validateIds(req.specific_cpus, "CPU");
    validateIds(req.specific_gpus, "GPU");

    if (!req.specific_cpus.empty() &&
        static_cast<int>(req.specific_cpus.size()) != req.ncpu) {
        throw MyQueueException(ErrorCode::RESOURCE_INVALID_SPEC,
                               "Specific CPU list size must match ncpu");
    }
    if (!req.specific_gpus.empty() &&
        static_cast<int>(req.specific_gpus.size()) != req.ngpu) {
        throw MyQueueException(ErrorCode::RESOURCE_INVALID_SPEC,
                               "Specific GPU list size must match ngpu");
    }
}

// ============================================================================
// DeleteRequest
// ============================================================================

std::string DeleteRequest::toJson() const {
    json j;
    j["task_ids"] = task_ids;
    return j.dump();
}

DeleteRequest DeleteRequest::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        
        DeleteRequest req;
        
        if (!j.contains("task_ids")) {
            throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                "DeleteRequest missing required field: task_ids");
        }
        
        req.task_ids = j["task_ids"].get<std::vector<uint64_t>>();
        
        return req;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse DeleteRequest JSON: ") + e.what());
    }
}

bool DeleteRequest::operator==(const DeleteRequest& other) const {
    return task_ids == other.task_ids;
}

// ============================================================================
// PauseRequest
// ============================================================================

std::string PauseRequest::toJson() const {
    json j;
    j["task_ids"] = task_ids;
    return j.dump();
}

PauseRequest PauseRequest::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);

        PauseRequest req;
        if (!j.contains("task_ids")) {
            throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                "PauseRequest missing required field: task_ids");
        }

        req.task_ids = j["task_ids"].get<std::vector<uint64_t>>();
        return req;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse PauseRequest JSON: ") + e.what());
    }
}

// ============================================================================
// ResumeRequest
// ============================================================================

std::string ResumeRequest::toJson() const {
    json j;
    j["task_ids"] = task_ids;
    return j.dump();
}

ResumeRequest ResumeRequest::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);

        ResumeRequest req;
        if (!j.contains("task_ids")) {
            throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                "ResumeRequest missing required field: task_ids");
        }

        req.task_ids = j["task_ids"].get<std::vector<uint64_t>>();
        return req;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse ResumeRequest JSON: ") + e.what());
    }
}

// ============================================================================
// TaskInfo
// ============================================================================

std::string TaskInfo::toJson() const {
    json j;
    j["id"] = id;
    j["status"] = status;
    j["script"] = script;
    j["workdir"] = workdir;
    j["cpus"] = cpus;
    j["gpus"] = gpus;
    j["exit_code"] = exit_code;
    j["duration_seconds"] = duration_seconds;
    j["preferred_node"] = preferred_node;
    j["assigned_node"] = assigned_node;
    j["remote_task_id"] = remote_task_id;
    j["last_error"] = last_error;
    j["pause_reason"] = pause_reason;
    j["auto_paused"] = auto_paused;
    j["paused_from_status"] = paused_from_status;
    j["pause_conflicting_gpus"] = pause_conflicting_gpus;
    j["pause_time"] = pause_time;
    return j.dump();
}

TaskInfo TaskInfo::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        
        TaskInfo info;
        
        // Required fields
        if (!j.contains("id") || !j.contains("status") ||
            !j.contains("script") || !j.contains("workdir")) {
            throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                "TaskInfo missing required fields");
        }
        
        info.id = j["id"].get<uint64_t>();
        info.status = j["status"].get<std::string>();
        info.script = j["script"].get<std::string>();
        info.workdir = j["workdir"].get<std::string>();
        
        // Optional fields
        if (j.contains("cpus")) {
            info.cpus = j["cpus"].get<std::vector<int>>();
        }
        if (j.contains("gpus")) {
            info.gpus = j["gpus"].get<std::vector<int>>();
        }
        info.exit_code = j.value("exit_code", 0);
        info.duration_seconds = j.value("duration_seconds", 0);
        info.preferred_node = j.value("preferred_node", "");
        info.assigned_node = j.value("assigned_node", "");
        info.remote_task_id = j.value("remote_task_id", 0ULL);
        info.last_error = j.value("last_error", "");
        info.pause_reason = j.value("pause_reason", "");
        info.auto_paused = j.value("auto_paused", false);
        info.paused_from_status = j.value("paused_from_status", "");
        info.pause_conflicting_gpus =
            j.value("pause_conflicting_gpus", std::vector<int>{});
        info.pause_time = j.value("pause_time", "");
        
        return info;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse TaskInfo JSON: ") + e.what());
    }
}

bool TaskInfo::operator==(const TaskInfo& other) const {
    return id == other.id &&
           status == other.status &&
           script == other.script &&
           workdir == other.workdir &&
           cpus == other.cpus &&
           gpus == other.gpus &&
           exit_code == other.exit_code &&
           duration_seconds == other.duration_seconds &&
           preferred_node == other.preferred_node &&
           assigned_node == other.assigned_node &&
           remote_task_id == other.remote_task_id &&
           last_error == other.last_error &&
           pause_reason == other.pause_reason &&
           auto_paused == other.auto_paused &&
           paused_from_status == other.paused_from_status &&
           pause_conflicting_gpus == other.pause_conflicting_gpus &&
           pause_time == other.pause_time;
}

// ============================================================================
// QueueResponse
// ============================================================================

std::string QueueResponse::toJson() const {
    json j;
    
    // Serialize running tasks
    json running_arr = json::array();
    for (const auto& task : running) {
        running_arr.push_back(taskInfoToJsonValue(task));
    }
    j["running"] = running_arr;
    
    // Serialize pending tasks
    json pending_arr = json::array();
    for (const auto& task : pending) {
        pending_arr.push_back(taskInfoToJsonValue(task));
    }
    j["pending"] = pending_arr;

    json paused_arr = json::array();
    for (const auto& task : paused) {
        paused_arr.push_back(taskInfoToJsonValue(task));
    }
    j["paused"] = paused_arr;
    
    // Serialize completed tasks
    json completed_arr = json::array();
    for (const auto& task : completed) {
        completed_arr.push_back(taskInfoToJsonValue(task));
    }
    j["completed"] = completed_arr;
    
    return j.dump();
}

QueueResponse QueueResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        
        QueueResponse resp;
        
        // Parse running tasks
        if (j.contains("running")) {
            for (const auto& task_j : j["running"]) {
                resp.running.push_back(taskInfoFromJsonValue(task_j));
            }
        }
        
        // Parse pending tasks
        if (j.contains("pending")) {
            for (const auto& task_j : j["pending"]) {
                resp.pending.push_back(taskInfoFromJsonValue(task_j));
            }
        }

        if (j.contains("paused")) {
            for (const auto& task_j : j["paused"]) {
                resp.paused.push_back(taskInfoFromJsonValue(task_j));
            }
        }
        
        // Parse completed tasks
        if (j.contains("completed")) {
            for (const auto& task_j : j["completed"]) {
                resp.completed.push_back(taskInfoFromJsonValue(task_j));
            }
        }
        
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse QueueResponse JSON: ") + e.what());
    }
}

bool QueueResponse::operator==(const QueueResponse& other) const {
    return running == other.running &&
           pending == other.pending &&
           paused == other.paused &&
           completed == other.completed;
}

// ============================================================================
// SubmitResponse
// ============================================================================

std::string SubmitResponse::toJson() const {
    json j;
    j["task_id"] = task_id;
    return j.dump();
}

SubmitResponse SubmitResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        
        SubmitResponse resp;
        
        if (!j.contains("task_id")) {
            throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                "SubmitResponse missing required field: task_id");
        }
        
        resp.task_id = j["task_id"].get<uint64_t>();
        
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse SubmitResponse JSON: ") + e.what());
    }
}

// ============================================================================
// DeleteResponse
// ============================================================================

std::string DeleteResponse::toJson() const {
    json j;
    j["results"] = results;
    return j.dump();
}

// ============================================================================
// PauseResponse
// ============================================================================

std::string PauseResponse::toJson() const {
    json j;
    j["results"] = results;
    return j.dump();
}

PauseResponse PauseResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        PauseResponse resp;
        if (!j.contains("results")) {
            throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                "PauseResponse missing required field: results");
        }
        resp.results = j["results"].get<std::vector<bool>>();
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse PauseResponse JSON: ") + e.what());
    }
}

// ============================================================================
// ResumeResponse
// ============================================================================

std::string ResumeResponse::toJson() const {
    json j;
    j["results"] = results;
    return j.dump();
}

ResumeResponse ResumeResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        ResumeResponse resp;
        if (!j.contains("results")) {
            throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                "ResumeResponse missing required field: results");
        }
        resp.results = j["results"].get<std::vector<bool>>();
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse ResumeResponse JSON: ") + e.what());
    }
}

DeleteResponse DeleteResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        
        DeleteResponse resp;
        
        if (!j.contains("results")) {
            throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                "DeleteResponse missing required field: results");
        }
        
        resp.results = j["results"].get<std::vector<bool>>();
        
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse DeleteResponse JSON: ") + e.what());
    }
}

// ============================================================================
// ErrorResponse
// ============================================================================

std::string ErrorResponse::toJson() const {
    json j;
    j["code"] = code;
    j["message"] = message;
    return j.dump();
}

ErrorResponse ErrorResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        
        ErrorResponse resp;
        
        resp.code = j.value("code", 0);
        resp.message = j.value("message", "");
        
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse ErrorResponse JSON: ") + e.what());
    }
}

// ============================================================================
// DeleteAllResponse
// ============================================================================

std::string DeleteAllResponse::toJson() const {
    json j;
    j["deleted_count"] = deleted_count;
    j["running_terminated"] = running_terminated;
    j["pending_deleted"] = pending_deleted;
    j["completed_deleted"] = completed_deleted;
    j["delete_failed_count"] = delete_failed_count;
    j["remote_delete_failures"] = remote_delete_failures;
    j["failed_task_ids"] = failed_task_ids;
    return j.dump();
}

DeleteAllResponse DeleteAllResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        
        DeleteAllResponse resp;
        resp.deleted_count = j.value("deleted_count", 0);
        resp.running_terminated = j.value("running_terminated", 0);
        resp.pending_deleted = j.value("pending_deleted", 0);
        resp.completed_deleted = j.value("completed_deleted", 0);
        resp.delete_failed_count = j.value("delete_failed_count", 0);
        resp.remote_delete_failures = j.value("remote_delete_failures", 0);
        resp.failed_task_ids = j.value("failed_task_ids", std::vector<uint64_t>{});
        
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse DeleteAllResponse JSON: ") + e.what());
    }
}

// ============================================================================
// TaskInfoRequest
// ============================================================================

std::string TaskInfoRequest::toJson() const {
    json j;
    j["task_id"] = task_id;
    return j.dump();
}

TaskInfoRequest TaskInfoRequest::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        TaskInfoRequest req;
        req.task_id = j.value("task_id", 0ULL);
        return req;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse TaskInfoRequest JSON: ") + e.what());
    }
}

// ============================================================================
// TaskDetailResponse
// ============================================================================

std::string TaskDetailResponse::toJson() const {
    json j;
    j["id"] = id;
    j["status"] = status;
    j["script"] = script;
    j["workdir"] = workdir;
    j["ncpu"] = ncpu;
    j["ngpu"] = ngpu;
    j["specific_cpus"] = specific_cpus;
    j["specific_gpus"] = specific_gpus;
    j["allocated_cpus"] = allocated_cpus;
    j["allocated_gpus"] = allocated_gpus;
    j["log_file"] = log_file;
    j["exit_code"] = exit_code;
    j["pid"] = pid;
    j["preferred_node"] = preferred_node;
    j["assigned_node"] = assigned_node;
    j["remote_task_id"] = remote_task_id;
    j["last_error"] = last_error;
    j["pause_reason"] = pause_reason;
    j["auto_paused"] = auto_paused;
    j["paused_from_status"] = paused_from_status;
    j["pause_conflicting_gpus"] = pause_conflicting_gpus;
    j["pause_time"] = pause_time;
    j["submit_time"] = submit_time;
    j["start_time"] = start_time;
    j["end_time"] = end_time;
    j["duration_seconds"] = duration_seconds;
    j["found"] = found;
    return j.dump();
}

TaskDetailResponse TaskDetailResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        TaskDetailResponse resp;
        resp.id = j.value("id", 0ULL);
        resp.status = j.value("status", "");
        resp.script = j.value("script", "");
        resp.workdir = j.value("workdir", "");
        resp.ncpu = j.value("ncpu", 0);
        resp.ngpu = j.value("ngpu", 0);
        if (j.contains("specific_cpus")) {
            resp.specific_cpus = j["specific_cpus"].get<std::vector<int>>();
        }
        if (j.contains("specific_gpus")) {
            resp.specific_gpus = j["specific_gpus"].get<std::vector<int>>();
        }
        if (j.contains("allocated_cpus")) {
            resp.allocated_cpus = j["allocated_cpus"].get<std::vector<int>>();
        }
        if (j.contains("allocated_gpus")) {
            resp.allocated_gpus = j["allocated_gpus"].get<std::vector<int>>();
        }
        resp.log_file = j.value("log_file", "");
        resp.exit_code = j.value("exit_code", 0);
        resp.pid = j.value("pid", 0);
        resp.preferred_node = j.value("preferred_node", "");
        resp.assigned_node = j.value("assigned_node", "");
        resp.remote_task_id = j.value("remote_task_id", 0ULL);
        resp.last_error = j.value("last_error", "");
        resp.pause_reason = j.value("pause_reason", "");
        resp.auto_paused = j.value("auto_paused", false);
        resp.paused_from_status = j.value("paused_from_status", "");
        resp.pause_conflicting_gpus =
            j.value("pause_conflicting_gpus", std::vector<int>{});
        resp.pause_time = j.value("pause_time", "");
        resp.submit_time = j.value("submit_time", "");
        resp.start_time = j.value("start_time", "");
        resp.end_time = j.value("end_time", "");
        resp.duration_seconds = j.value("duration_seconds", 0LL);
        resp.found = j.value("found", false);
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse TaskDetailResponse JSON: ") + e.what());
    }
}

// ============================================================================
// TaskLogRequest
// ============================================================================

std::string TaskLogRequest::toJson() const {
    json j;
    j["task_id"] = task_id;
    j["tail_lines"] = tail_lines;
    return j.dump();
}

TaskLogRequest TaskLogRequest::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        TaskLogRequest req;
        req.task_id = j.value("task_id", 0ULL);
        req.tail_lines = j.value("tail_lines", 0);
        return req;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse TaskLogRequest JSON: ") + e.what());
    }
}

// ============================================================================
// TaskLogResponse
// ============================================================================

std::string TaskLogResponse::toJson() const {
    json j;
    j["task_id"] = task_id;
    j["log_path"] = log_path;
    j["content"] = content;
    j["found"] = found;
    j["error"] = error;
    return j.dump();
}

TaskLogResponse TaskLogResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        TaskLogResponse resp;
        resp.task_id = j.value("task_id", 0ULL);
        resp.log_path = j.value("log_path", "");
        resp.content = j.value("content", "");
        resp.found = j.value("found", false);
        resp.error = j.value("error", "");
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse TaskLogResponse JSON: ") + e.what());
    }
}

// ============================================================================
// SystemLogRequest
// ============================================================================

std::string SystemLogRequest::toJson() const {
    json j;
    j["scope"] = scope;
    j["node_name"] = node_name;
    j["tail_lines"] = tail_lines;
    j["include_archives"] = include_archives;
    return j.dump();
}

SystemLogRequest SystemLogRequest::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        SystemLogRequest req;
        req.scope = j.value("scope", "");
        req.node_name = j.value("node_name", "");
        req.tail_lines = j.value("tail_lines", 0);
        req.include_archives = j.value("include_archives", true);
        return req;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse SystemLogRequest JSON: ") + e.what());
    }
}

// ============================================================================
// SystemLogResponse
// ============================================================================

std::string SystemLogResponse::toJson() const {
    json j;
    j["found"] = found;
    j["log_path"] = log_path;
    j["content"] = content;
    j["source"] = source;
    j["archived"] = archived;
    j["error"] = error;
    return j.dump();
}

SystemLogResponse SystemLogResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        SystemLogResponse resp;
        resp.found = j.value("found", false);
        resp.log_path = j.value("log_path", "");
        resp.content = j.value("content", "");
        resp.source = j.value("source", "");
        resp.archived = j.value("archived", false);
        resp.error = j.value("error", "");
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse SystemLogResponse JSON: ") + e.what());
    }
}

// ============================================================================
// GPUResourceInfo
// ============================================================================

std::string GPUResourceInfo::toJson() const {
    json j;
    j["device_id"] = device_id;
    j["name"] = name;
    j["memory_total_mb"] = memory_total_mb;
    j["memory_used_mb"] = memory_used_mb;
    j["process_count"] = process_count;
    j["is_busy"] = is_busy;
    j["allocated"] = allocated;
    return j.dump();
}

GPUResourceInfo GPUResourceInfo::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        GPUResourceInfo info;
        info.device_id = j.value("device_id", 0);
        info.name = j.value("name", "");
        info.memory_total_mb = j.value("memory_total_mb", 0);
        info.memory_used_mb = j.value("memory_used_mb", 0);
        info.process_count = j.value("process_count", 0);
        info.is_busy = j.value("is_busy", false);
        info.allocated = j.value("allocated", false);
        return info;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse GPUResourceInfo JSON: ") + e.what());
    }
}

// ============================================================================
// NodeResourceSnapshot
// ============================================================================

std::string NodeResourceSnapshot::toJson() const {
    json j;
    j["node_name"] = node_name;
    j["hostname"] = hostname;
    j["online"] = online;
    j["maintenance"] = maintenance;
    j["total_cpus"] = total_cpus;
    j["total_gpus"] = total_gpus;
    j["avg_cpu_utilization"] = avg_cpu_utilization;
    j["driver_version"] = driver_version;
    j["cuda_version"] = cuda_version;
    j["available_cpus"] = available_cpus;
    j["allocated_cpus"] = allocated_cpus;
    j["available_gpus"] = available_gpus;
    j["allocated_gpus"] = allocated_gpus;
    j["error"] = error;
    j["updated_at"] = updated_at;

    json gpu_arr = json::array();
    for (const auto& gpu : gpus) {
        gpu_arr.push_back(json::parse(gpu.toJson()));
    }
    j["gpus"] = gpu_arr;
    return j.dump();
}

NodeResourceSnapshot NodeResourceSnapshot::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        NodeResourceSnapshot snapshot;
        snapshot.node_name = j.value("node_name", "");
        snapshot.hostname = j.value("hostname", "");
        snapshot.online = j.value("online", false);
        snapshot.maintenance = j.value("maintenance", false);
        snapshot.total_cpus = j.value("total_cpus", 0);
        snapshot.total_gpus = j.value("total_gpus", 0);
        snapshot.avg_cpu_utilization = j.value("avg_cpu_utilization", -1.0);
        snapshot.driver_version = j.value("driver_version", "");
        snapshot.cuda_version = j.value("cuda_version", "");
        if (j.contains("available_cpus")) {
            snapshot.available_cpus = j["available_cpus"].get<std::vector<int>>();
        }
        if (j.contains("allocated_cpus")) {
            snapshot.allocated_cpus = j["allocated_cpus"].get<std::vector<int>>();
        }
        if (j.contains("available_gpus")) {
            snapshot.available_gpus = j["available_gpus"].get<std::vector<int>>();
        }
        if (j.contains("allocated_gpus")) {
            snapshot.allocated_gpus = j["allocated_gpus"].get<std::vector<int>>();
        }
        snapshot.error = j.value("error", "");
        snapshot.updated_at = j.value("updated_at", "");
        if (j.contains("gpus")) {
            for (const auto& gpu_j : j["gpus"]) {
                snapshot.gpus.push_back(GPUResourceInfo::fromJson(gpu_j.dump()));
            }
        }
        return snapshot;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse NodeResourceSnapshot JSON: ") + e.what());
    }
}

// ============================================================================
// ResourceStatusResponse
// ============================================================================

std::string ResourceStatusResponse::toJson() const {
    json j;
    j["mode"] = mode;
    json node_arr = json::array();
    for (const auto& node : nodes) {
        node_arr.push_back(json::parse(node.toJson()));
    }
    j["nodes"] = node_arr;
    return j.dump();
}

ResourceStatusResponse ResourceStatusResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        ResourceStatusResponse resp;
        resp.mode = j.value("mode", "");
        if (j.contains("nodes")) {
            for (const auto& node_j : j["nodes"]) {
                resp.nodes.push_back(NodeResourceSnapshot::fromJson(node_j.dump()));
            }
        }
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse ResourceStatusResponse JSON: ") + e.what());
    }
}

// ============================================================================
// ServiceStatusQueryRequest
// ============================================================================

std::string ServiceStatusQueryRequest::toJson() const {
    json j;
    j["control_plane_mode"] = control_plane_mode;
    j["fallback_to_ssh"] = fallback_to_ssh;
    return j.dump();
}

ServiceStatusQueryRequest ServiceStatusQueryRequest::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        ServiceStatusQueryRequest req;
        req.control_plane_mode = j.value("control_plane_mode", "");
        req.fallback_to_ssh = j.value("fallback_to_ssh", true);
        return req;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse ServiceStatusQueryRequest JSON: ") + e.what());
    }
}

// ============================================================================
// ServiceProcessStatus
// ============================================================================

std::string ServiceProcessStatus::toJson() const {
    json j;
    j["pid"] = pid;
    j["running"] = running;
    j["socket_exists"] = socket_exists;
    j["connectable"] = connectable;
    j["running_tasks"] = running_tasks;
    j["pending_tasks"] = pending_tasks;
    j["completed_tasks"] = completed_tasks;
    j["pid_file"] = pid_file;
    j["status_file"] = status_file;
    j["detail"] = detail;
    j["last_update"] = last_update;
    j["queue_error"] = queue_error;
    return j.dump();
}

ServiceProcessStatus ServiceProcessStatus::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        ServiceProcessStatus status;
        status.pid = j.value("pid", 0);
        status.running = j.value("running", false);
        status.socket_exists = j.value("socket_exists", false);
        status.connectable = j.value("connectable", false);
        status.running_tasks = j.value("running_tasks", -1);
        status.pending_tasks = j.value("pending_tasks", -1);
        status.completed_tasks = j.value("completed_tasks", -1);
        status.pid_file = j.value("pid_file", "");
        status.status_file = j.value("status_file", "");
        status.detail = j.value("detail", "");
        status.last_update = j.value("last_update", "");
        status.queue_error = j.value("queue_error", "");
        return status;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse ServiceProcessStatus JSON: ") + e.what());
    }
}

// ============================================================================
// SupervisorProcessStatus
// ============================================================================

std::string SupervisorProcessStatus::toJson() const {
    json j;
    j["pid"] = pid;
    j["running"] = running;
    j["worker_pid"] = worker_pid;
    j["worker_running"] = worker_running;
    j["restart_count"] = restart_count;
    j["pid_file"] = pid_file;
    j["status_file"] = status_file;
    j["detail"] = detail;
    j["last_update"] = last_update;
    return j.dump();
}

SupervisorProcessStatus SupervisorProcessStatus::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        SupervisorProcessStatus status;
        status.pid = j.value("pid", 0);
        status.running = j.value("running", false);
        status.worker_pid = j.value("worker_pid", 0);
        status.worker_running = j.value("worker_running", false);
        status.restart_count = j.value("restart_count", 0);
        status.pid_file = j.value("pid_file", "");
        status.status_file = j.value("status_file", "");
        status.detail = j.value("detail", "");
        status.last_update = j.value("last_update", "");
        return status;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse SupervisorProcessStatus JSON: ") + e.what());
    }
}

// ============================================================================
// ServiceStatusResponse
// ============================================================================

std::string ServiceStatusResponse::toJson() const {
    json j;
    j["success"] = success;
    j["role"] = role;
    j["hostname"] = hostname;
    j["node_name"] = node_name;
    j["socket_path"] = socket_path;
    j["data_dir"] = data_dir;
    j["log_dir"] = log_dir;
    j["runtime_dir"] = runtime_dir;
    j["updated_at"] = updated_at;
    j["service"] = json::parse(service.toJson());
    if (has_supervisor) {
        j["supervisor"] = json::parse(supervisor.toJson());
    }
    j["error"] = error;
    return j.dump();
}

ServiceStatusResponse ServiceStatusResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        ServiceStatusResponse resp;
        resp.success = j.value("success", true);
        resp.role = j.value("role", "");
        resp.hostname = j.value("hostname", "");
        resp.node_name = j.value("node_name", "");
        resp.socket_path = j.value("socket_path", "");
        resp.data_dir = j.value("data_dir", "");
        resp.log_dir = j.value("log_dir", "");
        resp.runtime_dir = j.value("runtime_dir", "");
        resp.updated_at = j.value("updated_at", "");
        if (j.contains("service")) {
            resp.service = ServiceProcessStatus::fromJson(j["service"].dump());
        }
        if (j.contains("supervisor")) {
            resp.supervisor = SupervisorProcessStatus::fromJson(j["supervisor"].dump());
            resp.has_supervisor = true;
        }
        resp.error = j.value("error", "");
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse ServiceStatusResponse JSON: ") + e.what());
    }
}

// ============================================================================
// ClusterNodeServiceStatus
// ============================================================================

std::string ClusterNodeServiceStatus::toJson() const {
    json j;
    j["node_name"] = node_name;
    j["hostname"] = hostname;
    j["query_source"] = query_source;
    j["stale"] = stale;
    j["transport_error"] = transport_error;
    j["status"] = json::parse(status.toJson());
    return j.dump();
}

ClusterNodeServiceStatus ClusterNodeServiceStatus::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        ClusterNodeServiceStatus node_status;
        node_status.node_name = j.value("node_name", "");
        node_status.hostname = j.value("hostname", "");
        node_status.query_source = j.value("query_source", "");
        node_status.stale = j.value("stale", false);
        node_status.transport_error = j.value("transport_error", "");
        if (j.contains("status")) {
            node_status.status = ServiceStatusResponse::fromJson(j["status"].dump());
        }
        return node_status;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse ClusterNodeServiceStatus JSON: ") + e.what());
    }
}

// ============================================================================
// ClusterServiceStatusResponse
// ============================================================================

std::string ClusterServiceStatusResponse::toJson() const {
    json j;
    j["mode"] = mode;
    j["updated_at"] = updated_at;
    json node_arr = json::array();
    for (const auto& node : nodes) {
        node_arr.push_back(json::parse(node.toJson()));
    }
    j["nodes"] = node_arr;
    return j.dump();
}

ClusterServiceStatusResponse ClusterServiceStatusResponse::fromJson(const std::string& jsonStr) {
    try {
        json j = json::parse(jsonStr);
        ClusterServiceStatusResponse resp;
        resp.mode = j.value("mode", "");
        resp.updated_at = j.value("updated_at", "");
        if (j.contains("nodes")) {
            for (const auto& node_j : j["nodes"]) {
                resp.nodes.push_back(ClusterNodeServiceStatus::fromJson(node_j.dump()));
            }
        }
        return resp;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
            std::string("Failed to parse ClusterServiceStatusResponse JSON: ") + e.what());
    }
}

} // namespace myqueue
