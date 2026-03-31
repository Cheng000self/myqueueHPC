/**
 * @file test_remote_control.cpp
 * @brief Integration tests for the persistent TCP control plane
 */

#include <gtest/gtest.h>

#include "myqueue/cluster_config.h"
#include "myqueue/config.h"
#include "myqueue/protocol.h"
#include "myqueue/remote_transport.h"
#include "myqueue/server.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace myqueue {
namespace testing {

namespace {

int reserveFreeTcpPort() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0;
    }

    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return 0;
    }

    socklen_t len = sizeof(addr);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        close(fd);
        return 0;
    }

    const int port = ntohs(addr.sin_port);
    close(fd);
    return port;
}

bool waitForCondition(const std::function<bool()>& condition, int timeout_ms = 4000) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return condition();
}

} // namespace

class RemoteControlIntegrationTest : public ::testing::Test {
protected:
    void SetUp() override {
        test_dir_ = "/tmp/myqueue_remote_control_test_" + std::to_string(getpid());
        std::string cmd = "rm -rf " + test_dir_ + " && mkdir -p " + test_dir_;
        (void)system(cmd.c_str());
    }

    void TearDown() override {
        if (worker_) {
            worker_->stop();
            worker_.reset();
        }
        if (transport_) {
            transport_->stop();
            transport_.reset();
        }

        std::string cmd = "rm -rf " + test_dir_;
        (void)system(cmd.c_str());
    }

    Config makeWorkerConfig(const std::string& topology, int port) {
        Config config;
        config.socket_path = test_dir_ + "/worker.sock";
        config.data_dir = test_dir_ + "/worker_data";
        config.log_dir = test_dir_ + "/worker_logs";
        config.enable_logging = false;
        config.enable_job_log = false;
        config.total_cpus = 4;
        config.total_gpus = 2;
        config.cluster_node_name = "node-test";
        config.remote_control_enabled = true;
        config.remote_control_topology = topology;
        config.remote_control_listen_host = "127.0.0.1";
        config.remote_control_port = port;
        config.remote_control_connect_host = "127.0.0.1";
        config.remote_control_connect_port = port;
        config.remote_control_heartbeat_interval_ms = 200;
        config.remote_control_connect_timeout_ms = 1000;
        config.remote_control_request_timeout_ms = 2000;
        config.remote_control_reconnect_initial_ms = 100;
        config.remote_control_reconnect_max_ms = 500;
        return config;
    }

    ClusterConfig makeClusterConfig(const std::string& topology, int port) {
        ClusterConfig cluster;
        cluster.control_plane.mode = "persistent_tcp";
        cluster.control_plane.topology = topology;
        cluster.control_plane.fallback_to_ssh = false;
        cluster.control_plane.listen_host = "127.0.0.1";
        cluster.control_plane.advertise_host = "127.0.0.1";
        cluster.control_plane.port = port;
        cluster.control_plane.connect_timeout_ms = 1000;
        cluster.control_plane.request_timeout_ms = 2000;
        cluster.control_plane.heartbeat_interval_ms = 200;
        cluster.control_plane.reconnect_initial_ms = 100;
        cluster.status_sync.mode = "control_plane_push";

        ClusterNodeConfig node;
        node.name = "node-test";
        node.hostname = "node-test";
        node.ssh_host = "127.0.0.1";
        node.control_host = "127.0.0.1";
        node.control_port = port;
        node.control_enabled = true;
        node.enabled = true;
        node.total_cpus = 4;
        node.total_gpus = 2;
        cluster.nodes = {node};
        return cluster;
    }

    std::string test_dir_;
    std::unique_ptr<Server> worker_;
    std::unique_ptr<RemoteTransport> transport_;
};

TEST_F(RemoteControlIntegrationTest, CentralToWorkerPersistentTransportQueriesResources) {
    const int port = reserveFreeTcpPort();
    ASSERT_GT(port, 0);

    worker_ = std::make_unique<Server>(makeWorkerConfig("central_to_worker", port));
    ASSERT_TRUE(worker_->start());

    transport_ = createPersistentRemoteTransport(makeClusterConfig("central_to_worker", port));
    ASSERT_TRUE(transport_->start());

    ASSERT_TRUE(waitForCondition([this]() {
        return transport_->isNodeConnected("node-test") &&
               transport_->getCachedSnapshot("node-test").has_value() &&
               transport_->getCachedServiceStatus("node-test").has_value();
    }));

    const ClusterNodeConfig node = makeClusterConfig("central_to_worker", port).nodes.front();
    MsgType response_type = MsgType::ERROR;
    std::string response_payload;
    std::string error_message;
    ASSERT_TRUE(transport_->request(node,
                                    MsgType::GET_RESOURCE_STATUS,
                                    "{}",
                                    response_type,
                                    response_payload,
                                    error_message))
        << error_message;
    ASSERT_EQ(response_type, MsgType::OK);

    auto response = ResourceStatusResponse::fromJson(response_payload);
    ASSERT_EQ(response.mode, "worker");
    ASSERT_EQ(response.nodes.size(), 1u);
    EXPECT_EQ(response.nodes.front().node_name, "node-test");

    auto cached_status = transport_->getCachedServiceStatus("node-test");
    ASSERT_TRUE(cached_status.has_value());
    EXPECT_TRUE(cached_status->success);
    EXPECT_EQ(cached_status->role, "worker");
}

TEST_F(RemoteControlIntegrationTest, WorkerToCentralPersistentTransportAcceptsCallbackConnection) {
    const int port = reserveFreeTcpPort();
    ASSERT_GT(port, 0);

    transport_ = createPersistentRemoteTransport(makeClusterConfig("worker_to_central", port));
    ASSERT_TRUE(transport_->start());

    worker_ = std::make_unique<Server>(makeWorkerConfig("worker_to_central", port));
    ASSERT_TRUE(worker_->start());

    ASSERT_TRUE(waitForCondition([this]() {
        return transport_->isNodeConnected("node-test") &&
               transport_->getCachedSnapshot("node-test").has_value() &&
               transport_->getCachedServiceStatus("node-test").has_value();
    }));

    const ClusterNodeConfig node = makeClusterConfig("worker_to_central", port).nodes.front();
    MsgType response_type = MsgType::ERROR;
    std::string response_payload;
    std::string error_message;
    ASSERT_TRUE(transport_->request(node,
                                    MsgType::GET_RESOURCE_STATUS,
                                    "{}",
                                    response_type,
                                    response_payload,
                                    error_message))
        << error_message;
    ASSERT_EQ(response_type, MsgType::OK);

    auto cached = transport_->getCachedSnapshot("node-test");
    ASSERT_TRUE(cached.has_value());
    EXPECT_TRUE(cached->online);
    EXPECT_EQ(cached->node_name, "node-test");

    auto cached_status = transport_->getCachedServiceStatus("node-test");
    ASSERT_TRUE(cached_status.has_value());
    EXPECT_TRUE(cached_status->success);
    EXPECT_EQ(cached_status->node_name, "node-test");
}

} // namespace testing
} // namespace myqueue
