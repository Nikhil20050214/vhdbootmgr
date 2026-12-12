#pragma once
#include <string>
#include <functional>
#include <windows.h>

namespace core {

/// Captured exit status and decoded stdout/stderr text from a child process.
struct ProcessResult {
    int exitCode = -1;
    std::wstring stdoutStr;
    std::wstring stderrStr;
};

using OutputCallback = std::function<void(const std::wstring& line)>;

/// Execute a command line via CreateProcessW inside a kill-on-close Job Object.
/// If onStdout is provided, each stdout line is streamed in real time.
/// If timeoutMs > 0, terminates the process tree after timeoutMs milliseconds.
ProcessResult runProcess(const std::wstring& cmdline,
                         const std::wstring& workDir = L"",
                         OutputCallback onStdout = nullptr,
                         int timeoutMs = 0,
                         const std::wstring& tempDirOverride = L"");

} // namespace core
