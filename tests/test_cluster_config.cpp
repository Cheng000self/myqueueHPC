/**
 * @file test_cluster_config.cpp
 * @brief Unit tests for cluster configuration defaults and persistence
 */

#include "myqueue/cluster_config.h"
#include "myqueue/errors.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace myqueue {
namespace testing {

class ClusterConfigTest : public ::testing::Test {
protected:
    void SetUp() override {
        const char* home = std::getenv("HOME");
        original_home_ = home != nullptr ? home : "";
        test_dir_ = "/tmp/myqueue_cluster_config_test_" + std::to_string(getpid());
        std::string cmd = "rm -rf " + test_dir_ + " && mkdir -p " + test_dir_;
        (void)system(cmd.c_str());
    }

    void TearDown() override {
        if (!original_home_.empty()) {
            setenv("HOME", original_home_.c_str(), 1);
        }
        std::string cmd = "rm -rf " + test_dir_;
        (void)system(cmd.c_str());
    }

    std::string readFile(const std::string& path) {
        std::ifstream file(path);
        std::stringstream buffer;
        buffer << file.rdbuf();
        return buffer.str();
    }

    std::string original_home_;
    std::string test_dir_;
};

TEST_F(ClusterConfigTest, DefaultConfigContainsBuiltInWudianNodes) {
    ClusterConfig config = ClusterConfig::defaultConfig();

    EXPECT_EQ(config.cluster_name, "wudian-gpu");
    EXPECT_EQ(config.central_socket_path, "~/.myqueue/run/central.sock");
    EXPECT_EQ(config.worker_socket_path, "~/.myqueue/run/{host}/worker.sock");
    EXPECT_EQ(config.control_plane.mode, "auto");
    EXPECT_EQ(config.status_sync.mode, "control_plane_push");
    ASSERT_EQ(config.nodes.size(), 3u);
    EXPECT_EQ(config.nodes[0].name, "node21");
    EXPECT_EQ(config.nodes[1].name, "node22");
    EXPECT_EQ(config.nodes[2].name, "node23");
    EXPECT_TRUE(config.nodes[1].maintenance);
    EXPECT_EQ(config.nodes[2].total_cpus, 64);
    ASSERT_EQ(config.nodes[0].affinity_groups.size(), 2u);
    EXPECT_EQ(config.nodes[0].affinity_groups[0].cpu_affinity, "0-31,64-95");
}

TEST_F(ClusterConfigTest, DefaultGpuMonitoringUsesManualResumeAndDebounce) {
    ClusterConfig config = ClusterConfig::defaultConfig();

    EXPECT_TRUE(config.monitoring.gpu.auto_pause_on_foreign_process);
    EXPECT_EQ(config.monitoring.gpu.auto_resume_policy, "manual");
    EXPECT_EQ(config.monitoring.gpu.foreign_process_confirm_samples, 2);
    EXPECT_TRUE(config.monitoring.gpu.ignored_gpu_users.count("root") > 0);
    EXPECT_TRUE(config.monitoring.gpu.ignored_gpu_users.count("gdm") > 0);
}

TEST_F(ClusterConfigTest, LoadOrCreateWritesSelfDescribingConfigFile) {
    const std::string path = test_dir_ + "/cluster.json";

    ClusterConfig config = ClusterConfig::loadOrCreate(path);

    struct stat st;
    ASSERT_EQ(stat(path.c_str(), &st), 0);
    EXPECT_EQ(config.cluster_name, "wudian-gpu");

    const std::string content = readFile(path);
    EXPECT_NE(content.find("\"_comment\""), std::string::npos);
    EXPECT_NE(content.find("mode 可选值：ssh_polling | shared_file"), std::string::npos);
    EXPECT_NE(content.find("\"socket_path\": \"~/.myqueue/run/central.sock\""), std::string::npos);
    EXPECT_NE(content.find("\"mode\": \"auto\""), std::string::npos);
    EXPECT_NE(content.find("\"mode\": \"control_plane_push\""), std::string::npos);
    EXPECT_NE(content.find("node21"), std::string::npos);
    EXPECT_NE(content.find("central server"), std::string::npos);
}

TEST_F(ClusterConfigTest, SaveAndLoadRoundTripPreservesKeyFields) {
    ClusterConfig original = ClusterConfig::defaultConfig();
    original.status_sync.mode = "shared_file";
    original.status_sync.shared_file.file_name = "cluster_status.json";
    original.log_management.enabled = true;
    original.log_management.retention_days = 14;
    ClusterLogManagementConfig central_override = original.log_management;
    central_override.retention_days = 30;
    original.central_log_management_override = central_override;
    ClusterLogManagementConfig worker_override = original.log_management;
    worker_override.max_archives = 99;
    original.worker_log_management_override = worker_override;
    original.nodes[0].maintenance = true;

    const std::string path = test_dir_ + "/roundtrip.json";
    original.saveToFile(path);

    ClusterConfig loaded = ClusterConfig::loadFromFile(path);

    EXPECT_EQ(loaded.cluster_name, original.cluster_name);
    EXPECT_EQ(loaded.central_socket_path, original.central_socket_path);
    EXPECT_EQ(loaded.worker_socket_path, original.worker_socket_path);
    EXPECT_EQ(loaded.status_sync.mode, "shared_file");
    EXPECT_EQ(loaded.status_sync.shared_file.file_name, "cluster_status.json");
    EXPECT_TRUE(loaded.log_management.enabled);
    ASSERT_TRUE(loaded.central_log_management_override.has_value());
    ASSERT_TRUE(loaded.worker_log_management_override.has_value());
    EXPECT_EQ(loaded.centralLogManagement().retention_days, 30);
    EXPECT_EQ(loaded.workerLogManagement().max_archives, 99);
    ASSERT_EQ(loaded.nodes.size(), original.nodes.size());
    EXPECT_TRUE(loaded.nodes[0].maintenance);
    EXPECT_EQ(loaded.nodes[1].name, "node22");
    ASSERT_EQ(loaded.nodes[2].affinity_groups.size(), original.nodes[2].affinity_groups.size());
    EXPECT_EQ(loaded.nodes[2].affinity_groups[1].cpu_affinity,
              original.nodes[2].affinity_groups[1].cpu_affinity);
}

TEST_F(ClusterConfigTest, RoleSpecificLogManagementOverridesTopLevelDefaults) {
    const std::string path = test_dir_ + "/override.json";
    std::ofstream file(path);
    file << R"({
  "cluster_name": "test",
  "central": {
    "socket_path": "/tmp/central.sock",
    "data_dir": "/tmp/central-data",
    "log_dir": "/tmp/central-logs",
    "log_management": {
      "retention_days": 30
    }
  },
  "worker": {
    "socket_path": "/tmp/{host}/worker.sock",
    "data_dir_base": "/tmp/worker-data",
    "log_dir_base": "/tmp/worker-logs",
    "log_management": {
      "max_archives": 88
    }
  },
  "log_management": {
    "enabled": true,
    "retention_days": 7,
    "max_archives": 20
  },
  "nodes": [
    {
      "name": "node21",
      "hostname": "node21",
      "ssh_host": "node21",
      "enabled": true,
      "total_cpus": 64,
      "total_gpus": 8
    }
  ]
})";
    file.close();

    const ClusterConfig loaded = ClusterConfig::loadFromFile(path);
    EXPECT_TRUE(loaded.log_management.enabled);
    EXPECT_EQ(loaded.log_management.retention_days, 7);
    EXPECT_EQ(loaded.log_management.max_archives, 20);
    EXPECT_EQ(loaded.centralLogManagement().retention_days, 30);
    EXPECT_EQ(loaded.centralLogManagement().max_archives, 20);
    EXPECT_EQ(loaded.workerLogManagement().retention_days, 7);
    EXPECT_EQ(loaded.workerLogManagement().max_archives, 88);
}

TEST_F(ClusterConfigTest, RuntimePathHelpersExpandTildeTemplates) {
    setenv("HOME", test_dir_.c_str(), 1);

    ClusterConfig config = ClusterConfig::defaultConfig();

    EXPECT_EQ(config.centralSocketPath(), test_dir_ + "/.myqueue/run/central.sock");
    EXPECT_EQ(config.centralDataDir(), test_dir_ + "/.myqueue/central");
    EXPECT_EQ(config.centralLogDir(), test_dir_ + "/.myqueue/logs/central");
    EXPECT_EQ(config.workerSocketPathForHost("node21"), test_dir_ + "/.myqueue/run/node21/worker.sock");
    EXPECT_EQ(config.workerDataDirForHost("node21"), test_dir_ + "/.myqueue/workers/state/node21");
    EXPECT_EQ(config.workerLogDirForHost("node21"), test_dir_ + "/.myqueue/logs/workers/node21");
    EXPECT_EQ(config.sshControlPath(), test_dir_ + "/.myqueue/run/ssh_mux_%C");
}

TEST_F(ClusterConfigTest, TotalGpusZeroIsPreservedWhenExplicitlyConfigured) {
    const std::string path = test_dir_ + "/cpu-only.json";
    std::ofstream file(path);
    file << R"({
  "cluster_name": "test",
  "central": {
    "socket_path": "~/.myqueue/run/central.sock",
    "data_dir": "~/.myqueue/central",
    "log_dir": "~/.myqueue/logs/central"
  },
  "worker": {
    "socket_path": "~/.myqueue/run/{host}/worker.sock",
    "data_dir_base": "~/.myqueue/workers/state",
    "log_dir_base": "~/.myqueue/logs/workers"
  },
  "nodes": [
    {
      "name": "cpu01",
      "hostname": "cpu01",
      "ssh_host": "cpu01",
      "enabled": true,
      "total_cpus": 64,
      "total_gpus": 0
    }
  ]
})";
    file.close();

    const ClusterConfig loaded = ClusterConfig::loadFromFile(path);
    ASSERT_EQ(loaded.nodes.size(), 1u);
    EXPECT_TRUE(loaded.nodes[0].total_gpus_configured);
    EXPECT_EQ(loaded.nodes[0].total_gpus, 0);
    EXPECT_EQ(loaded.totalGpusForNode(loaded.nodes[0]), 0);
}

TEST_F(ClusterConfigTest, TotalGpusCanBeInferredFromAffinityGroupsWhenOmitted) {
    const std::string path = test_dir_ + "/inferred-gpus.json";
    std::ofstream file(path);
    file << R"({
  "cluster_name": "test",
  "central": {
    "socket_path": "~/.myqueue/run/central.sock",
    "data_dir": "~/.myqueue/central",
    "log_dir": "~/.myqueue/logs/central"
  },
  "worker": {
    "socket_path": "~/.myqueue/run/{host}/worker.sock",
    "data_dir_base": "~/.myqueue/workers/state",
    "log_dir_base": "~/.myqueue/logs/workers"
  },
  "nodes": [
    {
      "name": "gpu01",
      "hostname": "gpu01",
      "ssh_host": "gpu01",
      "enabled": true,
      "total_cpus": 64,
      "affinity_groups": [
        {
          "gpu_indices": [0, 1],
          "cpu_affinity": "0-15"
        },
        {
          "gpu_indices": [2, 3],
          "cpu_affinity": "16-31"
        }
      ]
    }
  ]
})";
    file.close();

    const ClusterConfig loaded = ClusterConfig::loadFromFile(path);
    ASSERT_EQ(loaded.nodes.size(), 1u);
    EXPECT_FALSE(loaded.nodes[0].total_gpus_configured);
    EXPECT_EQ(loaded.nodes[0].total_gpus, 0);
    EXPECT_EQ(loaded.totalGpusForNode(loaded.nodes[0]), 4);
}

TEST_F(ClusterConfigTest, BuildSchedulableCpuIdsKeepsBothAffinityHalvesWhenBudgetIsSmaller) {
    ClusterNodeConfig node;
    node.total_cpus = 64;
    node.schedulable_cpus = 32;
    node.affinity_groups = {
        {{0, 1, 2, 3}, "0-31", 0, ""},
        {{4, 5, 6, 7}, "32-63", 1, ""}
    };

    const auto schedulable = buildSchedulableCpuIds(node);
    ASSERT_EQ(schedulable.size(), 32u);

    bool has_lower_half = false;
    bool has_upper_half = false;
    for (int cpu_id : schedulable) {
        has_lower_half = has_lower_half || cpu_id < 32;
        has_upper_half = has_upper_half || cpu_id >= 32;
    }

    EXPECT_TRUE(has_lower_half);
    EXPECT_TRUE(has_upper_half);

    const auto affinity_map = buildGpuCpuAffinityMap(node, schedulable, 8);
    ASSERT_EQ(affinity_map.size(), 8u);
    EXPECT_FALSE(affinity_map[0].empty());
    EXPECT_FALSE(affinity_map[4].empty());

    for (int cpu_id : affinity_map[0]) {
        EXPECT_LT(cpu_id, 32);
    }
    for (int cpu_id : affinity_map[4]) {
        EXPECT_GE(cpu_id, 32);
    }
}

TEST_F(ClusterConfigTest, BuildSchedulableCpuIdsPicksOneThreadPerCoreForBuiltInHyperThreadedNode) {
    ClusterNodeConfig node;
    node.total_cpus = 128;
    node.schedulable_cpus = 64;
    node.affinity_groups = {
        {{0, 1, 2, 3}, "0-31,64-95", 0, ""},
        {{4, 5, 6, 7}, "32-63,96-127", 1, ""}
    };

    const auto schedulable = buildSchedulableCpuIds(node);
    ASSERT_EQ(schedulable.size(), 64u);

    for (int cpu_id : schedulable) {
        EXPECT_GE(cpu_id, 0);
        EXPECT_LT(cpu_id, 64);
    }

    const auto affinity_map = buildGpuCpuAffinityMap(node, schedulable, 8);
    ASSERT_EQ(affinity_map.size(), 8u);
    EXPECT_FALSE(affinity_map[0].empty());
    EXPECT_FALSE(affinity_map[4].empty());

    for (int cpu_id : affinity_map[0]) {
        EXPECT_LT(cpu_id, 32);
    }
    for (int cpu_id : affinity_map[4]) {
        EXPECT_GE(cpu_id, 32);
        EXPECT_LT(cpu_id, 64);
    }
}

} // namespace testing
} // namespace myqueue
