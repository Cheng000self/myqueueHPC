/**
 * @file remote_control_service.h
 * @brief Worker-side persistent TCP control-plane service
 */

#ifndef MYQUEUE_REMOTE_CONTROL_SERVICE_H
#define MYQUEUE_REMOTE_CONTROL_SERVICE_H

#include "myqueue/config.h"
#include "myqueue/protocol.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace myqueue {

class RemoteControlService {
public:
    using RequestHandler = std::function<std::string(MsgType, const std::string&)>;
    using ResourceSnapshotProvider = std::function<NodeResourceSnapshot()>;
    using TaskSnapshotProvider = std::function<std::vector<TaskDetailResponse>()>;
    using ServiceStatusProvider = std::function<ServiceStatusResponse()>;

    RemoteControlService(const Config& config,
                         RequestHandler request_handler,
                         ResourceSnapshotProvider resource_provider,
                         TaskSnapshotProvider task_provider,
                         ServiceStatusProvider service_status_provider);
    ~RemoteControlService();

    RemoteControlService(const RemoteControlService&) = delete;
    RemoteControlService& operator=(const RemoteControlService&) = delete;

    bool start();
    void stop();
    bool isRunning() const { return running_.load(); }
    std::string lastStartError() const;

private:
    struct Session;

    bool startListener();
    void acceptLoop();
    void connectorLoop();
    void publishLoop();
    void requestLoop(std::shared_ptr<Session> session);

    bool establishAcceptedSession(int client_fd);
    std::shared_ptr<Session> establishOutboundSession(std::string& error_message);
    void replaceSession(const std::shared_ptr<Session>& session);
    std::shared_ptr<Session> currentSession() const;
    void stopSession(const std::shared_ptr<Session>& session,
                     const std::string& reason);

    bool sendFrame(const std::shared_ptr<Session>& session,
                   const std::string& kind,
                   const std::string& type,
                   const std::string& payload) const;
    bool sendFrame(const std::shared_ptr<Session>& session,
                   const std::string& kind,
                   const std::string& type,
                   const std::string& payload,
                   const std::string& request_id) const;

    Config config_;
    RequestHandler request_handler_;
    ResourceSnapshotProvider resource_provider_;
    TaskSnapshotProvider task_provider_;
    ServiceStatusProvider service_status_provider_;

    std::atomic<bool> running_{false};
    int listen_fd_ = -1;
    std::thread listener_thread_;
    std::thread connector_thread_;
    std::thread publisher_thread_;

    mutable std::mutex session_mutex_;
    std::shared_ptr<Session> session_;
    mutable std::mutex start_error_mutex_;
    std::string last_start_error_;
};

} // namespace myqueue

#endif // MYQUEUE_REMOTE_CONTROL_SERVICE_H
