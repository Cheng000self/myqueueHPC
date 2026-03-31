/**
 * @file log_manager.h
 * @brief Log rotation, compression, and retention management
 * 
 * Provides automatic log file management for system logs (server.log, central.log).
 * Does not manage task output logs (task_<id>.out, task_<id>.err, job.log).
 */

#ifndef MYQUEUE_LOG_MANAGER_H
#define MYQUEUE_LOG_MANAGER_H

#include "myqueue/config.h"
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace myqueue {

struct SystemLogFileInfo {
    std::string path;
    bool archived = false;
    bool compressed = false;
};

struct SystemLogReadResult {
    bool found = false;
    std::string log_path;
    std::string content;
    bool archived = false;
    std::string error;
};

/**
 * @brief Manages log file lifecycle: rotation, compression, and retention
 * 
 * Features:
 * - Automatic log rotation based on size and/or daily schedule
 * - Optional gzip compression of archived logs
 * - Retention policies: by age, count, and total size
 * - Background thread for periodic checks
 * - Thread-safe operations
 */
class LogManager {
public:
    /**
     * @brief Construct a LogManager
     * @param config Log management configuration
     * @param log_dir Directory containing active log file
     * @param active_log_name Name of active log file (e.g., "server.log", "central.log")
     * @param log_callback Optional callback for LogManager warnings/errors
     */
    LogManager(const LogManagementConfig& config,
               const std::string& log_dir,
               const std::string& active_log_name,
               std::function<void(const std::string&, const std::string&)> log_callback = {});
    
    /**
     * @brief Destructor - stops background thread if running
     */
    ~LogManager();
    
    // Disable copy and move
    LogManager(const LogManager&) = delete;
    LogManager& operator=(const LogManager&) = delete;
    LogManager(LogManager&&) = delete;
    LogManager& operator=(LogManager&&) = delete;
    
    /**
     * @brief Start the log management background thread
     * 
     * The thread will:
     * - Check for rotation conditions periodically
     * - Compress uncompressed archives
     * - Apply retention policies
     * 
     * @return true if started successfully
     */
    bool start();
    
    /**
     * @brief Stop the background thread
     */
    void stop();
    
    /**
     * @brief Check if the manager is running
     * @return true if background thread is active
     */
    bool isRunning() const;
    
    /**
     * @brief Manually trigger a rotation check
     * 
     * This is called automatically by the background thread,
     * but can also be called manually for testing or immediate rotation.
     * 
     * @return true if rotation was performed
     */
    bool checkAndRotate();
    
    /**
     * @brief Get list of archived log files
     * @param include_compressed Include .gz files
     * @return Vector of archive file paths (sorted by timestamp, oldest first)
     */
    std::vector<std::string> listArchives(bool include_compressed = true) const;

    /**
     * @brief Get the active log path
     */
    const std::string& activeLogPath() const { return active_log_path_; }

    /**
     * @brief Enumerate active and archived log files in read order
     * @param include_archives Whether archive files should be returned
     * @return Files ordered from oldest archive to active log
     */
    std::vector<SystemLogFileInfo> orderedLogFiles(bool include_archives = true) const;

    /**
     * @brief Read active/system archives as one logical log stream
     * @param tail_lines 0 for full content, otherwise last N lines
     * @param include_archives Whether archive files can be consulted
     * @return Read result including merged content and archive usage flag
     */
    SystemLogReadResult readSystemLog(int tail_lines = 0,
                                      bool include_archives = true) const;
    
private:
    std::vector<std::string> listArchivesUnlocked(bool include_compressed) const;
    std::vector<SystemLogFileInfo> orderedLogFilesUnlocked(bool include_archives) const;

    /**
     * @brief Background thread main loop
     */
    void managementLoop();
    
    /**
     * @brief Check if rotation is needed
     * @return true if rotation should be performed
     */
    bool shouldRotate() const;
    
    /**
     * @brief Perform log rotation
     * @return true if rotation was successful
     */
    bool rotateLog();
    
    /**
     * @brief Compress uncompressed archive files
     */
    void compressArchives();
    
    /**
     * @brief Apply retention policies to delete old archives
     */
    void applyRetentionPolicies();
    
    /**
     * @brief Compress a single file using gzip
     * @param file_path Path to file to compress
     * @return true if compression was successful
     */
    bool compressFile(const std::string& file_path);
    
    /**
     * @brief Check if gzip command is available
     * @return true if gzip is available
     */
    static bool isGzipAvailable();
    
    /**
     * @brief Get file size in bytes
     * @param file_path Path to file
     * @return File size in bytes, or 0 if file doesn't exist
     */
    static size_t getFileSize(const std::string& file_path);
    
    /**
     * @brief Get file modification time
     * @param file_path Path to file
     * @return Modification time as time_t, or 0 if file doesn't exist
     */
    static time_t getFileModTime(const std::string& file_path);
    
    /**
     * @brief Get current date string (YYYYMMDD)
     * @return Date string
     */
    static std::string getCurrentDate();
    
    /**
     * @brief Get current timestamp string (YYYYMMDD-HHMMSS)
     * @return Timestamp string
     */
    static std::string getCurrentTimestamp();
    
    /**
     * @brief Extract timestamp from archive filename
     * @param filename Archive filename
     * @return Timestamp string, or empty if not found
     */
    static std::string extractTimestamp(const std::string& filename);
    
    /**
     * @brief Log a message (to stderr, not to the managed log file)
     * @param level Log level (INFO, WARN, ERROR)
     * @param message Log message
     */
    void logMessage(const std::string& level, const std::string& message) const;
    
    /// Configuration
    LogManagementConfig config_;
    
    /// Directory containing log files
    std::string log_dir_;
    
    /// Name of active log file (e.g., "server.log")
    std::string active_log_name_;
    
    /// Full path to active log file
    std::string active_log_path_;
    
    /// Archive directory path
    std::string archive_dir_;
    
    /// Base name for archives (e.g., "server" from "server.log")
    std::string archive_base_name_;
    
    /// Background thread
    std::thread management_thread_;
    
    /// Running flag
    std::atomic<bool> running_{false};
    
    /// Mutex for thread-safe operations
    mutable std::mutex mutex_;
    
    /// Last rotation date (YYYYMMDD) for daily rotation
    std::string last_rotation_date_;
    
    /// Whether gzip is available
    bool gzip_available_;

    /// Optional callback to service log
    std::function<void(const std::string&, const std::string&)> log_callback_;
};

} // namespace myqueue

#endif // MYQUEUE_LOG_MANAGER_H
