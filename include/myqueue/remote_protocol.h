/**
 * @file remote_protocol.h
 * @brief Persistent TCP control-plane frame definitions
 */

#ifndef MYQUEUE_REMOTE_PROTOCOL_H
#define MYQUEUE_REMOTE_PROTOCOL_H

#include <cstdint>
#include <string>

namespace myqueue {

struct RemoteControlFrame {
    std::string kind;
    std::string request_id;
    std::string type;
    std::string payload;

    std::string toJson() const;
    static RemoteControlFrame fromJson(const std::string& json);
};

struct RemoteControlHello {
    std::string role;
    std::string node_name;
    std::string hostname;
    std::string topology;
    std::string token;
    int protocol_version = 1;

    std::string toJson() const;
    static RemoteControlHello fromJson(const std::string& json);
};

constexpr const char* kRemoteFrameKindHello = "hello";
constexpr const char* kRemoteFrameKindRequest = "request";
constexpr const char* kRemoteFrameKindResponse = "response";
constexpr const char* kRemoteFrameKindEvent = "event";
constexpr const char* kRemoteFrameKindHeartbeat = "heartbeat";

constexpr const char* kRemoteEventResourceSnapshot = "RESOURCE_SNAPSHOT";
constexpr const char* kRemoteEventTaskState = "TASK_STATE";
constexpr const char* kRemoteEventServiceStatus = "SERVICE_STATUS";
constexpr const char* kRemoteEventWorkerStatus = "WORKER_STATUS";
constexpr const char* kRemoteEventSessionGoingAway = "SESSION_GOING_AWAY";

} // namespace myqueue

#endif // MYQUEUE_REMOTE_PROTOCOL_H
