/**
 * @file test_cluster_server.cpp
 * @brief Targeted tests for central-server cluster state handling
 */

#include <gtest/gtest.h>

#include "myqueue/cluster_server.h"
#include "myqueue/errors.h"
#include "myqueue/protocol.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <map>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

namespace myqueue {
namespace testing {

class FakeClusterServer : public ClusterServer {
public:
    FakeClusterServer(const Config& config,
                      const ClusterConfig& cluster_config,
                      const std::string& executable_path,
                      const std::string& cluster_config_path)
        : ClusterServer(config, cluster_config, executable_path, cluster_config_path) {}

    using ClusterServer::handleDelete;
    using ClusterServer::handleDeleteAll;
    using ClusterServer::handleGetSystemLog;
    using ClusterServer::handleGetServiceStatus;
    using ClusterServer::handlePause;
    using ClusterServer::handleResume;
    using ClusterServer::handleSubmit;
    using ClusterServer::dispatchPendingTasksOnce;
    using ClusterServer::setNodeSnapshotsForTesting;
    using ClusterServer::syncTaskFromRemote;
    using ClusterServer::taskQueue;

    void pushRemoteResult(const RemoteCommandExecutionResult& result) {
        remote_results_.push_back(result);
    }

protected:
    RemoteCommandExecutionResult executeRemoteCommand(
        const ClusterNodeConfig& node,
        int connect_timeout_sec,
        const std::string& remote_command) const override {
        (void)node;
        (void)connect_timeout_sec;
        (void)remote_command;

        if (remote_results_.empty()) {
            RemoteCommandExecutionResult result;
            result.exit_code = 1;
            result.raw_output = "no fake remote result queued";
            return result;
        }

        auto result = remote_results_.front();
        remote_results_.pop_front();
        return result;
    }

private:
    mutable std::deque<RemoteCommandExecutionResult> remote_results_;
};

class ClusterServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        test_dir_ = "/tmp/myqueue_cluster_server_test_" + std::to_string(getpid());
        std::string cmd = "rm -rf " + test_dir_ + " && mkdir -p " + test_dir_;
        (void)system(cmd.c_str());

        config_.socket_path = test_dir_ + "/central.sock";
        config_.data_dir = test_dir_ + "/data";
        config_.log_dir = test_dir_ + "/logs";
        config_.enable_logging = false;

        cluster_config_.central_socket_path = config_.socket_path;
        cluster_config_.central_data_dir = config_.data_dir;
        cluster_config_.central_log_dir = config_.log_dir;
        cluster_config_.ssh_connect_timeout_sec = 1;

        ClusterNodeConfig node;
        node.name = "node1";
        node.hostname = "node1";
        node.ssh_host = "node1";
        node.enabled = true;
        node.total_cpus = 64;
        node.total_gpus = 8;
        cluster_config_.nodes = {node};

        server_ = std::make_unique<FakeClusterServer>(
            config_,
            cluster_config_,
            "/usr/bin/myqueue",
            test_dir_ + "/cluster.json");
    }

    void TearDown() override {
        server_.reset();
        std::string cmd = "rm -rf " + test_dir_;
        (void)system(cmd.c_str());
    }

    uint64_t submitTask(const std::string& preferred_node = "") {
        SubmitRequest req;
        req.script_path = test_dir_ + "/job.sh";
        req.workdir = test_dir_;
        req.ncpu = 1;
        req.ngpu = 1;
        req.preferred_node = preferred_node;
        return server_->taskQueue().submit(req);
    }

    uint64_t submitTask(const SubmitRequest& req) {
        return server_->taskQueue().submit(req);
    }

    std::string createScriptFile(const std::string& name = "job.sh") const {
        const std::string path = test_dir_ + "/" + name;
        std::ofstream script(path);
        script << "#!/bin/bash\nexit 0\n";
        script.close();
        chmod(path.c_str(), 0755);
        return path;
    }

    NodeResourceSnapshot makeSnapshot(const std::string& node_name,
                                      const std::vector<int>& available_cpus,
                                      const std::vector<int>& available_gpus) const {
        NodeResourceSnapshot snapshot;
        snapshot.node_name = node_name;
        snapshot.hostname = node_name;
        snapshot.online = true;
        snapshot.available_cpus = available_cpus;
        snapshot.available_gpus = available_gpus;
        snapshot.total_cpus = 64;
        snapshot.total_gpus = 8;
        snapshot.updated_at = "2026-03-30 12:00:00";
        return snapshot;
    }

    RemoteCommandExecutionResult makeJsonResult(const std::string& payload) const {
        RemoteCommandExecutionResult result;
        result.exit_code = 0;
        result.has_json = true;
        result.json_payload = payload;
        return result;
    }

    TaskDetailResponse makeRunningTaskDetail(uint64_t remote_task_id,
                                             const std::string& workdir,
                                             const std::vector<int>& cpus,
                                             const std::vector<int>& gpus) const {
        TaskDetailResponse detail;
        detail.found = true;
        detail.id = remote_task_id;
        detail.status = "running";
        detail.script = test_dir_ + "/job.sh";
        detail.workdir = workdir;
        detail.ncpu = static_cast<int>(cpus.size());
        detail.ngpu = static_cast<int>(gpus.size());
        detail.allocated_cpus = cpus;
        detail.allocated_gpus = gpus;
        detail.pid = 1234;
        detail.start_time = "2026-03-30 12:00:00";
        return detail;
    }

    TaskDetailResponse makePendingTaskDetail(uint64_t remote_task_id,
                                             const std::string& workdir,
                                             int ncpu = 1,
                                             int ngpu = 1) const {
        TaskDetailResponse detail;
        detail.found = true;
        detail.id = remote_task_id;
        detail.status = "pending";
        detail.script = test_dir_ + "/job.sh";
        detail.workdir = workdir;
        detail.ncpu = ncpu;
        detail.ngpu = ngpu;
        detail.pid = 0;
        return detail;
    }

    void markDispatched(uint64_t id,
                        TaskStatus status = TaskStatus::RUNNING,
                        const std::string& last_error = "") {
        const std::optional<std::chrono::system_clock::time_point> start_time =
            std::chrono::system_clock::now();
        ASSERT_TRUE(server_->taskQueue().setTaskDispatched(id, "node1", 42));
        ASSERT_TRUE(server_->taskQueue().syncRemoteState(
            id,
            status,
            1234,
            {0},
            {0},
            0,
            start_time,
            std::nullopt,
            last_error));
        server_->taskQueue().save();
    }

    void rebuildServer() {
        server_ = std::make_unique<FakeClusterServer>(
            config_,
            cluster_config_,
            "/usr/bin/myqueue",
            test_dir_ + "/cluster.json");
    }

    std::string test_dir_;
    Config config_;
    ClusterConfig cluster_config_;
    std::unique_ptr<FakeClusterServer> server_;
};

TEST_F(ClusterServerTest, DeleteAllKeepsTaskWhenRemoteDeleteFails) {
    uint64_t id = submitTask();
    markDispatched(id);

    RemoteCommandExecutionResult result;
    result.exit_code = 1;
    result.raw_output = "worker unavailable";
    server_->pushRemoteResult(result);

    auto response = DeleteAllResponse::fromJson(server_->handleDeleteAll());
    EXPECT_EQ(response.deleted_count, 0);
    EXPECT_EQ(response.delete_failed_count, 1);
    EXPECT_EQ(response.remote_delete_failures, 1);
    ASSERT_EQ(response.failed_task_ids.size(), 1u);
    EXPECT_EQ(response.failed_task_ids[0], id);

    auto task = server_->taskQueue().getTask(id);
    ASSERT_TRUE(task.has_value());
    EXPECT_EQ(task->last_error, "Remote delete failed: worker unavailable");
}

TEST_F(ClusterServerTest, DeleteTaskRemovesTaskAfterRemoteDeleteSucceeds) {
    uint64_t id = submitTask();
    markDispatched(id);

    RemoteCommandExecutionResult result;
    result.exit_code = 0;
    result.has_json = true;
    result.json_payload = "{}";
    server_->pushRemoteResult(result);

    DeleteRequest req;
    req.task_ids = {id};
    auto response = DeleteResponse::fromJson(server_->handleDelete(req.toJson()));
    ASSERT_EQ(response.results.size(), 1u);
    EXPECT_TRUE(response.results[0]);
    EXPECT_FALSE(server_->taskQueue().getTask(id).has_value());
}

TEST_F(ClusterServerTest, SyncRemoteNotFoundFailsTaskAfterSecondMiss) {
    uint64_t id = submitTask();
    markDispatched(id);

    TaskDetailResponse not_found;
    not_found.found = false;

    RemoteCommandExecutionResult first_result;
    first_result.exit_code = 0;
    first_result.has_json = true;
    first_result.json_payload = not_found.toJson();
    server_->pushRemoteResult(first_result);

    auto first_task = server_->taskQueue().getTask(id);
    ASSERT_TRUE(first_task.has_value());
    EXPECT_TRUE(server_->syncTaskFromRemote(*first_task));

    auto task_after_first = server_->taskQueue().getTask(id);
    ASSERT_TRUE(task_after_first.has_value());
    EXPECT_EQ(task_after_first->status, TaskStatus::RUNNING);
    EXPECT_EQ(task_after_first->last_error, "Remote task not found");

    RemoteCommandExecutionResult second_result = first_result;
    server_->pushRemoteResult(second_result);

    auto second_task = server_->taskQueue().getTask(id);
    ASSERT_TRUE(second_task.has_value());
    EXPECT_TRUE(server_->syncTaskFromRemote(*second_task));

    auto final_task = server_->taskQueue().getTask(id);
    ASSERT_TRUE(final_task.has_value());
    EXPECT_EQ(final_task->status, TaskStatus::FAILED);
    EXPECT_EQ(final_task->last_error, "Remote task not found");
    EXPECT_TRUE(final_task->end_time.has_value());

    TaskQueue reloaded(config_.data_dir);
    reloaded.load();
    auto persisted_task = reloaded.getTask(id);
    ASSERT_TRUE(persisted_task.has_value());
    EXPECT_EQ(persisted_task->status, TaskStatus::FAILED);
    EXPECT_EQ(persisted_task->last_error, "Remote task not found");
}

TEST_F(ClusterServerTest, PausePendingUndispatchedTaskLocally) {
    uint64_t id = submitTask();

    PauseRequest req;
    req.task_ids = {id};
    auto response = PauseResponse::fromJson(server_->handlePause(req.toJson()));

    ASSERT_EQ(response.results.size(), 1u);
    EXPECT_TRUE(response.results[0]);

    auto task = server_->taskQueue().getTask(id);
    ASSERT_TRUE(task.has_value());
    EXPECT_EQ(task->status, TaskStatus::PAUSED);
    EXPECT_EQ(task->pause_reason, "Paused by user");
}

TEST_F(ClusterServerTest, ResumePausedUndispatchedTaskLocally) {
    uint64_t id = submitTask();
    ASSERT_TRUE(server_->taskQueue().setTaskPaused(id, "Paused by user"));

    ResumeRequest req;
    req.task_ids = {id};
    auto response = ResumeResponse::fromJson(server_->handleResume(req.toJson()));

    ASSERT_EQ(response.results.size(), 1u);
    EXPECT_TRUE(response.results[0]);

    auto task = server_->taskQueue().getTask(id);
    ASSERT_TRUE(task.has_value());
    EXPECT_EQ(task->status, TaskStatus::PENDING);
}

TEST_F(ClusterServerTest, SyncRemotePausedTaskPreservesAutoPauseMetadata) {
    uint64_t id = submitTask();
    markDispatched(id);

    TaskDetailResponse paused;
    paused.found = true;
    paused.id = 42;
    paused.status = "paused";
    paused.script = test_dir_ + "/job.sh";
    paused.workdir = test_dir_;
    paused.pause_reason =
        "Automatically paused: external GPU process detected on GPU 3";
    paused.auto_paused = true;
    paused.paused_from_status = "running";
    paused.pause_conflicting_gpus = {3};
    paused.pause_time = "2026-03-27 12:00:00";

    RemoteCommandExecutionResult result;
    result.exit_code = 0;
    result.has_json = true;
    result.json_payload = paused.toJson();
    server_->pushRemoteResult(result);

    auto task = server_->taskQueue().getTask(id);
    ASSERT_TRUE(task.has_value());
    ASSERT_TRUE(server_->syncTaskFromRemote(*task));

    auto synced = server_->taskQueue().getTask(id);
    ASSERT_TRUE(synced.has_value());
    EXPECT_EQ(synced->status, TaskStatus::PAUSED);
    EXPECT_EQ(synced->pause_reason, paused.pause_reason);
    EXPECT_TRUE(synced->auto_paused);
    EXPECT_EQ(synced->paused_from_status, "running");
    EXPECT_EQ(synced->pause_conflicting_gpus, std::vector<int>({3}));
    EXPECT_TRUE(synced->pause_time.has_value());
}

TEST_F(ClusterServerTest, GetServiceStatusFallsBackToSshWorkerStatus) {
    ServiceStatusResponse worker_status;
    worker_status.success = true;
    worker_status.role = "worker";
    worker_status.hostname = "node1";
    worker_status.node_name = "node1";
    worker_status.service.running = true;
    worker_status.service.connectable = true;

    RemoteCommandExecutionResult result;
    result.exit_code = 0;
    result.has_json = true;
    result.json_payload = worker_status.toJson();
    server_->pushRemoteResult(result);

    auto response = ClusterServiceStatusResponse::fromJson(
        server_->handleGetServiceStatus(ServiceStatusQueryRequest{}.toJson()));
    ASSERT_EQ(response.nodes.size(), 1u);
    EXPECT_EQ(response.nodes.front().query_source, "ssh_fallback");
    EXPECT_TRUE(response.nodes.front().status.success);
    EXPECT_TRUE(response.nodes.front().status.service.running);
}

TEST_F(ClusterServerTest, GetServiceStatusReturnsUnavailableWhenPersistentRequired) {
    cluster_config_.control_plane.mode = "persistent_tcp";
    cluster_config_.control_plane.fallback_to_ssh = false;
    cluster_config_.control_plane.port = 46320;
    cluster_config_.nodes.front().control_enabled = true;
    cluster_config_.nodes.front().control_port = 46320;
    rebuildServer();

    ServiceStatusQueryRequest request;
    request.control_plane_mode = "persistent_tcp";
    request.fallback_to_ssh = false;

    auto response = ClusterServiceStatusResponse::fromJson(
        server_->handleGetServiceStatus(request.toJson()));
    ASSERT_EQ(response.nodes.size(), 1u);
    EXPECT_EQ(response.nodes.front().query_source, "unavailable");
    EXPECT_FALSE(response.nodes.front().status.success);
    EXPECT_FALSE(response.nodes.front().transport_error.empty());
}

TEST_F(ClusterServerTest, GetCentralSystemLogReadsLocalArchives) {
    config_.enable_logging = true;
    rebuildServer();

    std::string mkdir_cmd = "mkdir -p " + config_.log_dir + "/archive";
    ASSERT_EQ(std::system(mkdir_cmd.c_str()), 0);

    {
        std::ofstream archive_file(config_.log_dir + "/archive/central-20260101-120000.log");
        archive_file << "old central line\n";
    }
    {
        std::ofstream active_file(config_.log_dir + "/central.log");
        active_file << "active central line\n";
    }

    SystemLogRequest req;
    req.scope = "central";
    req.include_archives = true;

    const auto resp = SystemLogResponse::fromJson(server_->handleGetSystemLog(req.toJson()));
    EXPECT_TRUE(resp.found);
    EXPECT_EQ(resp.source, "local_file");
    EXPECT_TRUE(resp.archived);
    EXPECT_NE(resp.content.find("old central line"), std::string::npos);
    EXPECT_NE(resp.content.find("active central line"), std::string::npos);
}

TEST_F(ClusterServerTest, GetWorkerSystemLogFallsBackToSshWorkerctl) {
    SystemLogResponse worker_status;
    worker_status.found = true;
    worker_status.log_path = "/tmp/node1/server.log";
    worker_status.content = "worker system log\n";
    worker_status.source = "local_file";

    RemoteCommandExecutionResult result;
    result.exit_code = 0;
    result.has_json = true;
    result.json_payload = worker_status.toJson();
    server_->pushRemoteResult(result);

    SystemLogRequest req;
    req.scope = "worker";
    req.node_name = "node1";
    req.include_archives = true;

    const auto resp = SystemLogResponse::fromJson(server_->handleGetSystemLog(req.toJson()));
    EXPECT_TRUE(resp.found);
    EXPECT_EQ(resp.source, "ssh_fallback");
    EXPECT_EQ(resp.content, "worker system log\n");
}

TEST_F(ClusterServerTest, HandleSubmitRejectsMaintenanceNode) {
    cluster_config_.nodes.front().maintenance = true;
    rebuildServer();

    SubmitRequest req;
    req.script_path = createScriptFile();
    req.workdir = test_dir_;
    req.preferred_node = "node1";

    try {
        (void)server_->handleSubmit(req.toJson());
        FAIL() << "Expected maintenance node submission to fail";
    } catch (const MyQueueException& e) {
        EXPECT_NE(std::string(e.what()).find("maintenance"), std::string::npos);
    }
}

TEST_F(ClusterServerTest, HandleSubmitRejectsDisabledNode) {
    cluster_config_.nodes.front().enabled = false;
    rebuildServer();

    SubmitRequest req;
    req.script_path = createScriptFile();
    req.workdir = test_dir_;
    req.preferred_node = "node1";

    try {
        (void)server_->handleSubmit(req.toJson());
        FAIL() << "Expected disabled node submission to fail";
    } catch (const MyQueueException& e) {
        EXPECT_NE(std::string(e.what()).find("disabled"), std::string::npos);
    }
}

TEST_F(ClusterServerTest, DispatchPendingTasksOnceFillsFirstNodeCapacityBeforeMovingOn) {
    ClusterNodeConfig node2 = cluster_config_.nodes.front();
    node2.name = "node2";
    node2.hostname = "node2";
    node2.ssh_host = "node2";
    cluster_config_.nodes.push_back(node2);
    rebuildServer();

    const uint64_t id1 = submitTask();
    const uint64_t id2 = submitTask();
    const uint64_t id3 = submitTask();
    const uint64_t id4 = submitTask();

    server_->setNodeSnapshotsForTesting({
        {"node1", makeSnapshot("node1", {0, 1, 2, 3}, {0, 1})},
        {"node2", makeSnapshot("node2", {0, 1, 2, 3}, {0, 1})},
    });

    const std::vector<uint64_t> remote_ids = {101, 102, 103, 104};
    for (uint64_t remote_id : remote_ids) {
        SubmitResponse submit;
        submit.task_id = remote_id;
        server_->pushRemoteResult(makeJsonResult(submit.toJson()));
        server_->pushRemoteResult(
            makeJsonResult(makeRunningTaskDetail(remote_id, test_dir_, {0}, {0}).toJson()));
    }

    ASSERT_TRUE(server_->dispatchPendingTasksOnce());

    auto task1 = server_->taskQueue().getTask(id1);
    auto task2 = server_->taskQueue().getTask(id2);
    auto task3 = server_->taskQueue().getTask(id3);
    auto task4 = server_->taskQueue().getTask(id4);
    ASSERT_TRUE(task1.has_value());
    ASSERT_TRUE(task2.has_value());
    ASSERT_TRUE(task3.has_value());
    ASSERT_TRUE(task4.has_value());

    EXPECT_EQ(task1->assigned_node, "node1");
    EXPECT_EQ(task2->assigned_node, "node1");
    EXPECT_EQ(task3->assigned_node, "node2");
    EXPECT_EQ(task4->assigned_node, "node2");
}

TEST_F(ClusterServerTest, DispatchPendingTasksOnceHonorsStrictNodePin) {
    ClusterNodeConfig node2 = cluster_config_.nodes.front();
    node2.name = "node2";
    node2.hostname = "node2";
    node2.ssh_host = "node2";
    cluster_config_.nodes.push_back(node2);
    rebuildServer();

    const uint64_t id = submitTask("node2");
    server_->setNodeSnapshotsForTesting({
        {"node1", makeSnapshot("node1", {0, 1, 2, 3}, {0, 1})},
        {"node2", makeSnapshot("node2", {0, 1, 2, 3}, {0, 1})},
    });

    SubmitResponse submit;
    submit.task_id = 201;
    server_->pushRemoteResult(makeJsonResult(submit.toJson()));
    server_->pushRemoteResult(
        makeJsonResult(makeRunningTaskDetail(201, test_dir_, {0}, {0}).toJson()));

    ASSERT_TRUE(server_->dispatchPendingTasksOnce());

    auto task = server_->taskQueue().getTask(id);
    ASSERT_TRUE(task.has_value());
    EXPECT_EQ(task->assigned_node, "node2");
}

TEST_F(ClusterServerTest, DispatchPendingTasksOnceKeepsPinnedTaskPendingWhenPinnedNodeIsFull) {
    ClusterNodeConfig node2 = cluster_config_.nodes.front();
    node2.name = "node2";
    node2.hostname = "node2";
    node2.ssh_host = "node2";
    cluster_config_.nodes.push_back(node2);
    rebuildServer();

    const uint64_t id = submitTask("node1");
    server_->setNodeSnapshotsForTesting({
        {"node1", makeSnapshot("node1", {}, {})},
        {"node2", makeSnapshot("node2", {0, 1, 2, 3}, {0, 1})},
    });

    EXPECT_FALSE(server_->dispatchPendingTasksOnce());

    auto task = server_->taskQueue().getTask(id);
    ASSERT_TRUE(task.has_value());
    EXPECT_EQ(task->status, TaskStatus::PENDING);
    EXPECT_TRUE(task->assigned_node.empty());
    EXPECT_NE(task->last_error.find("No eligible cluster node"), std::string::npos);
}

TEST_F(ClusterServerTest, DispatchPendingTasksOnceReservesDispatchedPendingTasksAcrossRounds) {
    ClusterNodeConfig node2 = cluster_config_.nodes.front();
    node2.name = "node2";
    node2.hostname = "node2";
    node2.ssh_host = "node2";
    cluster_config_.nodes.push_back(node2);
    rebuildServer();

    const uint64_t already_dispatched = submitTask();
    ASSERT_TRUE(server_->taskQueue().setTaskDispatched(already_dispatched, "node1", 501));
    server_->taskQueue().save();

    const uint64_t next_task = submitTask();
    server_->setNodeSnapshotsForTesting({
        {"node1", makeSnapshot("node1", {0, 1, 2, 3}, {0, 1})},
        {"node2", makeSnapshot("node2", {0, 1, 2, 3}, {0, 1})},
    });

    SubmitResponse submit;
    submit.task_id = 502;
    server_->pushRemoteResult(makeJsonResult(submit.toJson()));
    server_->pushRemoteResult(
        makeJsonResult(makeRunningTaskDetail(502, test_dir_, {0}, {0}).toJson()));

    ASSERT_TRUE(server_->dispatchPendingTasksOnce());

    auto task = server_->taskQueue().getTask(next_task);
    ASSERT_TRUE(task.has_value());
    EXPECT_EQ(task->assigned_node, "node2");
}

TEST_F(ClusterServerTest, DispatchPendingTasksOnceReservesSpecificResourcesAcrossRounds) {
    ClusterNodeConfig node2 = cluster_config_.nodes.front();
    node2.name = "node2";
    node2.hostname = "node2";
    node2.ssh_host = "node2";
    cluster_config_.nodes.push_back(node2);
    rebuildServer();

    SubmitRequest first_req;
    first_req.script_path = test_dir_ + "/job.sh";
    first_req.workdir = test_dir_;
    first_req.ncpu = 1;
    first_req.ngpu = 1;
    first_req.specific_cpus = {0};
    first_req.specific_gpus = {0};
    const uint64_t already_dispatched = submitTask(first_req);
    ASSERT_TRUE(server_->taskQueue().setTaskDispatched(already_dispatched, "node1", 601));
    server_->taskQueue().save();

    SubmitRequest second_req = first_req;
    const uint64_t next_task = submitTask(second_req);

    server_->setNodeSnapshotsForTesting({
        {"node1", makeSnapshot("node1", {0, 1}, {0, 1})},
        {"node2", makeSnapshot("node2", {0, 1}, {0, 1})},
    });

    SubmitResponse submit;
    submit.task_id = 602;
    server_->pushRemoteResult(makeJsonResult(submit.toJson()));
    server_->pushRemoteResult(
        makeJsonResult(makeRunningTaskDetail(602, test_dir_, {0}, {0}).toJson()));

    ASSERT_TRUE(server_->dispatchPendingTasksOnce());

    auto task = server_->taskQueue().getTask(next_task);
    ASSERT_TRUE(task.has_value());
    EXPECT_EQ(task->assigned_node, "node2");
}

TEST_F(ClusterServerTest, DispatchPendingTasksOnceUsesInitialNodeHeadroomAsQuotaForBatch) {
    ClusterNodeConfig node2 = cluster_config_.nodes.front();
    node2.name = "node2";
    node2.hostname = "node2";
    node2.ssh_host = "node2";
    ClusterNodeConfig node3 = cluster_config_.nodes.front();
    node3.name = "node3";
    node3.hostname = "node3";
    node3.ssh_host = "node3";
    cluster_config_.nodes.push_back(node2);
    cluster_config_.nodes.push_back(node3);
    rebuildServer();

    std::vector<uint64_t> ids;
    for (int i = 0; i < 9; ++i) {
        ids.push_back(submitTask());
    }

    server_->setNodeSnapshotsForTesting({
        {"node1", makeSnapshot("node1",
                               {0, 1, 2, 3, 4, 5, 6},
                               {0, 1, 2, 3, 4, 5, 6})},
        {"node2", makeSnapshot("node2",
                               {0, 1, 2, 3, 4},
                               {0, 1, 2, 3, 4})},
        {"node3", makeSnapshot("node3",
                               {0, 1, 2, 3, 4},
                               {0, 1, 2, 3, 4})},
    });

    for (int i = 0; i < 9; ++i) {
        SubmitResponse submit;
        submit.task_id = 700 + static_cast<uint64_t>(i);
        server_->pushRemoteResult(makeJsonResult(submit.toJson()));
        server_->pushRemoteResult(
            makeJsonResult(
                makeRunningTaskDetail(submit.task_id, test_dir_, {0}, {0}).toJson()));
    }

    ASSERT_TRUE(server_->dispatchPendingTasksOnce());

    for (int i = 0; i < 7; ++i) {
        auto task = server_->taskQueue().getTask(ids[static_cast<size_t>(i)]);
        ASSERT_TRUE(task.has_value());
        EXPECT_EQ(task->assigned_node, "node1");
    }
    for (int i = 7; i < 9; ++i) {
        auto task = server_->taskQueue().getTask(ids[static_cast<size_t>(i)]);
        ASSERT_TRUE(task.has_value());
        EXPECT_EQ(task->assigned_node, "node2");
    }
}

TEST_F(ClusterServerTest, DispatchPendingTasksOnceKeepsReservationWhenInitialRemoteStateIsStillPending) {
    ClusterNodeConfig node2 = cluster_config_.nodes.front();
    node2.name = "node2";
    node2.hostname = "node2";
    node2.ssh_host = "node2";
    cluster_config_.nodes.push_back(node2);
    rebuildServer();

    std::vector<uint64_t> ids;
    for (int i = 0; i < 4; ++i) {
        ids.push_back(submitTask());
    }

    server_->setNodeSnapshotsForTesting({
        {"node1", makeSnapshot("node1", {0, 1, 2, 3}, {0, 1})},
        {"node2", makeSnapshot("node2", {0, 1, 2, 3}, {0, 1})},
    });

    for (int i = 0; i < 4; ++i) {
        SubmitResponse submit;
        submit.task_id = 800 + static_cast<uint64_t>(i);
        server_->pushRemoteResult(makeJsonResult(submit.toJson()));
        server_->pushRemoteResult(
            makeJsonResult(makePendingTaskDetail(submit.task_id, test_dir_).toJson()));
    }

    ASSERT_TRUE(server_->dispatchPendingTasksOnce());

    for (int i = 0; i < 2; ++i) {
        auto task = server_->taskQueue().getTask(ids[static_cast<size_t>(i)]);
        ASSERT_TRUE(task.has_value());
        EXPECT_EQ(task->assigned_node, "node1");
    }
    for (int i = 2; i < 4; ++i) {
        auto task = server_->taskQueue().getTask(ids[static_cast<size_t>(i)]);
        ASSERT_TRUE(task.has_value());
        EXPECT_EQ(task->assigned_node, "node2");
    }
}

} // namespace testing
} // namespace myqueue
