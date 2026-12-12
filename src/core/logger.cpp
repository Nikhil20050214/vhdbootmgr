#include "core/logger.hpp"
#include "core/utils.hpp"
#include <iomanip>
#include <sstream>
#include <ctime>
#include <chrono>
#include <filesystem>

namespace core {

static void writeStderrLine(const std::wstring& text, const std::string& utf8Fallback) {
    HANDLE hErr = GetStdHandle(STD_ERROR_HANDLE);
    if (!hErr || hErr == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD written = 0;
    if (!WriteConsoleW(hErr, text.c_str(), static_cast<DWORD>(text.size()), &written, nullptr) &&
        !utf8Fallback.empty()) {
        DWORD bw = 0;
        WriteFile(hErr, utf8Fallback.data(), static_cast<DWORD>(utf8Fallback.size()), &bw, nullptr);
    }
}

// ---------------------------------------------------------------------------
// Meyer's singleton
// ---------------------------------------------------------------------------
Logger& Logger::instance() {
    // Immortal process-lifetime instance avoids CRT exit teardown ordering UB
    // if destructors log while tearing down handles/mounts.
    static Logger* inst = new Logger();
    return *inst;
}

// ---------------------------------------------------------------------------
// Timestamp: [YYYY-MM-DD HH:MM:SS.mmm]
// ---------------------------------------------------------------------------
std::wstring Logger::timestamp() const {
    using namespace std::chrono;

    auto now   = system_clock::now();
    auto timeT = system_clock::to_time_t(now);
    auto ms    = (duration_cast<milliseconds>(now.time_since_epoch()) % 1000).count();
    if (ms < 0) ms = 0;

    std::tm tm{};
    if (localtime_s(&tm, &timeT) != 0) {
        return L"[1970-01-01 00:00:00.000]";
    }

    std::wostringstream wss;
    wss << L"[" << std::put_time(&tm, L"%Y-%m-%d %H:%M:%S")
        << L"." << std::setfill(L'0') << std::setw(3) << ms
        << L"]";
    return wss.str();
}

// ---------------------------------------------------------------------------
// Level tag (fixed-width for aligned columns)
// ---------------------------------------------------------------------------
const wchar_t* Logger::levelStr(LogLevel lvl) const {
    switch (lvl) {
        case LogLevel::INFO: return L"INFO ";
        case LogLevel::WARN: return L"WARN ";
        case LogLevel::ERR:  return L"ERROR";
    }
    return L"?????";
}

// ---------------------------------------------------------------------------
// UTF-8 conversion helper (avoids C-locale wofstream failures on Unicode)
// ---------------------------------------------------------------------------
std::string Logger::toUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &out[0], needed, nullptr, nullptr);
    return out;
}

// ---------------------------------------------------------------------------
// Initialise the log file (append mode; safely closes any previous file)
// ---------------------------------------------------------------------------
void Logger::init(const std::wstring& logPath, bool quietOnFail) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (file_.is_open()) {
        file_.flush();
        file_.close();
    }
    file_.clear();
    initialized_ = false;
    writeErrorReported_ = false;
    bytesWrittenSession_ = 0;
    path_ = logPath;

    // Rotate log file if it exceeds 5 MB (1 MB on WinPE RAMDisk) to prevent unbounded growth
    const uint64_t maxLogBytes = isWinPeRamdiskPath(path_) ? (1ULL * 1024 * 1024) : (5ULL * 1024 * 1024);
    std::error_code ec;
    uint64_t curSize = std::filesystem::file_size(std::filesystem::path(path_), ec);
    if (!ec && curSize > maxLogBytes) {
        std::wstring backupPath = path_ + L".1";
        MoveFileExW(path_.c_str(), backupPath.c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    std::error_code dirEc;
    auto parent = std::filesystem::path(path_).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, dirEc);
    }

    file_.open(std::filesystem::path(path_), std::ios::binary | std::ios::app);
    if (file_.is_open()) {
        std::string hdr = "\n========================================\n" +
                          toUtf8(timestamp() + L" vhdbootmgr v1.0 session started\n") +
                          "========================================\n\n";
        file_.write(hdr.data(), static_cast<std::streamsize>(hdr.size()));
        file_.flush();
        if (!file_.fail()) {
            initialized_ = true;
            bytesWrittenSession_ = static_cast<uint64_t>(hdr.size());
        } else {
            file_.close();
            if (!quietOnFail) {
                std::wstring errLine = L"[Logger] Failed writing initial header to log file: " + path_ + L"\n";
                writeStderrLine(errLine, toUtf8(errLine));
            }
        }
    } else if (!quietOnFail) {
        std::wstring errLine = L"[Logger] Failed to open log file: " + path_ + L"\n";
        writeStderrLine(errLine, toUtf8(errLine));
    }
}

bool Logger::isInitialized() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return initialized_;
}

std::wstring Logger::selectLogPath(const std::wstring& exeDir,
                                   const std::wstring& tempDir,
                                   bool isWinPE,
                                   bool exeDirWritable) {
    bool isRamdisk = startsWithIgnoreCase(exeDir, L"X:") || isWinPeRamdiskPath(exeDir);
    std::wstring cleanExe = stripTrailingSlashes(exeDir);
    if (!cleanExe.empty() && !(isWinPE && isRamdisk) && exeDirWritable) {
        return ensureTrailingBackslash(cleanExe) + L"vhdbootmgr.log";
    }
    return ensureTrailingBackslash(tempDir) + L"vhdbootmgr.log";
}

// ---------------------------------------------------------------------------
// Core log routine
// ---------------------------------------------------------------------------
void Logger::log(LogLevel level, const std::wstring& msg) {
    std::lock_guard<std::mutex> lk(mtx_);

    std::wstring line = timestamp() + L" " + levelStr(level) + L" " + msg + L"\n";
    std::string utf8 = toUtf8(line);

    if (initialized_) {
        const uint64_t sessionCapBytes = isWinPeRamdiskPath(path_) ? (1ULL * 1024 * 1024) : (5ULL * 1024 * 1024);
        if (!utf8.empty()) {
            if (bytesWrittenSession_ + utf8.size() > sessionCapBytes) {
                file_.flush();
                file_.close();
                std::wstring backupPath = path_ + L".1";
                MoveFileExW(path_.c_str(), backupPath.c_str(), MOVEFILE_REPLACE_EXISTING);
                file_.clear();
                file_.open(std::filesystem::path(path_), std::ios::binary | std::ios::app);
                bytesWrittenSession_ = 0;
                if (!file_.is_open()) {
                    initialized_ = false;
                }
            }
            if (initialized_) {
                file_.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
                file_.flush();
                if (file_.fail()) {
                    file_.close();
                    initialized_ = false;
                    if (!writeErrorReported_ && consoleEcho_) {
                        writeErrorReported_ = true;
                        std::wstring errLine = L"[Logger] Disk full or write error on log file: " + path_ + L"\n";
                        writeStderrLine(errLine, toUtf8(errLine));
                    }
                } else {
                    bytesWrittenSession_ += static_cast<uint64_t>(utf8.size());
                }
            }
        }

        // Echo warnings and errors to stderr only if console echo is enabled (disabled during active TUI)
        if (level >= LogLevel::WARN && consoleEcho_) {
            writeStderrLine(line, utf8);
        }
    } else if (consoleEcho_) {
        // No log file yet — dump to stderr if echo is enabled.
        writeStderrLine(line, utf8);
    }
}

void Logger::setConsoleEcho(bool enable) {
    std::lock_guard<std::mutex> lk(mtx_);
    consoleEcho_ = enable;
}

void Logger::flush() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (initialized_ && file_.is_open()) {
        file_.flush();
    }
}

// ---------------------------------------------------------------------------
// Convenience: log a command execution result
// ---------------------------------------------------------------------------
void Logger::logCmd(const std::wstring& cmdline, int exitCode, DWORD lastErr) {
    std::wstring formatted =
        L"CMD: " + cmdline +
        L" | ExitCode=" + std::to_wstring(exitCode) +
        L" | LastError=" + std::to_wstring(lastErr);

    log(exitCode == 0 ? LogLevel::INFO : LogLevel::WARN, formatted);
}

// ---------------------------------------------------------------------------
// Accessor
// ---------------------------------------------------------------------------
std::wstring Logger::getLogPath() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return path_;
}

} // namespace core
