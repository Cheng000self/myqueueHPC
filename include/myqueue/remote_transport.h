/**
 * @file remote_transport.h
 * @brief Persistent TCP transport abstraction for central/worker control
 */

#ifndef MYQUEUE_REMOTE_TRANSPORT_H
#define MYQUEUE_REMOTE_TRANSPORT_H

#include "myqueue/cluster_config.h"
#include "myqueue/protocol.h"

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace myqueue {

class RemoteTransport {
public:
    virtual ~RemoteTransport() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    virtual bool request(const ClusterNodeConfig& node,
                         MsgType request_type,
                         const std::string& request_payload,
                         MsgType& response_type,
                         std::string& response_payload,
                         std::string& error_message) = 0;

    virtual std::optional<NodeResourceSnapshot> getCachedSnapshot(
        const std::string& node_name) const = 0;

    virtual std::map<std::string, NodeResourceSnapshot> getCachedSnapshots() const = 0;

    virtual std::optional<TaskDetailResponse> getCachedTaskInfo(
        const std::string& node_name,
        uint64_t remote_task_id) const = 0;

    virtual std::optional<ServiceStatusResponse> getCachedServiceStatus(
        const std::string& node_name) const = 0;

    virtual std::map<std::string, ServiceStatusResponse> getCachedServiceStatuses() const = 0;

    virtual bool isNodeConnected(const std::string& node_name) const = 0;
    virtual std::optional<std::chrono::system_clock::time_point> getLastHeartbeat(
        const std::string& node_name) const = 0;
    virtual std::string getLastError(const std::string& node_name) const = 0;
};

std::unique_ptr<RemoteTransport> createPersistentRemoteTransport(
    const ClusterConfig& cluster_config);

} // namespace myqueue

#endif // MYQUEUE_REMOTE_TRANSPORT_H
