/**
 * @file log_manager.cpp
 * @brief Implementation of LogManager class
 */

#include "myqueue/log_manager.h"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>

namespace myqueue {

namespace {

bool createDirectoryRecursive(const std::string& path) {
    if (path.empty()) {
        return false;
    }

    size_t pos = 0;
    std::string current_path;

    while ((pos = path.find('/', pos + 1)) != std::string::npos) {
        current_path = path.substr(0, pos);
        if (!current_path.empty()) {
            struct stat st;
            if (stat(current_path.c_str(), &st) != 0) {
                if (mkdir(current_path.c_str(), 0755) != 0 && errno != EEXIST) {
                    return false;
                }
            }
        }
    }

    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        if (mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) {
            return false;
        }
    }

    return true;
}

bool fileExists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool directoryExists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool isCompressedPath(const std::string& path) {
    return path.size() > 3 && path.substr(path.size() - 3) == ".gz";
}

std::string shellQuote(const std::string& input) {
    std::string quoted = "'";
    for (char c : input) {
        if (c == '\'') {
            quoted += "'\\''";
        } else {
            quoted += c;
        }
    }
    quoted += "'";
    return quoted;
}

bool gzipCommandAvailable() {
    int result = std::system("command -v gzip >/dev/null 2>&1");
    return result == 0;
}

std::string dateForTime(time_t ts) {
    if (ts <= 0) {
        return "";
    }

    std::tm tm_value;
    localtime_r(&ts, &tm_value);

    char buffer[16];
    std::strftime(buffer, sizeof(buffer), "%Y%m%d", &tm_value);
    return std::string(buffer);
}

time_t archiveTimeFromPath(const std::string& path) {
    const size_t slash_pos = path.find_last_of('/');
    const std::string filename =
        (slash_pos == std::string::npos) ? path : path.substr(slash_pos + 1);

    const size_t dash_pos = filename.find('-');
    const size_t dot_pos = filename.find(".log");
    if (dash_pos == std::string::npos || dot_pos == std::string::npos ||
        dash_pos + 1 >= dot_pos) {
        return 0;
    }

    std::tm tm_value = {};
    std::istringstream iss(filename.substr(dash_pos + 1, dot_pos - dash_pos - 1));
    iss >> std::get_time(&tm_value, "%Y%m%d-%H%M%S");
    if (iss.fail()) {
        return 0;
    }

    return mktime(&tm_value);
}

bool readRegularFileLines(const std::string& path,
                          std::vector<std::string>& lines,
                          std::string& error) {
    std::ifstream file(path);
    if (!file.is_open()) {
        error = "Failed to open log file: " + path;
        return false;
    }

    std::string line;
    while (std::getline(file, line)) {
        lines.push_back(line);
    }
    if (!file.good() && !file.eof()) {
        error = "Failed to read log file: " + path;
        return false;
    }

    return true;
}

bool readRegularFileContent(const std::string& path,
                            std::string& content,
                            std::string& error) {
    std::ifstream file(path);
    if (!file.is_open()) {
        error = "Failed to open log file: " + path;
        return false;
    }

    std::ostringstream buffer;
    buffer << file.rdbuf();
    if (!file.good() && !file.eof()) {
        error = "Failed to read log file: " + path;
        return false;
    }
    content = buffer.str();
    return true;
}

bool readCommandOutput(const std::string& command,
                       std::string& output,
                       std::string& error) {
    FILE* pipe = popen(command.c_str(), "r");
    if (pipe == nullptr) {
        error = "Failed to start command";
        return false;
    }

    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        output += buffer;
    }

    int rc = pclose(pipe);
    if (rc == -1 || rc != 0) {
        error = "Command failed";
        return false;
    }

    return true;
}

bool readCompressedFileContent(const std::string& path,
                               std::string& content,
                               std::string& error) {
    if (!gzipCommandAvailable()) {
        error = "gzip is not available to read compressed archive: " + path;
        return false;
    }

    std::string command = "gzip -cd " + shellQuote(path) + " 2>/dev/null";
    if (!readCommandOutput(command, content, error)) {
        if (error.empty()) {
            error = "Failed to decompress archive: " + path;
        }
        return false;
    }

    return true;
}

bool readCompressedFileLines(const std::string& path,
                             std::vector<std::string>& lines,
                             std::string& error) {
    std::string content;
    if (!readCompressedFileContent(path, content, error)) {
        return false;
    }

    std::stringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
        lines.push_back(line);
    }

    if (!content.empty() && content.back() == '\n' && stream.eof()) {
        return true;
    }
    return true;
}

bool readLogFileLines(const std::string& path,
                      std::vector<std::string>& lines,
                      std::string& error) {
    if (isCompressedPath(path)) {
        return readCompressedFileLines(path, lines, error);
    }
    return readRegularFileLines(path, lines, error);
}

bool readLogFileContent(const std::string& path,
                        std::string& content,
                        std::string& error) {
    if (isCompressedPath(path)) {
        return readCompressedFileContent(path, content, error);
    }
    return readRegularFileContent(path, content, error);
}

} // namespace

LogManager::LogManager(const LogManagementConfig& config,
                       const std::string& log_dir,
                       const std::string& active_log_name,
                       std::function<void(const std::string&, const std::string&)> log_callback)
    : config_(config),
      log_dir_(log_dir),
      active_log_name_(active_log_name),
      active_log_path_(log_dir + "/" + active_log_name),
      archive_dir_(log_dir + "/" + config.archive_dir_name),
      gzip_available_(isGzipAvailable()),
      log_callback_(std::move(log_callback)) {
    const size_t dot_pos = active_log_name.find_last_of('.');
    if (dot_pos != std::string::npos) {
        archive_base_name_ = active_log_name.substr(0, dot_pos);
    } else {
        archive_base_name_ = active_log_name;
    }

    if (fileExists(active_log_path_)) {
        const time_t mod_time = getFileModTime(active_log_path_);
        last_rotation_date_ = dateForTime(mod_time);
    }
    if (last_rotation_date_.empty()) {
        last_rotation_date_ = getCurrentDate();
    }
}

LogManager::~LogManager() {
    stop();
}

bool LogManager::start() {
    if (running_.load()) {
        return false;
    }
    if (!config_.enabled) {
        return false;
    }

    if (!directoryExists(archive_dir_)) {
        if (!createDirectoryRecursive(archive_dir_)) {
            logMessage("ERROR", "Failed to create archive directory: " + archive_dir_);
            return false;
        }
    }

    if (config_.compress_archives && !gzip_available_) {
        logMessage("WARN", "gzip command not found, archive compression will be disabled");
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (fileExists(active_log_path_) && getFileSize(active_log_path_) > 0) {
            if (config_.rotate_on_start) {
                logMessage("INFO", "Performing initial log rotation on start");
                (void)rotateLog();
            } else if (shouldRotate()) {
                logMessage("INFO", "Performing initial daily/size log rotation on start");
                (void)rotateLog();
            }
        }
    }

    running_.store(true);
    management_thread_ = std::thread(&LogManager::managementLoop, this);
    logMessage("INFO", "Log manager started for " + active_log_name_);
    return true;
}

void LogManager::stop() {
    if (!running_.load()) {
        return;
    }

    running_.store(false);
    if (management_thread_.joinable()) {
        management_thread_.join();
    }
    logMessage("INFO", "Log manager stopped for " + active_log_name_);
}

bool LogManager::isRunning() const {
    return running_.load();
}

bool LogManager::checkAndRotate() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!shouldRotate()) {
        return false;
    }
    return rotateLog();
}

std::vector<std::string> LogManager::listArchives(bool include_compressed) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return listArchivesUnlocked(include_compressed);
}

std::vector<SystemLogFileInfo> LogManager::orderedLogFiles(bool include_archives) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return orderedLogFilesUnlocked(include_archives);
}

SystemLogReadResult LogManager::readSystemLog(int tail_lines, bool include_archives) const {
    std::lock_guard<std::mutex> lock(mutex_);

    SystemLogReadResult result;
    result.log_path = active_log_path_;

    const std::vector<SystemLogFileInfo> files = orderedLogFilesUnlocked(include_archives);
    if (files.empty()) {
        result.error = include_archives
            ? "System log not found: " + active_log_path_
            : "Active system log not found: " + active_log_path_;
        return result;
    }

    if (tail_lines <= 0) {
        std::ostringstream combined;
        bool archive_used = false;

        for (const auto& file : files) {
            std::string content;
            std::string error;
            if (!readLogFileContent(file.path, content, error)) {
                result.error = error;
                return result;
            }
            if (!content.empty()) {
                combined << content;
                archive_used = archive_used || file.archived;
            }
        }

        result.found = true;
        result.content = combined.str();
        result.archived = archive_used;
        return result;
    }

    std::deque<std::pair<std::string, bool> > tail_buffer;
    for (const auto& file : files) {
        std::vector<std::string> lines;
        std::string error;
        if (!readLogFileLines(file.path, lines, error)) {
            result.error = error;
            return result;
        }

        for (const auto& line : lines) {
            tail_buffer.push_back(std::make_pair(line, file.archived));
            while (static_cast<int>(tail_buffer.size()) > tail_lines) {
                tail_buffer.pop_front();
            }
        }
    }

    std::ostringstream combined;
    bool archive_used = false;
    for (const auto& entry : tail_buffer) {
        combined << entry.first << "\n";
        archive_used = archive_used || entry.second;
    }

    result.found = true;
    result.content = combined.str();
    result.archived = archive_used;
    return result;
}

std::vector<std::string> LogManager::listArchivesUnlocked(bool include_compressed) const {
    std::vector<std::string> archives;

    DIR* dir = opendir(archive_dir_.c_str());
    if (dir == nullptr) {
        return archives;
    }

    struct dirent* entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        const std::string filename = entry->d_name;
        if (filename == "." || filename == "..") {
            continue;
        }
        if (filename.find(archive_base_name_ + "-") != 0) {
            continue;
        }
        if (extractTimestamp(filename).empty()) {
            continue;
        }
        if (!(filename.size() > 4 && filename.substr(filename.size() - 4) == ".log") &&
            !(filename.size() > 7 && filename.substr(filename.size() - 7) == ".log.gz")) {
            continue;
        }

        const bool is_compressed = isCompressedPath(filename);
        if (!include_compressed && is_compressed) {
            continue;
        }

        const std::string full_path = archive_dir_ + "/" + filename;
        if (!fileExists(full_path)) {
            continue;
        }
        archives.push_back(full_path);
    }

    closedir(dir);
    std::sort(archives.begin(), archives.end());
    return archives;
}

std::vector<SystemLogFileInfo> LogManager::orderedLogFilesUnlocked(bool include_archives) const {
    std::vector<SystemLogFileInfo> files;
    if (include_archives) {
        for (const auto& path : listArchivesUnlocked(true)) {
            SystemLogFileInfo info;
            info.path = path;
            info.archived = true;
            info.compressed = isCompressedPath(path);
            files.push_back(info);
        }
    }

    if (fileExists(active_log_path_)) {
        SystemLogFileInfo info;
        info.path = active_log_path_;
        info.archived = false;
        info.compressed = false;
        files.push_back(info);
    }

    return files;
}

void LogManager::managementLoop() {
    while (running_.load()) {
        try {
            (void)checkAndRotate();
            if (config_.compress_archives && gzip_available_) {
                compressArchives();
            }
            applyRetentionPolicies();
        } catch (const std::exception& e) {
            logMessage("ERROR", std::string("Exception in management loop: ") + e.what());
        }

        const int sleep_ms = std::max(1, config_.check_interval_sec) * 1000;
        const int sleep_step_ms = 100;
        for (int elapsed = 0; elapsed < sleep_ms && running_.load(); elapsed += sleep_step_ms) {
            std::this_thread::sleep_for(std::chrono::milliseconds(sleep_step_ms));
        }
    }
}

bool LogManager::shouldRotate() const {
    if (!fileExists(active_log_path_)) {
        return false;
    }

    const size_t file_size_bytes = getFileSize(active_log_path_);
    if (file_size_bytes == 0) {
        return false;
    }

    if (config_.max_active_size_mb > 0) {
        const size_t max_active_bytes =
            static_cast<size_t>(config_.max_active_size_mb) * 1024 * 1024;
        if (file_size_bytes > max_active_bytes) {
            return true;
        }
    }

    if (config_.rotate_daily) {
        const std::string current_date = getCurrentDate();
        if (!last_rotation_date_.empty() && current_date != last_rotation_date_) {
            return true;
        }
    }

    return false;
}

bool LogManager::rotateLog() {
    if (!fileExists(active_log_path_) || getFileSize(active_log_path_) == 0) {
        return false;
    }

    const std::string timestamp = getCurrentTimestamp();
    const std::string archive_name = archive_base_name_ + "-" + timestamp + ".log";
    const std::string archive_path = archive_dir_ + "/" + archive_name;

    if (!directoryExists(archive_dir_) && !createDirectoryRecursive(archive_dir_)) {
        logMessage("ERROR", "Failed to create archive directory: " + archive_dir_);
        return false;
    }

    if (rename(active_log_path_.c_str(), archive_path.c_str()) != 0) {
        logMessage("ERROR", "Failed to rotate log: " + std::string(std::strerror(errno)));
        return false;
    }

    last_rotation_date_ = getCurrentDate();
    logMessage("INFO", "Rotated log to: " + archive_name);
    return true;
}

void LogManager::compressArchives() {
    std::lock_guard<std::mutex> lock(mutex_);

    for (const auto& archive_path : listArchivesUnlocked(false)) {
        if (compressFile(archive_path)) {
            logMessage("INFO", "Compressed archive: " + archive_path);
            continue;
        }

        if (!config_.keep_failed_compression_file && fileExists(archive_path)) {
            if (unlink(archive_path.c_str()) == 0) {
                logMessage("WARN", "Deleted archive after failed compression: " + archive_path);
            } else {
                logMessage("ERROR",
                           "Compression failed and archive deletion also failed: " +
                               archive_path + " (" + std::strerror(errno) + ")");
            }
        } else {
            logMessage("ERROR", "Failed to compress archive: " + archive_path);
        }
    }
}

void LogManager::applyRetentionPolicies() {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<std::string> archives = listArchivesUnlocked(true);
    if (archives.empty()) {
        return;
    }

    std::vector<std::string> to_delete;
    auto markForDeletion = [&to_delete](const std::string& path) {
        if (std::find(to_delete.begin(), to_delete.end(), path) == to_delete.end()) {
            to_delete.push_back(path);
        }
    };

    const time_t now = time(nullptr);
    if (config_.retention_days > 0) {
        const time_t cutoff_time = now - (config_.retention_days * 24 * 3600);
        for (const auto& archive_path : archives) {
            time_t archive_time = archiveTimeFromPath(archive_path);
            if (archive_time <= 0) {
                archive_time = getFileModTime(archive_path);
            }
            if (archive_time > 0 && archive_time < cutoff_time) {
                markForDeletion(archive_path);
            }
        }
    }

    archives.erase(
        std::remove_if(archives.begin(), archives.end(),
                       [&to_delete](const std::string& path) {
                           return std::find(to_delete.begin(), to_delete.end(), path) !=
                               to_delete.end();
                       }),
        archives.end());

    if (config_.max_archives > 0 &&
        archives.size() > static_cast<size_t>(config_.max_archives)) {
        const size_t excess = archives.size() - static_cast<size_t>(config_.max_archives);
        for (size_t i = 0; i < excess; ++i) {
            markForDeletion(archives[i]);
        }
        archives.erase(archives.begin(), archives.begin() + static_cast<std::ptrdiff_t>(excess));
    }

    if (config_.max_total_size_mb > 0) {
        size_t total_size = 0;
        for (const auto& archive_path : archives) {
            total_size += getFileSize(archive_path);
        }

        const size_t max_total_bytes =
            static_cast<size_t>(config_.max_total_size_mb) * 1024 * 1024;
        for (const auto& archive_path : archives) {
            if (total_size <= max_total_bytes) {
                break;
            }
            total_size -= getFileSize(archive_path);
            markForDeletion(archive_path);
        }
    }

    for (const auto& path : to_delete) {
        if (unlink(path.c_str()) == 0) {
            logMessage("INFO", "Deleted old archive: " + path);
        } else {
            logMessage("ERROR",
                       "Failed to delete archive: " + path + " (" +
                           std::strerror(errno) + ")");
        }
    }
}

bool LogManager::compressFile(const std::string& file_path) {
    if (!gzip_available_) {
        return false;
    }

    const std::string command = "gzip " + shellQuote(file_path) + " 2>/dev/null";
    const int result = std::system(command.c_str());
    return result == 0;
}

bool LogManager::isGzipAvailable() {
    return gzipCommandAvailable();
}

size_t LogManager::getFileSize(const std::string& file_path) {
    struct stat st;
    if (stat(file_path.c_str(), &st) == 0) {
        return static_cast<size_t>(st.st_size);
    }
    return 0;
}

time_t LogManager::getFileModTime(const std::string& file_path) {
    struct stat st;
    if (stat(file_path.c_str(), &st) == 0) {
        return st.st_mtime;
    }
    return 0;
}

std::string LogManager::getCurrentDate() {
    return dateForTime(time(nullptr));
}

std::string LogManager::getCurrentTimestamp() {
    const time_t now = time(nullptr);
    std::tm tm_value;
    localtime_r(&now, &tm_value);

    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y%m%d-%H%M%S", &tm_value);
    return std::string(buffer);
}

std::string LogManager::extractTimestamp(const std::string& filename) {
    const size_t start = filename.find('-');
    if (start == std::string::npos) {
        return "";
    }

    const size_t end = filename.find(".log", start + 1);
    if (end == std::string::npos) {
        return "";
    }

    return filename.substr(start + 1, end - start - 1);
}

void LogManager::logMessage(const std::string& level, const std::string& message) const {
    if (log_callback_) {
        log_callback_(level, message);
        return;
    }

    std::cerr << "[" << getCurrentTimestamp() << "] [LogManager] [" << level << "] "
              << message << std::endl;
}

} // namespace myqueue
