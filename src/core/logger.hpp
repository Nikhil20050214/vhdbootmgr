#pragma once
#include <cstdint>
#include <string>
#include <fstream>
#include <mutex>
#include <windows.h>

namespace core {

/// Severity level for diagnostic log entries.
enum class LogLevel { INFO, WARN, ERR };

/// Thread-safe UTF-8 file logger with 5 MB rotation and optional stderr echoing.
class Logger {
public:
    static Logger& instance();

    /// Open (and rotate if > 5 MB) the target log file.
    void init(const std::wstring& logPath, bool quietOnFail = false);
    bool isInitialized() const;
    void log(LogLevel level, const std::wstring& msg);
    void logCmd(const std::wstring& cmdline, int exitCode, DWORD lastErr);
    void setConsoleEcho(bool enable);
    void flush();
    std::wstring getLogPath() const;

    /// Path resolution helper: uses exeDir\vhdbootmgr.log unless on WinPE X: or unwritable.
    static std::wstring selectLogPath(const std::wstring& exeDir,
                                      const std::wstring& tempDir,
                                      bool isWinPE,
                                      bool exeDirWritable);
private:
    Logger() = default;
    ~Logger() = default;
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;
    
    std::ofstream file_;
    mutable std::mutex mtx_;
    std::wstring path_;
    uint64_t bytesWrittenSession_ = 0;
    bool initialized_ = false;
    bool consoleEcho_ = true;
    bool writeErrorReported_ = false;
    
    static std::string toUtf8(const std::wstring& w);
    std::wstring timestamp() const;
    const wchar_t* levelStr(LogLevel lvl) const;
};

} // namespace core

#define LOG_INFO(msg) core::Logger::instance().log(core::LogLevel::INFO, msg)
#define LOG_WARN(msg) core::Logger::instance().log(core::LogLevel::WARN, msg)
#define LOG_ERR(msg)  core::Logger::instance().log(core::LogLevel::ERR, msg)
