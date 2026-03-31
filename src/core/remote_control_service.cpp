/**
 * @file remote_control_service.cpp
 * @brief Worker-side persistent TCP control-plane service
 */

#include "myqueue/remote_control_service.h"
#include "myqueue/errors.h"
#include "myqueue/remote_protocol.h"
#include "myqueue/service_runtime.h"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <netdb.h>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/types.h>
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

std::string getLocalHostnameString() {
    char hostname[256] = {0};
    if (gethostname(hostname, sizeof(hostname)) == 0) {
        return hostname;
    }
    return "unknown";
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
    std::string last_bind_error;
    for (struct addrinfo* it = result; it != nullptr; it = it->ai_next) {
        int fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) {
            last_bind_error = "socket() failed: " + std::string(std::strerror(errno));
            continue;
        }

        int opt = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        if (bind(fd, it->ai_addr, it->ai_addrlen) != 0) {
            last_bind_error = "bind(" +
                              (host.empty() ? std::string("*") : host) + ":" + service +
                              ") failed: " + std::string(std::strerror(errno));
            close(fd);
            continue;
        }
        if (listen(fd, 8) != 0) {
            last_bind_error = "listen(" +
                              (host.empty() ? std::string("*") : host) + ":" + service +
                              ") failed: " + std::string(std::strerror(errno));
            close(fd);
            continue;
        }
        listen_fd = fd;
        break;
    }

    freeaddrinfo(result);

    if (!listen_fd.has_value() && error_message.empty()) {
        error_message = last_bind_error.empty()
            ? ("Failed to bind/listen on " +
               (host.empty() ? std::string("*") : host) + ":" + service)
            : last_bind_error;
    }

    return listen_fd;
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

} // namespace

struct RemoteControlService::Session {
    int fd = -1;
    std::atomic<bool> active{false};
    mutable std::mutex write_mutex;
    std::thread request_thread;
};

RemoteControlService::RemoteControlService(const Config& config,
                                           RequestHandler request_handler,
                                           ResourceSnapshotProvider resource_provider,
                                           TaskSnapshotProvider task_provider,
                                           ServiceStatusProvider service_status_provider)
    : config_(config)
    , request_handler_(std::move(request_handler))
    , resource_provider_(std::move(resource_provider))
    , task_provider_(std::move(task_provider))
    , service_status_provider_(std::move(service_status_provider)) {}

RemoteControlService::~RemoteControlService() {
    stop();
}

bool RemoteControlService::start() {
    if (!config_.remote_control_enabled) {
        std::lock_guard<std::mutex> lock(start_error_mutex_);
        last_start_error_.clear();
        return true;
    }

    if (running_.exchange(true)) {
        return true;
    }

    if (config_.remote_control_topology == "central_to_worker") {
        if (!startListener()) {
            running_ = false;
            return false;
        }
    } else if (config_.remote_control_topology == "worker_to_central") {
        std::lock_guard<std::mutex> lock(start_error_mutex_);
        last_start_error_.clear();
        connector_thread_ = std::thread(&RemoteControlService::connectorLoop, this);
    } else {
        std::lock_guard<std::mutex> lock(start_error_mutex_);
        last_start_error_ = "Unsupported remote control topology: " +
                            config_.remote_control_topology;
        running_ = false;
        return false;
    }

    publisher_thread_ = std::thread(&RemoteControlService::publishLoop, this);
    return true;
}

void RemoteControlService::stop() {
    if (!running_.exchange(false)) {
        return;
    }

    closeFd(listen_fd_);

    auto session = currentSession();
    if (session) {
        stopSession(session, "service stopped");
    }

    if (listener_thread_.joinable()) {
        listener_thread_.join();
    }
    if (connector_thread_.joinable()) {
        connector_thread_.join();
    }
    if (publisher_thread_.joinable()) {
        publisher_thread_.join();
    }
}

bool RemoteControlService::startListener() {
    std::string error_message;
    auto listen_fd = createListenSocket(config_.remote_control_listen_host,
                                        config_.remote_control_port,
                                        error_message);
    if (!listen_fd.has_value()) {
        std::lock_guard<std::mutex> lock(start_error_mutex_);
        last_start_error_ = error_message;
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(start_error_mutex_);
        last_start_error_.clear();
    }
    listen_fd_ = *listen_fd;
    listener_thread_ = std::thread(&RemoteControlService::acceptLoop, this);
    return true;
}

void RemoteControlService::acceptLoop() {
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

        if (!establishAcceptedSession(client_fd)) {
            close(client_fd);
        }
    }
}

void RemoteControlService::connectorLoop() {
    int backoff_ms = std::max(100, config_.remote_control_reconnect_initial_ms);

    while (running_.load()) {
        if (currentSession()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            continue;
        }

        std::string error_message;
        auto session = establishOutboundSession(error_message);
        if (session) {
            replaceSession(session);
            backoff_ms = std::max(100, config_.remote_control_reconnect_initial_ms);
            continue;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
        backoff_ms = std::min(std::max(backoff_ms * 2, 100),
                              std::max(config_.remote_control_reconnect_max_ms, backoff_ms));
    }
}

void RemoteControlService::publishLoop() {
    std::shared_ptr<Session> last_session;
    std::string last_resource_json;
    std::map<uint64_t, std::string> last_task_json;

    const int interval_ms = std::max(250, config_.remote_control_heartbeat_interval_ms);
    while (running_.load()) {
        auto session = currentSession();
        if (!session || !session->active.load()) {
            last_session.reset();
            last_resource_json.clear();
            last_task_json.clear();
            std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
            continue;
        }

        if (session != last_session) {
            last_session = session;
            last_resource_json.clear();
            last_task_json.clear();
        }

        NodeResourceSnapshot snapshot = resource_provider_();
        snapshot.updated_at = currentTimestamp();
        const std::string snapshot_json = snapshot.toJson();
        if (snapshot_json != last_resource_json) {
            if (!sendFrame(session, kRemoteFrameKindEvent,
                           kRemoteEventResourceSnapshot, snapshot_json)) {
                stopSession(session, "failed to publish resource snapshot");
                continue;
            }
            last_resource_json = snapshot_json;
        }

        if (service_status_provider_) {
            ServiceStatusResponse service_status = service_status_provider_();
            if (!sendFrame(session,
                           kRemoteFrameKindEvent,
                           kRemoteEventServiceStatus,
                           service_status.toJson())) {
                stopSession(session, "failed to publish service status");
                continue;
            }
        }

        for (const auto& task : task_provider_()) {
            const std::string task_json = task.toJson();
            auto it = last_task_json.find(task.id);
            if (it == last_task_json.end() || it->second != task_json) {
                if (!sendFrame(session, kRemoteFrameKindEvent,
                               kRemoteEventTaskState, task_json)) {
                    stopSession(session, "failed to publish task state");
                    break;
                }
                last_task_json[task.id] = task_json;
            }
        }

        (void)sendFrame(session, kRemoteFrameKindHeartbeat, "HEARTBEAT", "{}");
        std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    }
}

void RemoteControlService::requestLoop(std::shared_ptr<Session> session) {
    while (running_.load() && session->active.load()) {
        RemoteControlFrame frame;
        if (!readRemoteFrameFromFd(session->fd, frame)) {
            break;
        }

        if (frame.kind != kRemoteFrameKindRequest) {
            continue;
        }

        MsgType request_type = MsgType::ERROR;
        try {
            request_type = msgTypeFromString(frame.type);
        } catch (...) {
            continue;
        }

        RemoteControlFrame response;
        response.kind = kRemoteFrameKindResponse;
        response.request_id = frame.request_id;

        try {
            response.type = msgTypeToString(MsgType::OK);
            response.payload = request_handler_(request_type, frame.payload);
        } catch (const MyQueueException& e) {
            ErrorResponse error;
            error.code = static_cast<int>(e.code());
            error.message = e.message();
            response.type = msgTypeToString(MsgType::ERROR);
            response.payload = error.toJson();
        } catch (const std::exception& e) {
            ErrorResponse error;
            error.code = static_cast<int>(ErrorCode::IPC_PROTOCOL_ERROR);
            error.message = e.what();
            response.type = msgTypeToString(MsgType::ERROR);
            response.payload = error.toJson();
        }

        if (!sendFrame(session, response.kind, response.type, response.payload, response.request_id)) {
            break;
        }
    }

    stopSession(session, "session closed");
}

bool RemoteControlService::establishAcceptedSession(int client_fd) {
    RemoteControlFrame hello_frame;
    if (!readRemoteFrameFromFd(client_fd, hello_frame) ||
        hello_frame.kind != kRemoteFrameKindHello) {
        return false;
    }

    RemoteControlHello hello = RemoteControlHello::fromJson(hello_frame.payload);
    if (hello.role != "central") {
        return false;
    }
    if (!config_.remote_control_auth_token.empty() &&
        hello.token != config_.remote_control_auth_token) {
        return false;
    }

    RemoteControlFrame response;
    response.kind = kRemoteFrameKindHello;
    response.type = "HELLO";
    RemoteControlHello response_hello;
    response_hello.role = "worker";
    response_hello.node_name = config_.cluster_node_name;
    response_hello.hostname = getLocalHostnameString();
    response_hello.topology = config_.remote_control_topology;
    response_hello.protocol_version = 1;
    response.payload = response_hello.toJson();

    if (!writeRemoteFrameToFd(client_fd, response)) {
        return false;
    }

    auto session = std::make_shared<Session>();
    session->fd = client_fd;
    session->active = true;
    session->request_thread = std::thread(&RemoteControlService::requestLoop, this, session);
    replaceSession(session);
    return true;
}

std::shared_ptr<RemoteControlService::Session>
RemoteControlService::establishOutboundSession(std::string& error_message) {
    if (config_.remote_control_connect_host.empty() || config_.remote_control_connect_port <= 0) {
        error_message = "remote_control_connect_host or remote_control_connect_port is not configured";
        return nullptr;
    }

    auto fd = connectTcpSocket(config_.remote_control_connect_host,
                               config_.remote_control_connect_port,
                               std::max(1, config_.remote_control_connect_timeout_ms),
                               error_message);
    if (!fd.has_value()) {
        return nullptr;
    }

    RemoteControlFrame hello_frame;
    hello_frame.kind = kRemoteFrameKindHello;
    hello_frame.type = "HELLO";
    RemoteControlHello hello;
    hello.role = "worker";
    hello.node_name = config_.cluster_node_name;
    hello.hostname = getLocalHostnameString();
    hello.topology = config_.remote_control_topology;
    hello.token = config_.remote_control_auth_token;
    hello.protocol_version = 1;
    hello_frame.payload = hello.toJson();

    if (!writeRemoteFrameToFd(*fd, hello_frame)) {
        closeFd(*fd);
        error_message = "Failed to send hello frame";
        return nullptr;
    }

    RemoteControlFrame response;
    if (!readRemoteFrameFromFd(*fd, response) ||
        response.kind != kRemoteFrameKindHello) {
        closeFd(*fd);
        error_message = "Failed to receive hello response";
        return nullptr;
    }

    auto session = std::make_shared<Session>();
    session->fd = *fd;
    session->active = true;
    session->request_thread = std::thread(&RemoteControlService::requestLoop, this, session);
    return session;
}

void RemoteControlService::replaceSession(const std::shared_ptr<Session>& session) {
    auto old_session = currentSession();
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        session_ = session;
    }

    if (old_session && old_session != session) {
        stopSession(old_session, "replaced by newer session");
    }
}

std::shared_ptr<RemoteControlService::Session> RemoteControlService::currentSession() const {
    std::lock_guard<std::mutex> lock(session_mutex_);
    return session_;
}

void RemoteControlService::stopSession(const std::shared_ptr<Session>& session,
                                       const std::string& reason) {
    (void)reason;
    if (!session) {
        return;
    }

    session->active = false;
    closeFd(session->fd);

    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        if (session_ == session) {
            session_.reset();
        }
    }

    if (session->request_thread.joinable() &&
        session->request_thread.get_id() != std::this_thread::get_id()) {
        session->request_thread.join();
    }
}

std::string RemoteControlService::lastStartError() const {
    std::lock_guard<std::mutex> lock(start_error_mutex_);
    return last_start_error_;
}

bool RemoteControlService::sendFrame(const std::shared_ptr<Session>& session,
                                     const std::string& kind,
                                     const std::string& type,
                                     const std::string& payload) const {
    return sendFrame(session, kind, type, payload, "");
}

bool RemoteControlService::sendFrame(const std::shared_ptr<Session>& session,
                                     const std::string& kind,
                                     const std::string& type,
                                     const std::string& payload,
                                     const std::string& request_id) const {
    if (!session || !session->active.load()) {
        return false;
    }

    std::lock_guard<std::mutex> write_lock(session->write_mutex);
    if (session->fd < 0) {
        return false;
    }

    RemoteControlFrame frame;
    frame.kind = kind;
    frame.request_id = request_id;
    frame.type = type;
    frame.payload = payload;
    return writeRemoteFrameToFd(session->fd, frame);
}

} // namespace myqueue
