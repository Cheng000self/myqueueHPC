/**
 * @file remote_protocol.cpp
 * @brief Persistent TCP control-plane frame serialization
 */

#include "myqueue/remote_protocol.h"
#include "myqueue/errors.h"
#include "json.hpp"

namespace myqueue {

using json = nlohmann::json;

std::string RemoteControlFrame::toJson() const {
    json j;
    j["kind"] = kind;
    j["request_id"] = request_id;
    j["type"] = type;

    try {
        j["payload"] = json::parse(payload);
    } catch (...) {
        j["payload"] = payload;
    }

    return j.dump();
}

RemoteControlFrame RemoteControlFrame::fromJson(const std::string& json_str) {
    try {
        json j = json::parse(json_str);

        RemoteControlFrame frame;
        frame.kind = j.value("kind", "");
        frame.request_id = j.value("request_id", "");
        frame.type = j.value("type", "");

        if (j.contains("payload")) {
            if (j["payload"].is_string()) {
                frame.payload = j["payload"].get<std::string>();
            } else {
                frame.payload = j["payload"].dump();
            }
        } else {
            frame.payload = "{}";
        }

        return frame;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                               std::string("Failed to parse remote frame: ") + e.what());
    }
}

std::string RemoteControlHello::toJson() const {
    json j;
    j["role"] = role;
    j["node_name"] = node_name;
    j["hostname"] = hostname;
    j["topology"] = topology;
    j["token"] = token;
    j["protocol_version"] = protocol_version;
    return j.dump();
}

RemoteControlHello RemoteControlHello::fromJson(const std::string& json_str) {
    try {
        json j = json::parse(json_str);

        RemoteControlHello hello;
        hello.role = j.value("role", "");
        hello.node_name = j.value("node_name", "");
        hello.hostname = j.value("hostname", "");
        hello.topology = j.value("topology", "");
        hello.token = j.value("token", "");
        hello.protocol_version = j.value("protocol_version", 1);
        return hello;
    } catch (const json::exception& e) {
        throw MyQueueException(ErrorCode::FILE_PARSE_ERROR,
                               std::string("Failed to parse remote hello: ") + e.what());
    }
}

} // namespace myqueue
