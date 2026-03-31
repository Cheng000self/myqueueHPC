/**
 * @file protocol.h
 * @brief IPC protocol definitions for myqueue
 * 
 * Defines the message types and data structures used for communication
 * between the CLI client and the server daemon via Unix Domain Socket.
 * All messages are serialized as JSON for simplicity and debugging.
 */

#ifndef MYQUEUE_PROTOCOL_H
#define MYQUEUE_PROTOCOL_H

#include <cstdint>
#include <string>
#include <sys/types.h>
#include <vector>

namespace myqueue {

/**
 * @brief Message types for IPC communication
 * 
 * Request types (1-99):
 * - SUBMIT: Submit a new task
 * - QUERY_QUEUE: Query current queue status
 * - DELETE_TASK: Delete one or more tasks
 * - DELETE_ALL: Delete all tasks
 * - SHUTDOWN: Request server shutdown
 * 
 * Response types (100+):
 * - OK: Operation succeeded
 * - ERROR: Operation failed
 */
enum class MsgType : uint8_t {
    // Request types
    SUBMIT = 1,
    QUERY_QUEUE = 2,
    DELETE_TASK = 3,
    SHUTDOWN = 4,
    DELETE_ALL = 5,
    QUERY_QUEUE_ALL = 6,
    GET_TASK_INFO = 7,
    GET_TASK_LOG = 8,
    GET_RESOURCE_STATUS = 9,
    PAUSE_TASK = 10,
    RESUME_TASK = 11,
    GET_SERVICE_STATUS = 12,
    GET_SYSTEM_LOG = 13,
    
    // Response types
    OK = 100,
    ERROR = 101,
};

/**
 * @brief Convert MsgType to string representation
 * @param type The message type to convert
 * @return String representation
 */
std::string msgTypeToString(MsgType type);

/**
 * @brief Parse MsgType from string
 * @param str String representation
 * @return Corresponding MsgType enum value
 * @throws std::invalid_argument if string is not recognized
 */
MsgType msgTypeFromString(const std::string& str);

/**
 * @brief Request to submit a new task
 * 
 * Contains all information needed to create a new task in the queue.
 */
struct SubmitRequest {
    /// Path to the script to execute
    std::string script_path;
    
    /// Working directory for task execution
    std::string workdir;
    
    /// Number of CPU cores requested
    int ncpu = 1;
    
    /// Number of GPU devices requested
    int ngpu = 1;
    
    /// Specific CPU cores requested (empty = auto-allocate)
    std::vector<int> specific_cpus;
    
    /// Specific GPU devices requested (empty = auto-allocate)
    std::vector<int> specific_gpus;
    
    /// Log file name for job output (empty = use server default)
    std::string log_file;

    /// Required execution node in cluster mode (empty = auto-select)
    std::string preferred_node;
    
    /**
     * @brief Serialize request to JSON string
     * @return JSON string representation
     */
    std::string toJson() const;
    
    /**
     * @brief Deserialize request from JSON string
     * @param json JSON string to parse
     * @return SubmitRequest object
     * @throws MyQueueException if JSON is invalid
     */
    static SubmitRequest fromJson(const std::string& json);
    
    /**
     * @brief Check equality of two requests
     * @param other Request to compare with
     * @return true if all fields are equal
     */
    bool operator==(const SubmitRequest& other) const;
    
    /**
     * @brief Check inequality of two requests
     * @param other Request to compare with
     * @return true if any field differs
     */
    bool operator!=(const SubmitRequest& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Validate a submit request and throw on invalid resource semantics
 * @param req Request to validate
 * @throws MyQueueException if the request is invalid
 */
void validateSubmitRequestOrThrow(const SubmitRequest& req);

/**
 * @brief Request to delete one or more tasks
 * 
 * Contains a list of task IDs to delete. Both pending and running
 * tasks can be deleted.
 */
struct DeleteRequest {
    /// List of task IDs to delete
    std::vector<uint64_t> task_ids;
    
    /**
     * @brief Serialize request to JSON string
     * @return JSON string representation
     */
    std::string toJson() const;
    
    /**
     * @brief Deserialize request from JSON string
     * @param json JSON string to parse
     * @return DeleteRequest object
     * @throws MyQueueException if JSON is invalid
     */
    static DeleteRequest fromJson(const std::string& json);
    
    /**
     * @brief Check equality of two requests
     * @param other Request to compare with
     * @return true if all fields are equal
     */
    bool operator==(const DeleteRequest& other) const;
    
    /**
     * @brief Check inequality of two requests
     * @param other Request to compare with
     * @return true if any field differs
     */
    bool operator!=(const DeleteRequest& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Request to pause one or more tasks
 */
struct PauseRequest {
    std::vector<uint64_t> task_ids;

    std::string toJson() const;
    static PauseRequest fromJson(const std::string& json);

    bool operator==(const PauseRequest& other) const {
        return task_ids == other.task_ids;
    }

    bool operator!=(const PauseRequest& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Request to resume one or more paused tasks
 */
struct ResumeRequest {
    std::vector<uint64_t> task_ids;

    std::string toJson() const;
    static ResumeRequest fromJson(const std::string& json);

    bool operator==(const ResumeRequest& other) const {
        return task_ids == other.task_ids;
    }

    bool operator!=(const ResumeRequest& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Information about a single task
 * 
 * Used in queue query responses to provide task details.
 */
struct TaskInfo {
    /// Unique task identifier
    uint64_t id = 0;
    
    /// Task status ("running" or "pending")
    std::string status;
    
    /// Path to the script
    std::string script;
    
    /// Working directory
    std::string workdir;
    
    /// Allocated CPU cores
    std::vector<int> cpus;
    
    /// Allocated GPU devices
    std::vector<int> gpus;
    
    /// Exit code (for completed tasks)
    int exit_code = 0;
    
    /// Duration in seconds (for completed tasks)
    int64_t duration_seconds = 0;

    /// User-requested node in cluster mode
    std::string preferred_node;

    /// Assigned node in cluster mode
    std::string assigned_node;

    /// Remote task ID in cluster mode
    uint64_t remote_task_id = 0;

    /// Last error associated with the task
    std::string last_error;

    /// Pause reason if the task is currently paused
    std::string pause_reason;

    /// Whether the task's current paused state was created automatically
    bool auto_paused = false;

    /// Original state from which the task entered PAUSED
    std::string paused_from_status;

    /// GPUs whose external contention triggered the current paused state
    std::vector<int> pause_conflicting_gpus;

    /// Pause time in local timestamp format for display
    std::string pause_time;
    
    /**
     * @brief Serialize task info to JSON string
     * @return JSON string representation
     */
    std::string toJson() const;
    
    /**
     * @brief Deserialize task info from JSON string
     * @param json JSON string to parse
     * @return TaskInfo object
     * @throws MyQueueException if JSON is invalid
     */
    static TaskInfo fromJson(const std::string& json);
    
    /**
     * @brief Check equality of two task infos
     * @param other TaskInfo to compare with
     * @return true if all fields are equal
     */
    bool operator==(const TaskInfo& other) const;
    
    /**
     * @brief Check inequality of two task infos
     * @param other TaskInfo to compare with
     * @return true if any field differs
     */
    bool operator!=(const TaskInfo& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Response to queue query request
 * 
 * Contains lists of running and pending tasks.
 */
struct QueueResponse {
    /// List of currently running tasks
    std::vector<TaskInfo> running;
    
    /// List of pending tasks (in submission order)
    std::vector<TaskInfo> pending;

    /// List of paused tasks
    std::vector<TaskInfo> paused;
    
    /// List of completed/failed/cancelled tasks (only in "all" mode)
    std::vector<TaskInfo> completed;
    
    /**
     * @brief Serialize response to JSON string
     * @return JSON string representation
     */
    std::string toJson() const;
    
    /**
     * @brief Deserialize response from JSON string
     * @param json JSON string to parse
     * @return QueueResponse object
     * @throws MyQueueException if JSON is invalid
     */
    static QueueResponse fromJson(const std::string& json);
    
    /**
     * @brief Check equality of two responses
     * @param other Response to compare with
     * @return true if all fields are equal
     */
    bool operator==(const QueueResponse& other) const;
    
    /**
     * @brief Check inequality of two responses
     * @param other Response to compare with
     * @return true if any field differs
     */
    bool operator!=(const QueueResponse& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Response to submit request
 * 
 * Contains the assigned task ID on success.
 */
struct SubmitResponse {
    /// Assigned task ID
    uint64_t task_id = 0;
    
    /**
     * @brief Serialize response to JSON string
     * @return JSON string representation
     */
    std::string toJson() const;
    
    /**
     * @brief Deserialize response from JSON string
     * @param json JSON string to parse
     * @return SubmitResponse object
     * @throws MyQueueException if JSON is invalid
     */
    static SubmitResponse fromJson(const std::string& json);
    
    /**
     * @brief Check equality of two responses
     * @param other Response to compare with
     * @return true if all fields are equal
     */
    bool operator==(const SubmitResponse& other) const {
        return task_id == other.task_id;
    }
    
    /**
     * @brief Check inequality of two responses
     * @param other Response to compare with
     * @return true if any field differs
     */
    bool operator!=(const SubmitResponse& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Response to delete request
 * 
 * Contains results for each deletion attempt.
 */
struct DeleteResponse {
    /// Results for each task ID (true = deleted, false = not found/failed)
    std::vector<bool> results;
    
    /**
     * @brief Serialize response to JSON string
     * @return JSON string representation
     */
    std::string toJson() const;
    
    /**
     * @brief Deserialize response from JSON string
     * @param json JSON string to parse
     * @return DeleteResponse object
     * @throws MyQueueException if JSON is invalid
     */
    static DeleteResponse fromJson(const std::string& json);
    
    /**
     * @brief Check equality of two responses
     * @param other Response to compare with
     * @return true if all fields are equal
     */
    bool operator==(const DeleteResponse& other) const {
        return results == other.results;
    }
    
    /**
     * @brief Check inequality of two responses
     * @param other Response to compare with
     * @return true if any field differs
     */
    bool operator!=(const DeleteResponse& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Response to pause request
 */
struct PauseResponse {
    std::vector<bool> results;

    std::string toJson() const;
    static PauseResponse fromJson(const std::string& json);

    bool operator==(const PauseResponse& other) const {
        return results == other.results;
    }

    bool operator!=(const PauseResponse& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Response to resume request
 */
struct ResumeResponse {
    std::vector<bool> results;

    std::string toJson() const;
    static ResumeResponse fromJson(const std::string& json);

    bool operator==(const ResumeResponse& other) const {
        return results == other.results;
    }

    bool operator!=(const ResumeResponse& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Error response
 * 
 * Contains error code and message when an operation fails.
 */
struct ErrorResponse {
    /// Error code
    int code = 0;
    
    /// Error message
    std::string message;
    
    /**
     * @brief Serialize response to JSON string
     * @return JSON string representation
     */
    std::string toJson() const;
    
    /**
     * @brief Deserialize response from JSON string
     * @param json JSON string to parse
     * @return ErrorResponse object
     * @throws MyQueueException if JSON is invalid
     */
    static ErrorResponse fromJson(const std::string& json);
    
    /**
     * @brief Check equality of two responses
     * @param other Response to compare with
     * @return true if all fields are equal
     */
    bool operator==(const ErrorResponse& other) const {
        return code == other.code && message == other.message;
    }
    
    /**
     * @brief Check inequality of two responses
     * @param other Response to compare with
     * @return true if any field differs
     */
    bool operator!=(const ErrorResponse& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Response to delete all request
 * 
 * Contains counts of deleted tasks by category.
 */
struct DeleteAllResponse {
    /// Total number of tasks deleted
    int deleted_count = 0;
    
    /// Number of running tasks terminated
    int running_terminated = 0;
    
    /// Number of pending tasks deleted
    int pending_deleted = 0;
    
    /// Number of completed tasks deleted
    int completed_deleted = 0;

    /// Number of tasks that could not be deleted
    int delete_failed_count = 0;

    /// Number of remote worker deletion attempts that failed
    int remote_delete_failures = 0;

    /// Task IDs that failed deletion
    std::vector<uint64_t> failed_task_ids;
    
    /**
     * @brief Serialize response to JSON string
     * @return JSON string representation
     */
    std::string toJson() const;
    
    /**
     * @brief Deserialize response from JSON string
     * @param json JSON string to parse
     * @return DeleteAllResponse object
     * @throws MyQueueException if JSON is invalid
     */
    static DeleteAllResponse fromJson(const std::string& json);
};

/**
 * @brief Request to get task info
 */
struct TaskInfoRequest {
    uint64_t task_id = 0;
    
    std::string toJson() const;
    static TaskInfoRequest fromJson(const std::string& json);
};

/**
 * @brief Detailed task information response
 */
struct TaskDetailResponse {
    uint64_t id = 0;
    std::string status;
    std::string script;
    std::string workdir;
    int ncpu = 0;
    int ngpu = 0;
    std::vector<int> specific_cpus;
    std::vector<int> specific_gpus;
    std::vector<int> allocated_cpus;
    std::vector<int> allocated_gpus;
    std::string log_file;
    int exit_code = 0;
    pid_t pid = 0;
    std::string preferred_node;
    std::string assigned_node;
    uint64_t remote_task_id = 0;
    std::string last_error;
    std::string pause_reason;
    bool auto_paused = false;
    std::string paused_from_status;
    std::vector<int> pause_conflicting_gpus;
    std::string pause_time;
    std::string submit_time;
    std::string start_time;
    std::string end_time;
    int64_t duration_seconds = 0;
    bool found = false;
    
    std::string toJson() const;
    static TaskDetailResponse fromJson(const std::string& json);
};

/**
 * @brief Request to get task log
 */
struct TaskLogRequest {
    uint64_t task_id = 0;
    int tail_lines = 0;  // 0 = all lines
    
    std::string toJson() const;
    static TaskLogRequest fromJson(const std::string& json);
};

/**
 * @brief Task log response
 */
struct TaskLogResponse {
    uint64_t task_id = 0;
    std::string log_path;
    std::string content;
    bool found = false;
    std::string error;
    
    std::string toJson() const;
    static TaskLogResponse fromJson(const std::string& json);
};

/**
 * @brief Request to get a system log stream
 */
struct SystemLogRequest {
    /// "central", "worker", or "server" (worker alias for local contexts)
    std::string scope;
    std::string node_name;
    int tail_lines = 0;
    bool include_archives = true;

    std::string toJson() const;
    static SystemLogRequest fromJson(const std::string& json);
};

/**
 * @brief Response containing merged active/archive system log content
 */
struct SystemLogResponse {
    bool found = false;
    std::string log_path;
    std::string content;
    std::string source;
    bool archived = false;
    std::string error;

    std::string toJson() const;
    static SystemLogResponse fromJson(const std::string& json);
};

/**
 * @brief GPU-level resource status used in worker/cluster resource responses
 */
struct GPUResourceInfo {
    int device_id = 0;
    std::string name;
    int memory_total_mb = 0;
    int memory_used_mb = 0;
    int process_count = 0;
    bool is_busy = false;
    bool allocated = false;

    std::string toJson() const;
    static GPUResourceInfo fromJson(const std::string& json);
};

/**
 * @brief Resource snapshot for a single node
 */
struct NodeResourceSnapshot {
    std::string node_name;
    std::string hostname;
    bool online = false;
    bool maintenance = false;
    int total_cpus = 0;
    int total_gpus = 0;
    double avg_cpu_utilization = -1.0;
    std::string driver_version;
    std::string cuda_version;
    std::vector<int> available_cpus;
    std::vector<int> allocated_cpus;
    std::vector<int> available_gpus;
    std::vector<int> allocated_gpus;
    std::vector<GPUResourceInfo> gpus;
    std::string error;
    std::string updated_at;

    std::string toJson() const;
    static NodeResourceSnapshot fromJson(const std::string& json);
};

/**
 * @brief Resource status response for worker or central server
 */
struct ResourceStatusResponse {
    /// "worker" or "central"
    std::string mode;

    /// Node snapshots. Worker mode returns exactly one element.
    std::vector<NodeResourceSnapshot> nodes;

    std::string toJson() const;
    static ResourceStatusResponse fromJson(const std::string& json);
};

/**
 * @brief Optional query overrides for service-status lookups
 */
struct ServiceStatusQueryRequest {
    std::string control_plane_mode;
    bool fallback_to_ssh = true;

    std::string toJson() const;
    static ServiceStatusQueryRequest fromJson(const std::string& json);
};

/**
 * @brief Runtime status of a service process and its task queue
 */
struct ServiceProcessStatus {
    pid_t pid = 0;
    bool running = false;
    bool socket_exists = false;
    bool connectable = false;
    int running_tasks = -1;
    int pending_tasks = -1;
    int completed_tasks = -1;
    std::string pid_file;
    std::string status_file;
    std::string detail;
    std::string last_update;
    std::string queue_error;

    std::string toJson() const;
    static ServiceProcessStatus fromJson(const std::string& json);
};

/**
 * @brief Runtime status of the worker supervisor process
 */
struct SupervisorProcessStatus {
    pid_t pid = 0;
    bool running = false;
    pid_t worker_pid = 0;
    bool worker_running = false;
    int restart_count = 0;
    std::string pid_file;
    std::string status_file;
    std::string detail;
    std::string last_update;

    std::string toJson() const;
    static SupervisorProcessStatus fromJson(const std::string& json);
};

/**
 * @brief Worker or central service-status response
 */
struct ServiceStatusResponse {
    bool success = true;
    std::string role;
    std::string hostname;
    std::string node_name;
    std::string socket_path;
    std::string data_dir;
    std::string log_dir;
    std::string runtime_dir;
    std::string updated_at;
    ServiceProcessStatus service;
    bool has_supervisor = false;
    SupervisorProcessStatus supervisor;
    std::string error;

    std::string toJson() const;
    static ServiceStatusResponse fromJson(const std::string& json);
};

/**
 * @brief Per-node service-status view returned by the central server
 */
struct ClusterNodeServiceStatus {
    std::string node_name;
    std::string hostname;
    std::string query_source;
    bool stale = false;
    std::string transport_error;
    ServiceStatusResponse status;

    std::string toJson() const;
    static ClusterNodeServiceStatus fromJson(const std::string& json);
};

/**
 * @brief Aggregated worker service-status response from the central server
 */
struct ClusterServiceStatusResponse {
    std::string mode;
    std::string updated_at;
    std::vector<ClusterNodeServiceStatus> nodes;

    std::string toJson() const;
    static ClusterServiceStatusResponse fromJson(const std::string& json);
};

} // namespace myqueue

#endif // MYQUEUE_PROTOCOL_H
