/**
 * @file test_log_manager.cpp
 * @brief Tests for LogManager class
 */

#include "myqueue/log_manager.h"
#include "myqueue/config.h"
#include <gtest/gtest.h>
#include <cstdlib>
#include <fstream>
#include <thread>
#include <chrono>
#include <sys/stat.h>
#include <utime.h>
#include <unistd.h>

namespace myqueue {
namespace {

class LogManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Create temporary test directory
        test_dir_ = "/tmp/myqueue_log_test_" + std::to_string(getpid());
        mkdir(test_dir_.c_str(), 0755);
    }
    
    void TearDown() override {
        // Clean up test directory
        system(("rm -rf " + test_dir_).c_str());
    }
    
    void writeToLog(const std::string& log_path, const std::string& content) {
        std::ofstream file(log_path, std::ios::app);
        file << content << std::endl;
    }
    
    size_t getFileSize(const std::string& path) {
        struct stat st;
        if (stat(path.c_str(), &st) == 0) {
            return st.st_size;
        }
        return 0;
    }
    
    bool fileExists(const std::string& path) {
        struct stat st;
        return stat(path.c_str(), &st) == 0;
    }

    void setFileModTime(const std::string& path, time_t ts) {
        struct utimbuf times;
        times.actime = ts;
        times.modtime = ts;
        ASSERT_EQ(utime(path.c_str(), &times), 0);
    }
    
    int countFiles(const std::string& dir, const std::string& pattern) {
        std::string cmd = "ls " + dir + "/" + pattern + " 2>/dev/null | wc -l";
        FILE* pipe = popen(cmd.c_str(), "r");
        if (!pipe) return 0;
        
        char buffer[128];
        std::string result;
        while (fgets(buffer, sizeof(buffer), pipe)) {
            result += buffer;
        }
        pclose(pipe);
        
        return std::stoi(result);
    }
    
    std::string test_dir_;
};

TEST_F(LogManagerTest, BasicConstruction) {
    LogManagementConfig config;
    config.enabled = false;
    
    LogManager manager(config, test_dir_, "test.log");
    EXPECT_FALSE(manager.isRunning());
}

TEST_F(LogManagerTest, StartStopDisabled) {
    LogManagementConfig config;
    config.enabled = false;
    
    LogManager manager(config, test_dir_, "test.log");
    EXPECT_FALSE(manager.start());  // Should not start when disabled
    EXPECT_FALSE(manager.isRunning());
}

TEST_F(LogManagerTest, StartStopEnabled) {
    LogManagementConfig config;
    config.enabled = true;
    config.check_interval_sec = 1;
    
    LogManager manager(config, test_dir_, "test.log");
    EXPECT_TRUE(manager.start());
    EXPECT_TRUE(manager.isRunning());
    
    manager.stop();
    EXPECT_FALSE(manager.isRunning());
}

TEST_F(LogManagerTest, RotationOnSize) {
    LogManagementConfig config;
    config.enabled = true;
    config.max_active_size_mb = 1;  // 1 MB
    config.rotate_daily = false;
    config.compress_archives = false;
    
    std::string log_path = test_dir_ + "/test.log";
    
    // Write a large file (> 1 MB)
    {
        std::ofstream file(log_path);
        for (int i = 0; i < 100000; ++i) {
            file << "This is a test log line with some content to make it larger\n";
        }
    }
    
    LogManager manager(config, test_dir_, "test.log");
    
    // Check and rotate
    bool rotated = manager.checkAndRotate();
    EXPECT_TRUE(rotated);
    
    // Active log should not exist or be empty after rotation
    EXPECT_TRUE(!fileExists(log_path) || getFileSize(log_path) == 0);
    
    // Archive should exist
    std::string archive_dir = test_dir_ + "/archive";
    EXPECT_TRUE(fileExists(archive_dir));
}

TEST_F(LogManagerTest, RotationOnStart) {
    LogManagementConfig config;
    config.enabled = true;
    config.rotate_on_start = true;
    config.compress_archives = false;
    
    std::string log_path = test_dir_ + "/test.log";
    
    // Create a log file with some content
    writeToLog(log_path, "Initial log content");
    
    LogManager manager(config, test_dir_, "test.log");
    EXPECT_TRUE(manager.start());
    
    // Give it a moment to rotate
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    
    manager.stop();
    
    // Archive should exist
    std::string archive_dir = test_dir_ + "/archive";
    EXPECT_TRUE(fileExists(archive_dir));
}

TEST_F(LogManagerTest, ListArchives) {
    LogManagementConfig config;
    config.enabled = true;
    config.compress_archives = false;
    
    std::string log_path = test_dir_ + "/test.log";
    std::string archive_dir = test_dir_ + "/archive";
    mkdir(archive_dir.c_str(), 0755);
    
    // Create some archive files
    writeToLog(archive_dir + "/test-20260101-120000.log", "archive 1");
    writeToLog(archive_dir + "/test-20260102-120000.log", "archive 2");
    writeToLog(archive_dir + "/test-20260103-120000.log.gz", "archive 3");
    
    LogManager manager(config, test_dir_, "test.log");
    
    auto archives = manager.listArchives(true);
    EXPECT_EQ(archives.size(), 3);
    
    auto archives_no_gz = manager.listArchives(false);
    EXPECT_EQ(archives_no_gz.size(), 2);
}

TEST_F(LogManagerTest, RotationOnCrossDayAtStart) {
    LogManagementConfig config;
    config.enabled = true;
    config.rotate_daily = true;
    config.compress_archives = false;
    config.check_interval_sec = 1;

    std::string log_path = test_dir_ + "/test.log";
    writeToLog(log_path, "Old day log content");
    setFileModTime(log_path, time(nullptr) - (2 * 24 * 3600));

    LogManager manager(config, test_dir_, "test.log");
    EXPECT_TRUE(manager.start());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    manager.stop();

    const auto archives = manager.listArchives(true);
    EXPECT_EQ(archives.size(), 1u);
    EXPECT_TRUE(fileExists(archives.front()));
}

TEST_F(LogManagerTest, ReadSystemLogMergesArchivesAndActive) {
    LogManagementConfig config;
    config.enabled = true;
    config.compress_archives = false;

    const std::string archive_dir = test_dir_ + "/archive";
    mkdir(archive_dir.c_str(), 0755);
    writeToLog(archive_dir + "/test-20260101-120000.log", "archive line 1");
    writeToLog(archive_dir + "/test-20260102-120000.log", "archive line 2");
    writeToLog(test_dir_ + "/test.log", "active line");

    LogManager manager(config, test_dir_, "test.log");
    const SystemLogReadResult result = manager.readSystemLog(0, true);
    EXPECT_TRUE(result.found);
    EXPECT_TRUE(result.archived);
    EXPECT_NE(result.content.find("archive line 1"), std::string::npos);
    EXPECT_NE(result.content.find("archive line 2"), std::string::npos);
    EXPECT_NE(result.content.find("active line"), std::string::npos);
}

TEST_F(LogManagerTest, TailAcrossMultipleArchivesPreservesOrder) {
    LogManagementConfig config;
    config.enabled = true;
    config.compress_archives = false;

    const std::string archive_dir = test_dir_ + "/archive";
    mkdir(archive_dir.c_str(), 0755);
    writeToLog(archive_dir + "/test-20260101-120000.log", "a1");
    writeToLog(archive_dir + "/test-20260101-120000.log", "a2");
    writeToLog(archive_dir + "/test-20260102-120000.log", "b1");
    writeToLog(test_dir_ + "/test.log", "c1");

    LogManager manager(config, test_dir_, "test.log");
    const SystemLogReadResult result = manager.readSystemLog(3, true);
    EXPECT_TRUE(result.found);
    EXPECT_EQ(result.content, "a2\nb1\nc1\n");
    EXPECT_TRUE(result.archived);
}

TEST_F(LogManagerTest, ReadCompressedArchiveWhenGzipAvailable) {
    if (std::system("command -v gzip >/dev/null 2>&1") != 0) {
        GTEST_SKIP() << "gzip not available";
    }

    LogManagementConfig config;
    config.enabled = true;

    const std::string archive_dir = test_dir_ + "/archive";
    mkdir(archive_dir.c_str(), 0755);
    const std::string archive_path = archive_dir + "/test-20260101-120000.log";
    writeToLog(archive_path, "compressed line");
    ASSERT_EQ(std::system(("gzip " + archive_path).c_str()), 0);
    writeToLog(test_dir_ + "/test.log", "active line");

    LogManager manager(config, test_dir_, "test.log");
    const SystemLogReadResult result = manager.readSystemLog(0, true);
    EXPECT_TRUE(result.found);
    EXPECT_TRUE(result.archived);
    EXPECT_NE(result.content.find("compressed line"), std::string::npos);
    EXPECT_NE(result.content.find("active line"), std::string::npos);
}

TEST_F(LogManagerTest, ConfigSerialization) {
    Config config;
    config.log_management.enabled = true;
    config.log_management.rotate_on_start = true;
    config.log_management.check_interval_sec = 600;
    config.log_management.max_active_size_mb = 200;
    config.log_management.rotate_daily = false;
    config.log_management.compress_archives = false;
    config.log_management.retention_days = 30;
    config.log_management.max_archives = 50;
    config.log_management.max_total_size_mb = 4096;
    config.log_management.archive_dir_name = "old_logs";
    config.log_management.keep_failed_compression_file = false;
    
    std::string json = config.toJson();
    Config loaded = Config::fromJson(json);
    
    EXPECT_EQ(loaded.log_management.enabled, true);
    EXPECT_EQ(loaded.log_management.rotate_on_start, true);
    EXPECT_EQ(loaded.log_management.check_interval_sec, 600);
    EXPECT_EQ(loaded.log_management.max_active_size_mb, 200);
    EXPECT_EQ(loaded.log_management.rotate_daily, false);
    EXPECT_EQ(loaded.log_management.compress_archives, false);
    EXPECT_EQ(loaded.log_management.retention_days, 30);
    EXPECT_EQ(loaded.log_management.max_archives, 50);
    EXPECT_EQ(loaded.log_management.max_total_size_mb, 4096);
    EXPECT_EQ(loaded.log_management.archive_dir_name, "old_logs");
    EXPECT_EQ(loaded.log_management.keep_failed_compression_file, false);
}

} // namespace
} // namespace myqueue
