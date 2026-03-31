/**
 * @file remote_transport.cpp
 * @brief Persistent TCP transport for central/worker control
 */

#include "myqueue/remote_transport.h"
#include "myqueue/remote_protocol.h"
#include "myqueue/service_runtime.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <optional>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>

namespace myqueue {

namespace {

constexpr size_t kMaxRemoteMessageSize = 32 * 1024 * 1024;

bool readExact(int fd, void* buffer, size_t n) {
    char* out = static_cast<char*>(buffer);
    size_t total = 0;
    while (total < n) {
        ssize_t rc = read(fd, out + total, n - total);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (rc == 0) {
            return false;
        }
        total += static_cast<size_t>(rc);
    }
    return true;
}

bool writeExact(int fd, const void* buffer, size_t n) {
    const char* in = static_cast<const char*>(buffer);
    size_t total = 0;
    while (total < n) {
        ssize_t rc = write(fd, in + total, n - total);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        total += static_cast<size_t>(rc);
    }
    return true;
}

bool writeRemoteFrameToFd(int fd, const RemoteControlFrame& frame) {
    const std::string message = frame.toJson();
    const uint32_t length = static_cast<uint32_t>(message.size());
    const uint32_t length_net = htonl(length);
    return writeExact(fd, &length_net, sizeof(length_net)) &&
           writeExact(fd, message.data(), message.size());
}

bool readRemoteFrameFromFd(int fd, RemoteControlFrame& frame) {
    uint32_t length_net = 0;
    if (!readExact(fd, &length_net, sizeof(length_net))) {
        return false;
    }

    const uint32_t length = ntohl(length_net);
    if (length == 0 || length > kMaxRemoteMessageSize) {
        return false;
    }

    std::string payload(length, '\0');
    if (!readExact(fd, &payload[0], payload.size())) {
        return false;
    }

    frame = RemoteControlFrame::fromJson(payload);
    return true;
}

bool setNonBlocking(int fd, bool enabled) {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    const int updated = enabled ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return fcntl(fd, F_SETFL, updated) == 0;
}

void closeFd(int& fd) {
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
        fd = -1;
    }
}

std::string socketErrorString(const std::string& prefix) {
    return prefix + ": " + std::string(strerror(errno));
}

std::string getLocalHostnameString() {
    char hostname[256] = {0};
    if (gethostname(hostname, sizeof(hostname)) == 0) {
        return hostname;
    }
    return "unknown";
}

std::optional<int> connectTcpSocket(const std::string& host,
                                    int port,
                                    int timeout_ms,
                                    std::string& error_message) {
    error_message.clear();

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;

    struct addrinfo* result = nullptr;
    const std::string service = std::to_string(port);
    const int rc = getaddrinfo(host.c_str(), service.c_str(), &hints, &result);
    if (rc != 0) {
        error_message = "Failed to resolve " + host + ":" + service + ": " + gai_strerror(rc);
        return std::nullopt;
    }

    std::optional<int> connected_fd;
    for (struct addrinfo* it = result; it != nullptr; it = it->ai_next) {
        int fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) {
            continue;
        }

        if (!setNonBlocking(fd, true)) {
            close(fd);
            continue;
        }

        int connect_rc = connect(fd, it->ai_addr, it->ai_addrlen);
        if (connect_rc == 0) {
            (void)setNonBlocking(fd, false);
            connected_fd = fd;
            break;
        }

        if (errno != EINPROGRESS) {
            close(fd);
            continue;
        }

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        const int poll_rc = poll(&pfd, 1, timeout_ms);
        if (poll_rc <= 0) {
            close(fd);
            if (poll_rc == 0) {
                error_message = "TCP connect timed out";
            }
            continue;
        }

        int socket_error = 0;
        socklen_t socket_error_len = sizeof(socket_error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &socket_error_len) != 0 ||
            socket_error != 0) {
            close(fd);
            continue;
        }

        (void)setNonBlocking(fd, false);
        connected_fd = fd;
        break;
    }

    freeaddrinfo(result);

    if (!connected_fd.has_value() && error_message.empty()) {
        error_message = "Failed to connect to " + host + ":" + service;
    }

    return connected_fd;
}

std::optional<int> createListenSocket(const std::string& host,
                                      int port,
                                      std::string& error_message) {
    error_message.clear();

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    hints.ai_flags = AI_PASSIVE;

    struct addrinfo* result = nullptr;
    const std::string service = std::to_string(port);
    const char* host_ptr = host.empty() ? nullptr : host.c_str();
    const int rc = getaddrinfo(host_ptr, service.c_str(), &hints, &result);
    if (rc != 0) {
        error_message = "Failed to resolve listen address " +
                        (host.empty() ? std::string("*") : host) + ":" + service +
                        ": " + gai_strerror(rc);
        return std::nullopt;
    }

    std::optional<int> listen_fd;
    for (struct addrinfo* it = result; it != nullptr; it = it->ai_next) {
        int fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) {
            continue;
        }

        int opt = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        if (bind(fd, it->ai_addr, it->ai_addrlen) != 0) {
            close(fd);
            continue;
        }
        if (listen(fd, 16) != 0) {
            close(fd);
            continue;
        }
        listen_fd = fd;
        break;
    }

    freeaddrinfo(result);

    if (!listen_fd.has_value() && error_message.empty()) {
        error_message = "Failed to bind/listen on " +
                        (host.empty() ? std::string("*") : host) + ":" + service;
    }

    return listen_fd;
}

} // namespace

class PersistentRemoteTransport final : public RemoteTransport {
public:
    explicit PersistentRemoteTransport(const ClusterConfig& cluster_config)
        : cluster_config_(cluster_config) {}

    ~PersistentRemoteTransport() override {
        stop();
    }

    bool start() override {
        if (running_.exchange(true)) {
            return true;
        }

        if (cluster_config_.control_plane.topology == "worker_to_central") {
            std::string error_message;
            auto listen_fd = createListenSocket(cluster_config_.control_plane.listen_host,
                                                cluster_config_.control_plane.port,
                                                error_message);
            if (!listen_fd.has_value()) {
                last_global_error_ = error_message;
                running_ = false;
                return false;
            }
            listen_fd_ = *listen_fd;
            accept_thread_ = std::thread(&PersistentRemoteTransport::acceptLoop, this);
        }

        maintenance_thread_ = std::thread(&PersistentRemoteTransport::maintenanceLoop, this);
        return true;
    }

    void stop() override {
        if (!running_.exchange(false)) {
            return;
        }

        closeFd(listen_fd_);

        if (accept_thread_.joinable()) {
            accept_thread_.join();
        }
        if (maintenance_thread_.joinable()) {
            maintenance_thread_.join();
        }

        std::vector<std::shared_ptr<Connection>> connections;
        {
            std::lock_guard<std::mutex> lock(connections_mutex_);
            for (const auto& [name, connection] : connections_) {
                (void)name;
                connections.push_back(connection);
            }
            connections_.clear();
        }

        for (const auto& connection : connections) {
            stopConnection(connection, "transport stopped");
        }
    }

    bool request(const ClusterNodeConfig& node,
                 MsgType request_type,
                 const std::string& request_payload,
                 MsgType& response_type,
                 std::string& response_payload,
                 std::string& error_message) override {
        error_message.clear();
        response_payload.clear();
        response_type = MsgType::ERROR;

        auto connection = ensureConnection(node, error_message);
        if (!connection) {
            return false;
        }

        const std::string request_id = std::to_string(next_request_id_.fetch_add(1));
        {
            std::lock_guard<std::mutex> pending_lock(connection->pending_mutex);
            connection->pending[request_id] = PendingResponse{};
        }

        RemoteControlFrame frame;
        frame.kind = kRemoteFrameKindRequest;
        frame.request_id = request_id;
        frame.type = msgTypeToString(request_type);
        frame.payload = request_payload;

        if (!sendFrame(connection, frame, error_message)) {
            std::lock_guard<std::mutex> pending_lock(connection->pending_mutex);
            connection->pending.erase(request_id);
            stopConnection(connection, error_message);
            return false;
        }

        std::unique_lock<std::mutex> pending_lock(connection->pending_mutex);
        const auto timeout = std::chrono::milliseconds(
            std::max(1, cluster_config_.control_plane.request_timeout_ms));
        const bool ready = connection->pending_cv.wait_for(
            pending_lock,
            timeout,
            [&connection, &request_id]() {
                auto it = connection->pending.find(request_id);
                return it == connection->pending.end() || it->second.ready;
            });

        if (!ready) {
            connection->pending.erase(request_id);
            error_message = "Persistent control-plane request timed out";
            stopConnection(connection, error_message);
            return false;
        }

        auto it = connection->pending.find(request_id);
        if (it == connection->pending.end()) {
            error_message = "Persistent control-plane request was cancelled";
            return false;
        }

        response_type = it->second.response_type;
        response_payload = it->second.response_payload;
        connection->pending.erase(it);
        return true;
    }

    std::optional<NodeResourceSnapshot> getCachedSnapshot(
        const std::string& node_name) const override {
        auto connection = getConnection(node_name);
        if (!connection) {
            return std::nullopt;
        }

        std::lock_guard<std::mutex> lock(connection->state_mutex);
        return connection->snapshot;
    }

    std::map<std::string, NodeResourceSnapshot> getCachedSnapshots() const override {
        std::map<std::string, NodeResourceSnapshot> snapshots;
        std::lock_guard<std::mutex> lock(connections_mutex_);
        for (const auto& [name, connection] : connections_) {
            std::lock_guard<std::mutex> state_lock(connection->state_mutex);
            if (connection->snapshot.has_value()) {
                snapshots[name] = *connection->snapshot;
            }
        }
        return snapshots;
    }

    std::optional<TaskDetailResponse> getCachedTaskInfo(
        const std::string& node_name,
        uint64_t remote_task_id) const override {
        auto connection = getConnection(node_name);
        if (!connection) {
            return std::nullopt;
        }

        std::lock_guard<std::mutex> lock(connection->state_mutex);
        auto it = connection->task_cache.find(remote_task_id);
        if (it == connection->task_cache.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    std::optional<ServiceStatusResponse> getCachedServiceStatus(
        const std::string& node_name) const override {
        auto connection = getConnection(node_name);
        if (!connection) {
            return std::nullopt;
        }

        std::lock_guard<std::mutex> lock(connection->state_mutex);
        return connection->service_status;
    }

    std::map<std::string, ServiceStatusResponse> getCachedServiceStatuses() const override {
        std::map<std::string, ServiceStatusResponse> statuses;
        std::lock_guard<std::mutex> lock(connections_mutex_);
        for (const auto& [name, connection] : connections_) {
            std::lock_guard<std::mutex> state_lock(connection->state_mutex);
            if (connection->service_status.has_value()) {
                statuses[name] = *connection->service_status;
            }
        }
        return statuses;
    }

    bool isNodeConnected(const std::string& node_name) const override {
        auto connection = getConnection(node_name);
        if (!connection) {
            return false;
        }

        std::lock_guard<std::mutex> lock(connection->state_mutex);
        return connection->connected;
    }

    std::optional<std::chrono::system_clock::time_point> getLastHeartbeat(
        const std::string& node_name) const override {
        auto connection = getConnection(node_name);
        if (!connection) {
            return std::nullopt;
        }

        std::lock_guard<std::mutex> lock(connection->state_mutex);
        if (!connection->has_last_heartbeat) {
            return std::nullopt;
        }
        return connection->last_heartbeat;
    }

    std::string getLastError(const std::string& node_name) const override {
        auto connection = getConnection(node_name);
        if (!connection) {
            return last_global_error_;
        }

        std::lock_guard<std::mutex> lock(connection->state_mutex);
        return connection->last_error;
    }

private:
    struct PendingResponse {
        bool ready = false;
        MsgType response_type = MsgType::ERROR;
        std::string response_payload;
    };

    struct Connection {
        explicit Connection(std::string node_name_value)
            : node_name(std::move(node_name_value)) {}

        std::string node_name;

        mutable std::mutex state_mutex;
        int fd = -1;
        bool connected = false;
        bool has_last_heartbeat = false;
        std::chrono::system_clock::time_point last_heartbeat;
        std::optional<NodeResourceSnapshot> snapshot;
        std::optional<ServiceStatusResponse> service_status;
        std::map<uint64_t, TaskDetailResponse> task_cache;
        std::string last_error;

        std::atomic<bool> running{false};
        std::thread reader_thread;
        mutable std::mutex write_mutex;

        mutable std::mutex pending_mutex;
        std::condition_variable pending_cv;
        std::map<std::string, PendingResponse> pending;
    };

    std::shared_ptr<Connection> getConnection(const std::string& node_name) const {
        std::lock_guard<std::mutex> lock(connections_mutex_);
        auto it = connections_.find(node_name);
        if (it == connections_.end()) {
            return nullptr;
        }
        return it->second;
    }

    std::shared_ptr<Connection> ensureConnection(const ClusterNodeConfig& node,
                                                 std::string& error_message) {
        auto existing = getConnection(node.name);
        if (existing) {
            std::lock_guard<std::mutex> state_lock(existing->state_mutex);
            if (existing->connected && existing->running.load()) {
                return existing;
            }
        }

        if (cluster_config_.control_plane.topology == "worker_to_central") {
            error_message = "No active worker->central control-plane session";
            return nullptr;
        }

        return connectOutbound(node, error_message);
    }

    std::shared_ptr<Connection> connectOutbound(const ClusterNodeConfig& node,
                                                std::string& error_message) {
        if (!node.control_enabled) {
            error_message = "Control plane disabled for node " + node.name;
            return nullptr;
        }

        const std::string host = cluster_config_.controlHostForNode(node);
        const int port = cluster_config_.controlPortForNode(node);
        auto fd = connectTcpSocket(host,
                                   port,
                                   std::max(1, cluster_config_.control_plane.connect_timeout_ms),
                                   error_message);
        if (!fd.has_value()) {
            return nullptr;
        }

        RemoteControlFrame hello_frame;
        hello_frame.kind = kRemoteFrameKindHello;
        hello_frame.type = "HELLO";
        RemoteControlHello hello;
        hello.role = "central";
        hello.hostname = getLocalHostnameString();
        hello.topology = cluster_config_.control_plane.topology;
        hello.token = cluster_config_.control_plane.auth_token;
        hello.protocol_version = 1;
        hello_frame.payload = hello.toJson();

        if (!writeRemoteFrameToFd(*fd, hello_frame)) {
            closeFd(*fd);
            error_message = "Failed to send hello frame";
            return nullptr;
        }

        RemoteControlFrame hello_response;
        if (!readRemoteFrameFromFd(*fd, hello_response) ||
            hello_response.kind != kRemoteFrameKindHello) {
            closeFd(*fd);
            error_message = "Failed to receive hello response";
            return nullptr;
        }

        std::shared_ptr<Connection> connection = std::make_shared<Connection>(node.name);
        {
            std::lock_guard<std::mutex> state_lock(connection->state_mutex);
            connection->fd = *fd;
            connection->connected = true;
            connection->has_last_heartbeat = true;
            connection->last_heartbeat = std::chrono::system_clock::now();
            connection->last_error.clear();
        }
        connection->running = true;
        connection->reader_thread = std::thread(&PersistentRemoteTransport::readerLoop, this, connection);

        registerConnection(node.name, connection);
        return connection;
    }

    void registerConnection(const std::string& node_name,
                            const std::shared_ptr<Connection>& connection) {
        std::shared_ptr<Connection> old_connection;
        {
            std::lock_guard<std::mutex> lock(connections_mutex_);
            auto it = connections_.find(node_name);
            if (it != connections_.end()) {
                old_connection = it->second;
            }
            connections_[node_name] = connection;
        }

        if (old_connection && old_connection != connection) {
            stopConnection(old_connection, "replaced by newer session");
        }
    }

    void acceptLoop() {
        while (running_.load()) {
            struct sockaddr_storage addr;
            socklen_t addr_len = sizeof(addr);
            int client_fd = accept(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), &addr_len);
            if (client_fd < 0) {
                if (!running_.load()) {
                    break;
                }
                if (errno == EINTR) {
                    continue;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }

            RemoteControlFrame hello_frame;
            if (!readRemoteFrameFromFd(client_fd, hello_frame) ||
                hello_frame.kind != kRemoteFrameKindHello) {
                close(client_fd);
                continue;
            }

            RemoteControlHello hello;
            try {
                hello = RemoteControlHello::fromJson(hello_frame.payload);
            } catch (...) {
                close(client_fd);
                continue;
            }

            if (hello.role != "worker" ||
                (!cluster_config_.control_plane.auth_token.empty() &&
                 hello.token != cluster_config_.control_plane.auth_token)) {
                close(client_fd);
                continue;
            }

            const ClusterNodeConfig* node = cluster_config_.findNodeByName(hello.node_name);
            if (node == nullptr || !node->control_enabled) {
                close(client_fd);
                continue;
            }

            RemoteControlFrame hello_response;
            hello_response.kind = kRemoteFrameKindHello;
            hello_response.type = "HELLO";
            RemoteControlHello response_hello;
            response_hello.role = "central";
            response_hello.hostname = getLocalHostnameString();
            response_hello.topology = cluster_config_.control_plane.topology;
            response_hello.token = "";
            response_hello.protocol_version = 1;
            hello_response.payload = response_hello.toJson();
            if (!writeRemoteFrameToFd(client_fd, hello_response)) {
                close(client_fd);
                continue;
            }

            std::shared_ptr<Connection> connection = std::make_shared<Connection>(hello.node_name);
            {
                std::lock_guard<std::mutex> state_lock(connection->state_mutex);
                connection->fd = client_fd;
                connection->connected = true;
                connection->has_last_heartbeat = true;
                connection->last_heartbeat = std::chrono::system_clock::now();
                connection->last_error.clear();
            }
            connection->running = true;
            connection->reader_thread = std::thread(&PersistentRemoteTransport::readerLoop, this, connection);
            registerConnection(hello.node_name, connection);
        }
    }

    void maintenanceLoop() {
        const int sleep_ms = std::max(250, cluster_config_.control_plane.reconnect_initial_ms);
        while (running_.load()) {
            if (cluster_config_.control_plane.topology == "central_to_worker") {
                for (const auto& node : cluster_config_.nodes) {
                    if (!running_.load()) {
                        break;
                    }
                    if (!node.enabled || !node.control_enabled) {
                        continue;
                    }

                    auto connection = getConnection(node.name);
                    bool healthy = false;
                    if (connection) {
                        std::lock_guard<std::mutex> state_lock(connection->state_mutex);
                        healthy = connection->connected && connection->running.load();
                    }

                    if (!healthy) {
                        std::string error_message;
                        (void)connectOutbound(node, error_message);
                        if (!error_message.empty()) {
                            last_global_error_ = error_message;
                        }
                    }
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        }
    }

    bool sendFrame(const std::shared_ptr<Connection>& connection,
                   const RemoteControlFrame& frame,
                   std::string& error_message) const {
        std::lock_guard<std::mutex> write_lock(connection->write_mutex);

        int fd = -1;
        {
            std::lock_guard<std::mutex> state_lock(connection->state_mutex);
            fd = connection->fd;
        }
        if (fd < 0) {
            error_message = "Connection is closed";
            return false;
        }

        if (!writeRemoteFrameToFd(fd, frame)) {
            error_message = socketErrorString("Failed to write remote frame");
            return false;
        }
        return true;
    }

    void readerLoop(std::shared_ptr<Connection> connection) {
        while (running_.load() && connection->running.load()) {
            RemoteControlFrame frame;
            if (!readRemoteFrameFromFd(connection->fd, frame)) {
                break;
            }

            {
                std::lock_guard<std::mutex> state_lock(connection->state_mutex);
                connection->has_last_heartbeat = true;
                connection->last_heartbeat = std::chrono::system_clock::now();
            }

            if (frame.kind == kRemoteFrameKindResponse) {
                PendingResponse pending_response;
                try {
                    pending_response.response_type = msgTypeFromString(frame.type);
                } catch (...) {
                    pending_response.response_type = MsgType::ERROR;
                }
                pending_response.response_payload = frame.payload;
                pending_response.ready = true;

                std::lock_guard<std::mutex> pending_lock(connection->pending_mutex);
                auto it = connection->pending.find(frame.request_id);
                if (it != connection->pending.end()) {
                    it->second = pending_response;
                    connection->pending_cv.notify_all();
                }
                continue;
            }

            if (frame.kind == kRemoteFrameKindEvent) {
                handleEvent(connection, frame);
                continue;
            }

            if (frame.kind == kRemoteFrameKindHeartbeat) {
                continue;
            }
        }

        {
            std::lock_guard<std::mutex> state_lock(connection->state_mutex);
            connection->connected = false;
            if (connection->last_error.empty()) {
                connection->last_error = "Persistent control-plane connection closed";
            }
        }

        closeFd(connection->fd);
        connection->running = false;

        {
            std::lock_guard<std::mutex> pending_lock(connection->pending_mutex);
            for (auto& [request_id, pending] : connection->pending) {
                (void)request_id;
                pending.ready = true;
                pending.response_type = MsgType::ERROR;
                pending.response_payload = R"({"message":"connection closed"})";
            }
        }
        connection->pending_cv.notify_all();
    }

    void handleEvent(const std::shared_ptr<Connection>& connection,
                     const RemoteControlFrame& frame) {
        if (frame.type == kRemoteEventResourceSnapshot) {
            try {
                NodeResourceSnapshot snapshot = NodeResourceSnapshot::fromJson(frame.payload);
                snapshot.online = true;
                snapshot.updated_at = currentTimestamp();
                std::lock_guard<std::mutex> state_lock(connection->state_mutex);
                connection->snapshot = snapshot;
                connection->last_error.clear();
            } catch (...) {
            }
            return;
        }

        if (frame.type == kRemoteEventTaskState) {
            try {
                TaskDetailResponse task = TaskDetailResponse::fromJson(frame.payload);
                std::lock_guard<std::mutex> state_lock(connection->state_mutex);
                connection->task_cache[task.id] = task;
            } catch (...) {
            }
            return;
        }

        if (frame.type == kRemoteEventServiceStatus) {
            try {
                ServiceStatusResponse service_status =
                    ServiceStatusResponse::fromJson(frame.payload);
                std::lock_guard<std::mutex> state_lock(connection->state_mutex);
                connection->service_status = service_status;
                connection->last_error.clear();
            } catch (...) {
            }
            return;
        }

        if (frame.type == kRemoteEventWorkerStatus) {
            std::lock_guard<std::mutex> state_lock(connection->state_mutex);
            connection->last_error.clear();
            return;
        }

        if (frame.type == kRemoteEventSessionGoingAway) {
            stopConnection(connection, "worker requested session shutdown");
        }
    }

    void stopConnection(const std::shared_ptr<Connection>& connection,
                        const std::string& error_message) const {
        if (!connection) {
            return;
        }

        connection->running = false;
        {
            std::lock_guard<std::mutex> state_lock(connection->state_mutex);
            if (!error_message.empty()) {
                connection->last_error = error_message;
            }
            connection->connected = false;
        }

        closeFd(connection->fd);

        {
            std::lock_guard<std::mutex> pending_lock(connection->pending_mutex);
            for (auto& [request_id, pending] : connection->pending) {
                (void)request_id;
                pending.ready = true;
                pending.response_type = MsgType::ERROR;
                pending.response_payload = R"({"message":"connection stopped"})";
            }
        }
        connection->pending_cv.notify_all();

        if (connection->reader_thread.joinable() &&
            connection->reader_thread.get_id() != std::this_thread::get_id()) {
            connection->reader_thread.join();
        }
    }

    ClusterConfig cluster_config_;

    mutable std::mutex connections_mutex_;
    std::map<std::string, std::shared_ptr<Connection>> connections_;

    std::atomic<bool> running_{false};
    int listen_fd_ = -1;
    std::thread accept_thread_;
    std::thread maintenance_thread_;
    std::atomic<uint64_t> next_request_id_{1};
    mutable std::string last_global_error_;
};

std::unique_ptr<RemoteTransport> createPersistentRemoteTransport(
    const ClusterConfig& cluster_config) {
    return std::make_unique<PersistentRemoteTransport>(cluster_config);
}

} // namespace myqueue
