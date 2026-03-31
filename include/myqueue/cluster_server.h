/**
 * @file cluster_server.h
 * @brief Central server for management-node cluster mode
 */

#ifndef MYQUEUE_CLUSTER_SERVER_H
#define MYQUEUE_CLUSTER_SERVER_H

#include "myqueue/cluster_config.h"
#include "myqueue/config.h"
#include "myqueue/ipc_server.h"
#include "myqueue/remote_transport.h"
#include "myqueue/task_queue.h"
#include "myqueue/log_manager.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace myqueue {

struct RemoteCommandExecutionResult {
    int exit_code = -1;
    std::string raw_output;
    std::string json_payload;
    bool has_json = false;
};

class ClusterServer {
public:
    ClusterServer(const Config& config,
                  const ClusterConfig& cluster_config,
                  const std::string& executable_path,
                  const std::string& cluster_config_path);
    ~ClusterServer();

    ClusterServer(const ClusterServer&) = delete;
    ClusterServer& operator=(const ClusterServer&) = delete;

    bool start();
    void stop();
    bool isRunning() const;
    void run();
    bool daemonize();

protected:
    std::string handleRequest(MsgType type, const std::string& data);
    std::string handleSubmit(const std::string& data);
    std::string handleQueryQueue(bool include_completed = false);
    std::string handleDelete(const std::string& data);
    std::string handlePause(const std::string& data);
    std::string handleResume(const std::string& data);
    std::string handleDeleteAll();
    std::string handleGetTaskInfo(const std::string& data);
    std::string handleGetTaskLog(const std::string& data);
    std::string handleGetSystemLog(const std::string& data);
    std::string handleGetResourceStatus();
    std::string handleGetServiceStatus(const std::string& data);
    std::string handleShutdown();

    void schedulingLoop();
    bool dispatchPendingTasksOnce();
    void monitoringLoop();
    void refreshAllNodeSnapshots();
    bool dispatchPendingTask(const Task& task);
    bool syncTaskFromRemote(const Task& task);
    void setNodeSnapshotsForTesting(const std::map<std::string, NodeResourceSnapshot>& snapshots);
    TaskQueue& taskQueue() { return *queue_; }
    const TaskQueue& taskQueue() const { return *queue_; }

    virtual RemoteCommandExecutionResult executeRemoteCommand(
        const ClusterNodeConfig& node,
        int connect_timeout_sec,
        const std::string& remote_command) const;

private:
    bool controlPlaneEnabled() const;
    bool canUsePersistentControlForNode(const ClusterNodeConfig& node) const;
    bool dispatchPendingTaskToNode(const Task& task, const ClusterNodeConfig& node);
    bool requestPersistent(const ClusterNodeConfig& node,
                           MsgType request_type,
                           const std::string& request_payload,
                           MsgType& response_type,
                           std::string& response_payload,
                           std::string& error_message);
    ClusterNodeServiceStatus buildUnavailableNodeServiceStatus(
        const ClusterNodeConfig& node,
        const std::string& source,
        const std::string& error_message,
        bool stale = false) const;
    bool recordTaskError(uint64_t task_id, const std::string& message);
    bool deleteRemoteTaskIfNeeded(const Task& task,
                                  bool* remote_deleted,
                                  std::string* error_message);
    static void setupSignalHandlers();
    static std::string getTimestamp();
    static bool createDirectoryRecursive(const std::string& path);
    void log(const std::string& level, const std::string& message) const;

    Config config_;
    ClusterConfig cluster_config_;
    std::string executable_path_;
    std::string cluster_config_path_;

    std::unique_ptr<TaskQueue> queue_;
    std::unique_ptr<IPCServer> ipc_server_;
    std::unique_ptr<RemoteTransport> remote_transport_;
    std::unique_ptr<LogManager> log_manager_;

    mutable std::mutex snapshot_mutex_;
    std::map<std::string, NodeResourceSnapshot> node_snapshots_;

    std::atomic<bool> running_{false};
    std::atomic<bool> shutdown_requested_{false};

    std::thread scheduler_thread_;
    std::thread monitor_thread_;
};

} // namespace myqueue

#endif // MYQUEUE_CLUSTER_SERVER_H
