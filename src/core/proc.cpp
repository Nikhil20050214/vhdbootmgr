#include "core/proc.hpp"
#include "core/guards.hpp"
#include "core/logger.hpp"
#include <atomic>
#include <thread>
#include <vector>

namespace core {

// ---------------------------------------------------------------------------
// Helper: read all bytes from a pipe, optionally invoking a per-line callback,
// and accumulate the full output as a wide string.
// ---------------------------------------------------------------------------
static UINT getLegacyOemCodePage() {
    DWORD sysOemCp = 0;
    if (GetLocaleInfoW(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTCODEPAGE | LOCALE_RETURN_NUMBER,
                       reinterpret_cast<LPWSTR>(&sysOemCp), sizeof(sysOemCp) / sizeof(wchar_t)) > 0 &&
        sysOemCp > 0 && sysOemCp != CP_UTF8) {
        return sysOemCp;
    }
    DWORD userOemCp = 0;
    if (GetLocaleInfoW(LOCALE_USER_DEFAULT, LOCALE_IDEFAULTCODEPAGE | LOCALE_RETURN_NUMBER,
                       reinterpret_cast<LPWSTR>(&userOemCp), sizeof(userOemCp) / sizeof(wchar_t)) > 0 &&
        userOemCp > 0 && userOemCp != CP_UTF8) {
        return userOemCp;
    }
    UINT conCp = GetConsoleOutputCP();
    if (conCp > 0 && conCp != CP_UTF8) {
        return conCp;
    }
    UINT acp = GetACP();
    if (acp > 0 && acp != CP_UTF8) {
        return acp;
    }
    return 437u;
}

static std::wstring decodeChildPipeBytes(const std::string& bytes) {
    if (bytes.empty()) return L"";
    // Try strict UTF-8 first (ASCII & UTF-8 tools); then try active/user/system OEM & legacy ANSI
    // because activeCodePage=UTF-8 makes CP_OEMCP/CP_ACP return 65001 for inbox Win32 tools.
    auto tryDecode = [&](UINT codePage, DWORD flags) -> std::wstring {
        int needed = MultiByteToWideChar(codePage, flags,
                                         bytes.c_str(), static_cast<int>(bytes.size()), nullptr, 0);
        if (needed <= 0) return L"";
        std::wstring out(static_cast<size_t>(needed), L'\0');
        if (MultiByteToWideChar(codePage, flags,
                                bytes.c_str(), static_cast<int>(bytes.size()), &out[0], needed) <= 0) {
            return L"";
        }
        return out;
    };

    if (std::wstring utf8 = tryDecode(CP_UTF8, MB_ERR_INVALID_CHARS); !utf8.empty()) {
        return utf8;
    }

    auto queryLocaleCp = [](LCID lcid, LCTYPE lcType) -> UINT {
        DWORD cpVal = 0;
        if (GetLocaleInfoW(lcid, lcType | LOCALE_RETURN_NUMBER,
                           reinterpret_cast<LPWSTR>(&cpVal), sizeof(cpVal) / sizeof(wchar_t)) > 0 &&
            cpVal > 0 && cpVal != CP_UTF8) {
            return static_cast<UINT>(cpVal);
        }
        return 0;
    };

    const UINT userOem = queryLocaleCp(LOCALE_USER_DEFAULT, LOCALE_IDEFAULTCODEPAGE);
    const UINT sysOem  = queryLocaleCp(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTCODEPAGE);
    const UINT conCp   = GetConsoleOutputCP();
    const UINT sysAcp  = queryLocaleCp(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE);

    std::vector<UINT> strictCandidates;
    auto addCand = [&](UINT cp) {
        if (cp == 0 || cp == CP_UTF8) return;
        for (UINT existing : strictCandidates) {
            if (existing == cp) return;
        }
        strictCandidates.push_back(cp);
    };
    // Prioritize active session/user OEM when changed (e.g. wpeutil SetUserLocale / chcp), else system OEM/ACP
    if (userOem != sysOem) addCand(userOem);
    if (conCp != 0 && conCp != CP_UTF8 && conCp != sysOem) addCand(conCp);
    addCand(sysOem);
    addCand(userOem);
    addCand(sysAcp);

    for (UINT cp : strictCandidates) {
        if (std::wstring s = tryDecode(cp, MB_ERR_INVALID_CHARS); !s.empty()) {
            return s;
        }
    }
    return tryDecode(getLegacyOemCodePage(), 0);
}

static std::wstring decodeChildPipeStream(const std::string& raw) {
    if (raw.empty()) return L"";
    std::wstring acc;
    acc.reserve(raw.size());
    size_t start = 0;
    while (start < raw.size()) {
        size_t nl = raw.find('\n', start);
        size_t end = (nl == std::string::npos) ? raw.size() : (nl + 1);
        acc += decodeChildPipeBytes(raw.substr(start, end - start));
        start = end;
    }
    return acc;
}

static void emitDecodedLine(const std::string& bytes, const OutputCallback& cb) {
    if (!cb || bytes.empty()) return;
    std::wstring wline = decodeChildPipeBytes(bytes);
    if (!wline.empty()) {
        try { cb(wline); } catch (...) {}
    }
}

static void terminateChildProcess(HANDLE hJob, bool inJob, HANDLE hProcess) noexcept {
    if (inJob) {
        TerminateJobObject(hJob, 1);
    }
    TerminateProcess(hProcess, 1);
    WaitForSingleObject(hProcess, 3000);
}

static void readPipeImpl(HANDLE hPipe,
                         std::wstring& accumulator,
                         OutputCallback cb,
                         const std::atomic<bool>& cancelRequested) {
    char buf[4096];
    DWORD bytesRead = 0;
    std::string raw;        // raw byte accumulator for full output
    std::string lineBuf;    // partial-line buffer for callback
    bool prevEndedWithCr = false;

    while (!cancelRequested.load(std::memory_order_acquire) &&
           ReadFile(hPipe, buf, sizeof(buf), &bytesRead, nullptr) && bytesRead > 0) {
        raw.append(buf, bytesRead);

        if (cb) {
            size_t appendOffset = 0;
            if (prevEndedWithCr) {
                prevEndedWithCr = false;
                if (buf[0] == '\n') {
                    appendOffset = 1;
                }
            }
            if (appendOffset < bytesRead) {
                lineBuf.append(buf + appendOffset, bytesRead - appendOffset);
            }
            size_t pos;
            while ((pos = lineBuf.find_first_of("\r\n")) != std::string::npos) {
                std::string line = lineBuf.substr(0, pos);
                if (lineBuf[pos] == '\r') {
                    if (pos + 1 == lineBuf.size()) {
                        lineBuf.clear();
                        prevEndedWithCr = true;
                    } else if (lineBuf[pos + 1] == '\n') {
                        lineBuf.erase(0, pos + 2);
                    } else {
                        lineBuf.erase(0, pos + 1);
                    }
                } else {
                    lineBuf.erase(0, pos + 1);
                }

                emitDecodedLine(line, cb);
            }
        }
    }

    // Flush any remaining partial line through the callback.
    if (cb && !lineBuf.empty()) {
        while (!lineBuf.empty() && (lineBuf.back() == '\r' || lineBuf.back() == '\n'))
            lineBuf.pop_back();
        emitDecodedLine(lineBuf, cb);
    }

    // Convert the raw output line-by-line so one legacy OEM byte does not degrade UTF-8 lines.
    if (!raw.empty()) {
        accumulator = decodeChildPipeStream(raw);
    }
}

// ---------------------------------------------------------------------------
// buildChildEnvWithTempOverride
// ---------------------------------------------------------------------------
static std::vector<wchar_t> buildChildEnvWithTempOverride(const std::wstring& tempDir) {
    std::vector<wchar_t> block;
    if (tempDir.empty()) return block;

    std::wstring cleanTemp = tempDir;
    while (cleanTemp.size() > 3 && (cleanTemp.back() == L'\\' || cleanTemp.back() == L'/')) {
        cleanTemp.pop_back();
    }

    LPWCH rawEnv = GetEnvironmentStringsW();
    if (!rawEnv) return block;
    struct EnvFreeGuard {
        LPWCH ptr = nullptr;
        ~EnvFreeGuard() noexcept {
            if (ptr) FreeEnvironmentStringsW(ptr);
        }
    } envGuard{ rawEnv };

    bool wroteTemp = false;
    bool wroteTmp = false;
    auto appendVar = [&](const std::wstring& entry) {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    };

    for (const wchar_t* p = rawEnv; *p != L'\0'; p += wcslen(p) + 1) {
        std::wstring entry(p);
        if (_wcsnicmp(entry.c_str(), L"TEMP=", 5) == 0) {
            if (!wroteTemp) {
                appendVar(L"TEMP=" + cleanTemp);
                wroteTemp = true;
            }
            continue;
        }
        if (_wcsnicmp(entry.c_str(), L"TMP=", 4) == 0) {
            if (!wroteTmp) {
                appendVar(L"TMP=" + cleanTemp);
                wroteTmp = true;
            }
            continue;
        }
        appendVar(entry);
    }
    if (!wroteTemp) appendVar(L"TEMP=" + cleanTemp);
    if (!wroteTmp) appendVar(L"TMP=" + cleanTemp);
    block.push_back(L'\0');
    return block;
}

// ---------------------------------------------------------------------------
// runProcess
// ---------------------------------------------------------------------------
ProcessResult runProcess(const std::wstring& cmdline,
                         const std::wstring& workDir,
                         OutputCallback onStdout,
                         int timeoutMs,
                         const std::wstring& tempDirOverride) {
    ProcessResult result;

    // ---- Create anonymous pipes for stdout and stderr -----------------------
    SECURITY_ATTRIBUTES sa{};
    sa.nLength        = sizeof(SECURITY_ATTRIBUTES);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    HANDLE hStdoutRead  = nullptr;
    HANDLE hStdoutWrite = nullptr;
    HANDLE hStderrRead  = nullptr;
    HANDLE hStderrWrite = nullptr;

    if (!CreatePipe(&hStdoutRead, &hStdoutWrite, &sa, 0)) {
        Logger::instance().logCmd(cmdline, -1, GetLastError());
        return result;
    }
    HandleGuard guardStdoutRead(hStdoutRead);
    HandleGuard guardStdoutWrite(hStdoutWrite);

    if (!CreatePipe(&hStderrRead, &hStderrWrite, &sa, 0)) {
        DWORD err = GetLastError();
        Logger::instance().logCmd(cmdline, -1, err);
        return result;
    }
    HandleGuard guardStderrRead(hStderrRead);
    HandleGuard guardStderrWrite(hStderrWrite);

    // Read ends must NOT be inherited by the child.
    SetHandleInformation(guardStdoutRead.get(), HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(guardStderrRead.get(), HANDLE_FLAG_INHERIT, 0);

    // ---- STARTUPINFOEX with explicit handle inheritance list ----------------
    HANDLE hNulInput = CreateFileW(L"NUL", GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   &sa, OPEN_EXISTING, 0, nullptr);
    HandleGuard guardNulInput(hNulInput ? hNulInput : INVALID_HANDLE_VALUE);

    STARTUPINFOEXW siEx{};
    siEx.StartupInfo.cb         = sizeof(STARTUPINFOEXW);
    siEx.StartupInfo.dwFlags    = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    siEx.StartupInfo.hStdOutput = hStdoutWrite;
    siEx.StartupInfo.hStdError  = hStderrWrite;
    siEx.StartupInfo.hStdInput  = guardNulInput.valid() ? guardNulInput.get() : nullptr;
    siEx.StartupInfo.wShowWindow = SW_HIDE;

    HANDLE inheritList[3] = { hStdoutWrite, hStderrWrite, nullptr };
    size_t inheritCount = 2;
    if (guardNulInput.valid()) {
        inheritList[inheritCount++] = guardNulInput.get();
    }

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<BYTE> attrBuf(attrSize);
    struct AttrListGuard {
        LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
        ~AttrListGuard() noexcept {
            if (list) DeleteProcThreadAttributeList(list);
        }
    } attrGuard;

    DWORD creationFlags = CREATE_NO_WINDOW;
    if (attrSize > 0) {
        auto* candidateList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
        if (InitializeProcThreadAttributeList(candidateList, 1, 0, &attrSize)) {
            attrGuard.list = candidateList;
            if (UpdateProcThreadAttribute(candidateList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                          inheritList, inheritCount * sizeof(HANDLE),
                                          nullptr, nullptr)) {
                siEx.lpAttributeList = candidateList;
                creationFlags |= EXTENDED_STARTUPINFO_PRESENT;
            }
        }
    }
    if ((creationFlags & EXTENDED_STARTUPINFO_PRESENT) == 0) {
        siEx.StartupInfo.cb = sizeof(STARTUPINFOW);
    }

    // ---- Mutable command-line buffer ----------------------------------------
    std::vector<wchar_t> cmdBuf(cmdline.begin(), cmdline.end());
    cmdBuf.push_back(L'\0');

    PROCESS_INFORMATION pi{};

    std::vector<wchar_t> customEnv = buildChildEnvWithTempOverride(tempDirOverride);
    DWORD launchFlags = creationFlags | CREATE_SUSPENDED;
    if (!customEnv.empty()) {
        launchFlags |= CREATE_UNICODE_ENVIRONMENT;
    }
    BOOL ok = CreateProcessW(
        nullptr,
        cmdBuf.data(),
        nullptr,                   // process attributes
        nullptr,                   // thread attributes
        TRUE,                      // inherit handles (restricted by PROC_THREAD_ATTRIBUTE_HANDLE_LIST when available)
        launchFlags,               // suspended until Job Object assignment completes
        customEnv.empty() ? nullptr : customEnv.data(),
        workDir.empty() ? nullptr : workDir.c_str(),
        &siEx.StartupInfo,
        &pi);

    if (!ok) {
        DWORD err = GetLastError();
        Logger::instance().logCmd(cmdline, -1, err);
        return result;
    }

    // Wrap process / thread handles in RAII guards immediately.
    HandleGuard hProcess(pi.hProcess);
    HandleGuard hThread(pi.hThread);

    // Best-effort Job Object so parent termination / Ctrl+C or timeout kills child tree cleanly
    HandleGuard hJob(CreateJobObjectW(nullptr, nullptr));
    bool inJob = false;
    if (hJob.valid()) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(hJob.get(), JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        inJob = (AssignProcessToJobObject(hJob.get(), pi.hProcess) != FALSE);
    }
    ResumeThread(pi.hThread);

    // CRITICAL: close parent's write/nul ends so the reader threads see EOF cleanly.
    guardStdoutWrite.reset();
    guardStderrWrite.reset();
    guardNulInput.reset();

    // ---- Spawn reader threads -----------------------------------------------
    std::wstring stdoutAccum;
    std::wstring stderrAccum;
    std::atomic<bool> cancelOutIo{ false };
    std::atomic<bool> cancelErrIo{ false };
    std::atomic<HANDLE> hOutWinThread{ nullptr };
    std::atomic<HANDLE> hErrWinThread{ nullptr };
    HandleGuard hOutReady(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    HandleGuard hErrReady(CreateEventW(nullptr, TRUE, FALSE, nullptr));

    struct ThreadHandleCleanup {
        std::atomic<HANDLE>& hAtom;
        ~ThreadHandleCleanup() noexcept {
            HANDLE h = hAtom.exchange(nullptr, std::memory_order_acq_rel);
            if (h && h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    } outHandleCleanup{ hOutWinThread }, errHandleCleanup{ hErrWinThread };

    auto cancelReader = [&](HANDLE hPipe, std::atomic<HANDLE>& hThreadAtom, HANDLE hReadyEv) noexcept {
        CancelIoEx(hPipe, nullptr);
        if (hReadyEv && hReadyEv != INVALID_HANDLE_VALUE) {
            WaitForSingleObject(hReadyEv, 500);
        }
        HANDLE hWinT = hThreadAtom.load(std::memory_order_acquire);
        if (hWinT && hWinT != INVALID_HANDLE_VALUE) {
            for (int r = 0; r < 500; ++r) {
                CancelSynchronousIo(hWinT);
                CancelIoEx(hPipe, nullptr);
                if (WaitForSingleObject(hWinT, 20) == WAIT_OBJECT_0) break;
            }
        }
    };

    auto waitOrDrainAfterExit = [&](HANDLE hPipe,
                                    std::atomic<HANDLE>& hThreadAtom,
                                    HANDLE hReadyEv,
                                    std::atomic<bool>& cancelFlag) noexcept {
        if (hReadyEv && hReadyEv != INVALID_HANDLE_VALUE) {
            WaitForSingleObject(hReadyEv, 500);
        }
        HANDLE hWinT = hThreadAtom.load(std::memory_order_acquire);
        if (!hWinT || hWinT == INVALID_HANDLE_VALUE) return;
        ULONGLONG idleStart = GetTickCount64();
        while (WaitForSingleObject(hWinT, 50) == WAIT_TIMEOUT) {
            DWORD avail = 0;
            if (PeekNamedPipe(hPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                idleStart = GetTickCount64();
                continue;
            }
            // No data available after child exit: an orphaned grandchild (e.g. DismHost.exe
            // in WinPE 3.x without nested Job Objects) may still hold the write pipe handle.
            if (GetTickCount64() - idleStart >= 1500ULL) {
                cancelFlag.store(true, std::memory_order_release);
                cancelReader(hPipe, hThreadAtom, hReadyEv);
                break;
            }
        }
    };

    struct ThreadJoinGuard {
        std::thread& t;
        HANDLE hPipe;
        std::atomic<HANDLE>& hThreadAtom;
        HANDLE hReadyEv;
        std::atomic<bool>& cancelFlag;
        bool& timedOut;
        decltype(cancelReader)& cancelFn;
        ~ThreadJoinGuard() {
            if (t.joinable()) {
                if (timedOut) {
                    cancelFlag.store(true, std::memory_order_release);
                    cancelFn(hPipe, hThreadAtom, hReadyEv);
                }
                t.join();
            }
        }
    };

    auto readerWorker = [](HANDLE hPipe, std::wstring& accum, OutputCallback cb,
                           std::atomic<bool>& cancelFlag, std::atomic<HANDLE>& hThreadAtom, HANDLE hReadyEv) {
        // Duplicate the actual OS thread handle because winpthreads std::thread::native_handle() is pthread_t
        HANDLE hReal = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                            GetCurrentProcess(), &hReal, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            hThreadAtom.store(hReal, std::memory_order_release);
        }
        if (hReadyEv && hReadyEv != INVALID_HANDLE_VALUE) {
            SetEvent(hReadyEv);
        }
        readPipeImpl(hPipe, accum, std::move(cb), cancelFlag);
    };

    bool timedOut = false;
    std::thread convergentOut;
    std::thread convergentErr;
    try {
        convergentOut = std::thread(readerWorker,
                                    hStdoutRead,
                                    std::ref(stdoutAccum),
                                    onStdout,
                                    std::ref(cancelOutIo),
                                    std::ref(hOutWinThread),
                                    hOutReady.get());
        convergentErr = std::thread(readerWorker,
                                    hStderrRead,
                                    std::ref(stderrAccum),
                                    OutputCallback{ nullptr },
                                    std::ref(cancelErrIo),
                                    std::ref(hErrWinThread),
                                    hErrReady.get());
    } catch (...) {
        timedOut = true;
        cancelOutIo.store(true, std::memory_order_release);
        cancelErrIo.store(true, std::memory_order_release);
        terminateChildProcess(hJob.get(), inJob, pi.hProcess);
        if (convergentOut.joinable()) {
            cancelReader(hStdoutRead, hOutWinThread, hOutReady.get());
            convergentOut.join();
        }
        if (convergentErr.joinable()) {
            cancelReader(hStderrRead, hErrWinThread, hErrReady.get());
            convergentErr.join();
        }
        throw;
    }
    ThreadJoinGuard joinOut{ convergentOut, hStdoutRead, hOutWinThread, hOutReady.get(), cancelOutIo, timedOut, cancelReader };
    ThreadJoinGuard joinErr{ convergentErr, hStderrRead, hErrWinThread, hErrReady.get(), cancelErrIo, timedOut, cancelReader };

    // ---- Wait for process ---------------------------------------------------
    if (timeoutMs > 0) {
        DWORD waitResult = WaitForSingleObject(pi.hProcess,
                                               static_cast<DWORD>(timeoutMs));
        if (waitResult == WAIT_TIMEOUT) {
            timedOut = true;
            cancelOutIo.store(true, std::memory_order_release);
            cancelErrIo.store(true, std::memory_order_release);
            terminateChildProcess(hJob.get(), inJob, pi.hProcess);
            cancelReader(hStdoutRead, hOutWinThread, hOutReady.get());
            cancelReader(hStderrRead, hErrWinThread, hErrReady.get());
        }
    } else {
        WaitForSingleObject(pi.hProcess, INFINITE);
    }

    // ---- Retrieve exit code -------------------------------------------------
    DWORD exitCode = static_cast<DWORD>(-1);
    DWORD cmdErr = 0;
    if (!GetExitCodeProcess(pi.hProcess, &exitCode)) {
        cmdErr = GetLastError();
        result.exitCode = -1;
    } else {
        result.exitCode = static_cast<int>(exitCode);
    }

    // ---- Join reader threads (drain stdout & stderr concurrently) ----
    if (!timedOut) {
        std::thread errDrain([&]() noexcept {
            waitOrDrainAfterExit(hStderrRead, hErrWinThread, hErrReady.get(), cancelErrIo);
        });
        waitOrDrainAfterExit(hStdoutRead, hOutWinThread, hOutReady.get(), cancelOutIo);
        if (errDrain.joinable()) errDrain.join();
    }
    if (convergentOut.joinable()) convergentOut.join();
    if (convergentErr.joinable()) convergentErr.join();
    if (!timedOut && inJob && hJob.valid()) {
        // Reap any leftover child-tree processes (e.g. lingering DismHost.exe) after parent exit
        TerminateJobObject(hJob.get(), static_cast<UINT>(result.exitCode));
    }

    result.stdoutStr = std::move(stdoutAccum);
    result.stderrStr = std::move(stderrAccum);

    // ---- Log ----------------------------------------------------------------
    Logger::instance().logCmd(cmdline, result.exitCode, cmdErr);

    return result;
}

} // namespace core
