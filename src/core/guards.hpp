#pragma once
// ============================================================================
// guards.hpp — RAII guards and emergency teardown system (header-only)
// Part of vhdbootmgr / core
// ============================================================================

#include <windows.h>
#include <virtdisk.h>

#include <mutex>
#include <vector>
#include <string>
#include <cstdint>
#include <algorithm>
#include <atomic>
#include <filesystem>

namespace core {

// ============================================================================
// ErrorModeGuard — RAII suppressor for Win32 critical media error popups
// ============================================================================
class ErrorModeGuard {
public:
    explicit ErrorModeGuard(UINT mode = SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX) noexcept
        : prev_(::SetErrorMode(mode)) {}
    ~ErrorModeGuard() noexcept { ::SetErrorMode(prev_); }
    ErrorModeGuard(const ErrorModeGuard&) = delete;
    ErrorModeGuard& operator=(const ErrorModeGuard&) = delete;
private:
    UINT prev_;
};

inline std::atomic<void(*)() noexcept> g_emergencyUiRestoreHook{ nullptr };
inline std::atomic<bool> g_inEmergencyCtrlHandler{ false };

/// Register an emergency UI restore callback invoked by consoleCtrlHandler on Ctrl+C/Close.
inline void setEmergencyUiRestoreHook(void (*hook)() noexcept) noexcept {
    g_emergencyUiRestoreHook.store(hook, std::memory_order_release);
}

namespace detail {

bool detachVdiskFallbackByPath(const std::wstring& vdiskPath) noexcept;

inline void removeDosDriveMapping(const std::wstring& dosDriveName) noexcept {
    std::wstring path = dosDriveName + L"\\";
    ::DeleteVolumeMountPointW(path.c_str());
    ::DefineDosDeviceW(DDD_REMOVE_DEFINITION, dosDriveName.c_str(), nullptr);
}

inline bool detachVirtualDiskWithRetry(HANDLE h, int maxRetries) noexcept {
    if (h == INVALID_HANDLE_VALUE || h == nullptr) {
        return true;
    }
    DWORD ret = ::DetachVirtualDisk(h, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
    for (int r = 0; r < maxRetries && ret == ERROR_SHARING_VIOLATION; ++r) {
        ::Sleep(200);
        ret = ::DetachVirtualDisk(h, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
    }
    return ret == ERROR_SUCCESS || ret == ERROR_NOT_READY || ret == ERROR_DEV_NOT_EXIST;
}

inline LONG flushAndUnloadHive(HKEY rootKey, const std::wstring& subkey, int maxRetries) noexcept {
    HKEY hKey = nullptr;
    if (::RegOpenKeyExW(rootKey, subkey.c_str(), 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        ::RegFlushKey(hKey);
        ::RegCloseKey(hKey);
    }
    LONG ret = ::RegUnLoadKeyW(rootKey, subkey.c_str());
    for (int r = 0; r < maxRetries && (ret == ERROR_BUSY || ret == ERROR_SHARING_VIOLATION || ret == ERROR_ACCESS_DENIED); ++r) {
        ::Sleep(100);
        ret = ::RegUnLoadKeyW(rootKey, subkey.c_str());
    }
    return ret;
}

} // namespace detail

// ============================================================================
// MountRecord — describes a single resource that must be torn down on exit
// ============================================================================
struct MountRecord {
    enum class Type { HIVE, VHDX, DRIVE_LETTER, TEMP_DIR };
    Type            type = Type::DRIVE_LETTER;
    std::wstring    name;
    HANDLE          handle = INVALID_HANDLE_VALUE;
    std::wstring    restorePath;
    DWORD           restoreAttrs = 0;
    wchar_t         mountedDrive = 0;
    std::wstring    vdiskPath;
};

// ============================================================================
// EmergencyRegistry — thread-safe Meyer's singleton that tracks active mounts
// ============================================================================
class EmergencyRegistry {
public:
    static EmergencyRegistry& instance() {
        // Immortal process-lifetime instance avoids static destruction ordering issues
        // when other singletons (e.g. BcdManager) tear down mounts during exit().
        static EmergencyRegistry* inst = new EmergencyRegistry();
        return *inst;
    }

    bool registerMount(MountRecord rec) {
        std::lock_guard<std::mutex> lk(mu_);
        if (emergencyClosed_) return false;
        records_.push_back(std::move(rec));
        return true;
    }

    void updateMountAttributes(const std::wstring& name, const std::wstring& restorePath, DWORD restoreAttrs) {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& r : records_) {
            if (r.name == name) {
                r.restorePath = restorePath;
                r.restoreAttrs = restoreAttrs;
                return;
            }
        }
    }

    void updateMountDrive(const std::wstring& name, wchar_t mountedDrive) {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& r : records_) {
            if (r.name == name) {
                r.mountedDrive = mountedDrive;
                return;
            }
        }
    }

    void updateVdiskPath(const std::wstring& name, const std::wstring& vdiskPath) {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& r : records_) {
            if (r.name == name) {
                r.vdiskPath = vdiskPath;
                return;
            }
        }
    }

    bool unregister(const std::wstring& name) {
        std::lock_guard<std::mutex> lk(mu_);
        size_t before = records_.size();
        records_.erase(
            std::remove_if(records_.begin(), records_.end(),
                           [&](const MountRecord& r) { return r.name == name; }),
            records_.end());
        return records_.size() < before;
    }

    bool isTracked(const std::wstring& name) const {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& r : records_) {
            if (r.name == name) return true;
        }
        return false;
    }

    std::mutex& teardownMutex() noexcept { return teardownMtx_; }

    static void writeStderr(const std::wstring& msg) {
        HANDLE hErr = ::GetStdHandle(STD_ERROR_HANDLE);
        if (hErr && hErr != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            if (!::WriteConsoleW(hErr, msg.c_str(), static_cast<DWORD>(msg.size()), &written, nullptr)) {
                int needed = ::WideCharToMultiByte(CP_UTF8, 0, msg.data(), static_cast<int>(msg.size()),
                                                   nullptr, 0, nullptr, nullptr);
                if (needed > 0) {
                    std::string utf8(static_cast<size_t>(needed), '\0');
                    ::WideCharToMultiByte(CP_UTF8, 0, msg.data(), static_cast<int>(msg.size()),
                                          &utf8[0], needed, nullptr, nullptr);
                    DWORD bytesWritten = 0;
                    ::WriteFile(hErr, utf8.data(), static_cast<DWORD>(utf8.size()), &bytesWritten, nullptr);
                }
            }
        }
    }

    // Tear down every registered resource in REVERSE order.
    // Uses WriteConsoleW / WriteFile (or collects messages) — Logger may already be destroyed.
    void teardownAll(std::vector<std::wstring>* outErrors = nullptr) {
        std::lock_guard<std::mutex> tlk(teardownMtx_);
        const bool emergencyMode = g_inEmergencyCtrlHandler.load(std::memory_order_acquire);
        const int hiveRetries = emergencyMode ? 0 : 5;
        const int vhdRetries  = emergencyMode ? 0 : 3;
        auto emitErr = [&](const std::wstring& msg) {
            if (outErrors) outErrors->push_back(msg);
            else writeStderr(msg + L"\n");
        };

        for (;;) {
            std::vector<MountRecord> toTeardown;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (emergencyMode) emergencyClosed_ = true;
                toTeardown.swap(records_);
            }
            if (toTeardown.empty()) break;

            for (auto it = toTeardown.rbegin(); it != toTeardown.rend(); ++it) {
                try {
                    switch (it->type) {
                    case MountRecord::Type::HIVE: {
                        LSTATUS st = detail::flushAndUnloadHive(HKEY_LOCAL_MACHINE, it->name, hiveRetries);
                        if (st != ERROR_SUCCESS && st != ERROR_INVALID_PARAMETER && st != ERROR_FILE_NOT_FOUND) {
                            emitErr(L"[EmergencyRegistry] RegUnLoadKeyW failed for: " + it->name);
                        }
                        break;
                    }
                    case MountRecord::Type::VHDX: {
                        if (it->mountedDrive != 0) {
                            std::wstring volPath = L"\\\\.\\" + std::wstring(1, it->mountedDrive) + L":";
                            HANDLE hVol = ::CreateFileW(volPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                        nullptr, OPEN_EXISTING, 0, nullptr);
                            if (hVol != INVALID_HANDLE_VALUE) {
                                ::FlushFileBuffers(hVol);
                                ::CloseHandle(hVol);
                            }
                        }
                        bool detachedOk = true;
                        if (it->handle != INVALID_HANDLE_VALUE && it->handle != nullptr) {
                            detachedOk = detail::detachVirtualDiskWithRetry(it->handle, vhdRetries);
                            ::CloseHandle(it->handle);
                        }
                        if (!detachedOk && !emergencyMode && !it->vdiskPath.empty()) {
                            detachedOk = detail::detachVdiskFallbackByPath(it->vdiskPath);
                        }
                        if (!detachedOk) {
                            emitErr(L"[EmergencyRegistry] DetachVirtualDisk failed for: " + it->name);
                        }
                        if (detachedOk && !it->restorePath.empty() && it->restoreAttrs != 0) {
                            ::SetFileAttributesW(it->restorePath.c_str(), it->restoreAttrs);
                        }
                        break;
                    }
                    case MountRecord::Type::DRIVE_LETTER: {
                        detail::removeDosDriveMapping(it->name);
                        break;
                    }
                    case MountRecord::Type::TEMP_DIR: {
                        if (!it->name.empty()) {
                            std::error_code ec;
                            std::filesystem::remove_all(it->name, ec);
                        }
                        break;
                    }
                    } // switch
                } catch (...) {
                    emitErr(L"[EmergencyRegistry] Exception during teardown of: " + it->name);
                }
            }
            if (emergencyMode) break;
        }
    }

private:
    EmergencyRegistry() = default;
    ~EmergencyRegistry() = default;
    EmergencyRegistry(const EmergencyRegistry&) = delete;
    EmergencyRegistry& operator=(const EmergencyRegistry&) = delete;

    mutable std::mutex       mu_;
    std::mutex               teardownMtx_;
    std::vector<MountRecord> records_;
    bool                     emergencyClosed_ = false;
};

// ============================================================================
// Console Ctrl handler — routes shutdown signals to emergency teardown
// ============================================================================
inline BOOL WINAPI consoleCtrlHandler(DWORD dwCtrlType) {
    switch (dwCtrlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT: {
        g_inEmergencyCtrlHandler.store(true, std::memory_order_release);
        std::vector<std::wstring> errs;
        try {
            EmergencyRegistry::instance().teardownAll(&errs);
        } catch (...) {}
        if (auto hook = g_emergencyUiRestoreHook.load(std::memory_order_acquire)) {
            try { hook(); } catch (...) {}
        }
        for (const auto& e : errs) {
            EmergencyRegistry::writeStderr(e + L"\n");
        }
        // Return FALSE so default handler terminates cleanly instead of keeping
        // live RAII objects running against handles closed during teardownAll().
        return FALSE;
    }
    default:
        return FALSE;
    }
}

// ============================================================================
// HandleGuard — move-only RAII wrapper for a raw Win32 HANDLE
// ============================================================================
class HandleGuard {
public:
    explicit HandleGuard(HANDLE h = INVALID_HANDLE_VALUE) noexcept
        : h_(h) {}

    ~HandleGuard() noexcept {
        try {
            if (h_ != INVALID_HANDLE_VALUE && h_ != nullptr)
                ::CloseHandle(h_);
        } catch (...) {
            // Best-effort — cannot propagate from dtor.
        }
    }

    // Move construction
    HandleGuard(HandleGuard&& other) noexcept
        : h_(other.h_) {
        other.h_ = INVALID_HANDLE_VALUE;
    }

    // Move assignment
    HandleGuard& operator=(HandleGuard&& other) noexcept {
        if (this != &other) {
            try {
                if (h_ != INVALID_HANDLE_VALUE && h_ != nullptr)
                    ::CloseHandle(h_);
            } catch (...) {}
            h_ = other.h_;
            other.h_ = INVALID_HANDLE_VALUE;
        }
        return *this;
    }

    // Deleted copy
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;

    HANDLE get() const noexcept { return h_; }

    HANDLE release() noexcept {
        HANDLE tmp = h_;
        h_ = INVALID_HANDLE_VALUE;
        return tmp;
    }

    void reset(HANDLE newH = INVALID_HANDLE_VALUE) noexcept {
        if (h_ != INVALID_HANDLE_VALUE && h_ != nullptr) {
            try { ::CloseHandle(h_); } catch (...) {}
        }
        h_ = newH;
    }

    bool valid() const noexcept {
        return h_ != INVALID_HANDLE_VALUE && h_ != nullptr;
    }

private:
    HANDLE h_;
};

// ============================================================================
// VirtualDiskGuard — move-only RAII guard for a virtual-disk HANDLE
// ============================================================================
class VirtualDiskGuard {
public:
    explicit VirtualDiskGuard(HANDLE h = INVALID_HANDLE_VALUE) noexcept
        : h_(h), attached_(false) {}

    ~VirtualDiskGuard() noexcept {
        detach();
    }

    // Move construction
    VirtualDiskGuard(VirtualDiskGuard&& other) noexcept
        : h_(other.h_)
        , attached_(other.attached_)
        , mountedDrive_(other.mountedDrive_)
        , vdiskPath_(std::move(other.vdiskPath_))
        , restorePath_(std::move(other.restorePath_))
        , restoreAttrs_(other.restoreAttrs_)
        , emergencyKey_(std::move(other.emergencyKey_)) {
        other.h_ = INVALID_HANDLE_VALUE;
        other.attached_ = false;
        other.mountedDrive_ = 0;
        other.restoreAttrs_ = 0;
    }

    // Move assignment
    VirtualDiskGuard& operator=(VirtualDiskGuard&& other) noexcept {
        if (this != &other) {
            detach();
            h_ = other.h_;
            attached_ = other.attached_;
            mountedDrive_ = other.mountedDrive_;
            vdiskPath_ = std::move(other.vdiskPath_);
            restorePath_ = std::move(other.restorePath_);
            restoreAttrs_ = other.restoreAttrs_;
            emergencyKey_ = std::move(other.emergencyKey_);
            other.h_ = INVALID_HANDLE_VALUE;
            other.attached_ = false;
            other.mountedDrive_ = 0;
            other.restoreAttrs_ = 0;
        }
        return *this;
    }

    // Deleted copy
    VirtualDiskGuard(const VirtualDiskGuard&) = delete;
    VirtualDiskGuard& operator=(const VirtualDiskGuard&) = delete;

    void setAttached(bool a) noexcept {
        if (a && (h_ == INVALID_HANDLE_VALUE || h_ == nullptr)) {
            return;
        }
        if (a && !attached_) {
            registerEmergency();
            attached_ = true;
        } else if (!a && attached_) {
            detach();
        } else {
            attached_ = a;
        }
    }

    void setMountedDrive(wchar_t driveLetter) noexcept {
        mountedDrive_ = driveLetter;
        if (attached_ && !emergencyKey_.empty()) {
            try { EmergencyRegistry::instance().updateMountDrive(emergencyKey_, driveLetter); } catch (...) {}
        }
    }

    void setVdiskPath(const std::wstring& path) {
        vdiskPath_ = path;
        if (attached_ && !emergencyKey_.empty()) {
            EmergencyRegistry::instance().updateVdiskPath(emergencyKey_, path);
        }
    }

    /// Record file path/attributes (e.g. FILE_ATTRIBUTE_READONLY) to restore only after clean detach.
    void setRestoreAttributes(const std::wstring& path, DWORD attrs) {
        if (vdiskPath_.empty()) setVdiskPath(path);
        restorePath_ = path;
        restoreAttrs_ = attrs;
        if (attached_ && !emergencyKey_.empty()) {
            EmergencyRegistry::instance().updateMountAttributes(emergencyKey_, path, attrs);
        }
    }

    void detach() noexcept {
        (void)detachChecked();
    }

    bool detachChecked() noexcept {
        HANDLE localH = INVALID_HANDLE_VALUE;
        bool localAttached = false;
        wchar_t localDrive = 0;
        std::wstring localVdiskPath;
        std::wstring localRestorePath;
        DWORD localRestoreAttrs = 0;
        {
            try {
                std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
                bool wasTracked = !emergencyKey_.empty();
                bool stillTracked = unregisterEmergency();
                if (wasTracked && !stillTracked) {
                    // EmergencyRegistry::teardownAll() already detached and closed this handle
                    resetStateLocked();
                    return true;
                }
                localH = h_;
                localAttached = attached_;
                localDrive = mountedDrive_;
                localVdiskPath = std::move(vdiskPath_);
                localRestorePath = std::move(restorePath_);
                localRestoreAttrs = restoreAttrs_;
                resetStateLocked();
            } catch (...) {
                localH = h_;
                localAttached = attached_;
                localDrive = mountedDrive_;
                localVdiskPath = std::move(vdiskPath_);
                localRestorePath = std::move(restorePath_);
                localRestoreAttrs = restoreAttrs_;
                resetStateLocked();
            }
        }
        // Release teardownMtx_ BEFORE flushing/diskpart fallback so Ctrl+C teardownAll() cannot deadlock!
        bool detachedOk = true;
        try {
            if (localDrive != 0) {
                std::wstring volPath = L"\\\\.\\" + std::wstring(1, localDrive) + L":";
                HANDLE hVol = ::CreateFileW(volPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                            OPEN_EXISTING, 0, nullptr);
                if (hVol != INVALID_HANDLE_VALUE) {
                    ::FlushFileBuffers(hVol);
                    ::CloseHandle(hVol);
                }
            }

            detachedOk = localAttached ? detail::detachVirtualDiskWithRetry(localH, 5) : true;
            if (localH != INVALID_HANDLE_VALUE && localH != nullptr) {
                ::CloseHandle(localH);
                localH = INVALID_HANDLE_VALUE;
            }
            if (!detachedOk && !g_inEmergencyCtrlHandler.load(std::memory_order_acquire)) {
                const std::wstring& fallbackPath = !localVdiskPath.empty() ? localVdiskPath : localRestorePath;
                if (!fallbackPath.empty()) {
                    detachedOk = detail::detachVdiskFallbackByPath(fallbackPath);
                }
            }
            if (detachedOk && !localRestorePath.empty() && localRestoreAttrs != 0) {
                ::SetFileAttributesW(localRestorePath.c_str(), localRestoreAttrs);
            }
        } catch (...) {
            detachedOk = false;
        }
        return detachedOk;
    }

    bool isAttached() const noexcept { return attached_; }

    HANDLE get() const noexcept { return h_; }

    HANDLE release() noexcept {
        HANDLE tmp = INVALID_HANDLE_VALUE;
        try {
            std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
            bool wasTracked = !emergencyKey_.empty();
            bool stillTracked = unregisterEmergency();
            tmp = (wasTracked && !stillTracked) ? INVALID_HANDLE_VALUE : h_;
        } catch (...) {
            tmp = h_;
        }
        resetStateLocked();
        return tmp;
    }

    bool valid() const noexcept {
        return h_ != INVALID_HANDLE_VALUE && h_ != nullptr;
    }

    const std::wstring& restorePath() const noexcept { return restorePath_; }
    DWORD restoreAttrs() const noexcept { return restoreAttrs_; }

private:
    void resetStateLocked() noexcept {
        h_ = INVALID_HANDLE_VALUE;
        attached_ = false;
        mountedDrive_ = 0;
        vdiskPath_.clear();
        restorePath_.clear();
        restoreAttrs_ = 0;
    }
    void registerEmergency() noexcept {
        try {
            std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
            std::wstring key = emergencyKey_.empty()
                ? (L"VHDX_" + std::to_wstring(reinterpret_cast<uintptr_t>(h_)))
                : emergencyKey_;
            if (EmergencyRegistry::instance().registerMount(
                    { MountRecord::Type::VHDX, key, h_, restorePath_, restoreAttrs_, mountedDrive_, vdiskPath_ })) {
                emergencyKey_ = std::move(key);
            }
        } catch (...) {}
    }

    bool unregisterEmergency() noexcept {
        try {
            if (!emergencyKey_.empty()) {
                bool removed = EmergencyRegistry::instance().unregister(emergencyKey_);
                emergencyKey_.clear();
                return removed;
            }
        } catch (...) {}
        return false;
    }

    HANDLE       h_;
    bool         attached_;
    wchar_t      mountedDrive_ = 0;
    std::wstring vdiskPath_;
    std::wstring restorePath_;
    DWORD        restoreAttrs_ = 0;
    std::wstring emergencyKey_;
};

// ============================================================================
// OfflineHiveGuard — RAII guard for a registry hive loaded via RegLoadKeyW
// ============================================================================
class OfflineHiveGuard {
public:
    OfflineHiveGuard() noexcept
        : rootKey_(HKEY_LOCAL_MACHINE), loaded_(false) {}

    explicit OfflineHiveGuard(std::wstring subkeyName, bool alreadyRegistered = false)
        : rootKey_(HKEY_LOCAL_MACHINE)
        , subkeyName_(std::move(subkeyName))
        , loaded_(true) {
        if (!alreadyRegistered) {
            EmergencyRegistry::instance().registerMount(
                { MountRecord::Type::HIVE, subkeyName_, INVALID_HANDLE_VALUE, L"", 0, 0, L"" });
        }
    }

    ~OfflineHiveGuard() noexcept {
        try {
            unload();
        } catch (...) {
            try { EmergencyRegistry::writeStderr(L"[OfflineHiveGuard] Exception in destructor\n"); } catch (...) {}
        }
    }

    // Move construction
    OfflineHiveGuard(OfflineHiveGuard&& other) noexcept
        : rootKey_(other.rootKey_)
        , subkeyName_(std::move(other.subkeyName_))
        , loaded_(other.loaded_) {
        other.loaded_ = false;
    }

    // Move assignment
    OfflineHiveGuard& operator=(OfflineHiveGuard&& other) noexcept {
        if (this != &other) {
            try { unload(); } catch (...) {}
            rootKey_     = other.rootKey_;
            subkeyName_  = std::move(other.subkeyName_);
            loaded_      = other.loaded_;
            other.loaded_ = false;
        }
        return *this;
    }

    // Deleted copy
    OfflineHiveGuard(const OfflineHiveGuard&) = delete;
    OfflineHiveGuard& operator=(const OfflineHiveGuard&) = delete;

    void unload() noexcept {
        if (!loaded_) return;
        try {
            std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
            if (!loaded_) return;
            if (!EmergencyRegistry::instance().unregister(subkeyName_)) {
                // EmergencyRegistry::teardownAll() already unloaded this hive
                loaded_ = false;
                return;
            }

            // Flush dirty keys and retry unload if temporarily busy by background threads
            LONG ret = detail::flushAndUnloadHive(rootKey_, subkeyName_, 10);
            if (ret != ERROR_SUCCESS && ret != ERROR_INVALID_PARAMETER && ret != ERROR_FILE_NOT_FOUND) {
                EmergencyRegistry::writeStderr(L"[OfflineHiveGuard] RegUnLoadKeyW failed (" + std::to_wstring(ret) + L") for: " + subkeyName_ + L"\n");
            }
            loaded_ = false;
        } catch (...) {
            loaded_ = false;
        }
    }

private:
    HKEY            rootKey_;
    std::wstring    subkeyName_;
    bool            loaded_;
};

// ============================================================================
// TempMountGuard — RAII guard for a temporary drive-letter volume mount point
// ============================================================================
class TempMountGuard {
public:
    TempMountGuard() noexcept
        : driveLetter_(0), mounted_(false) {}

    explicit TempMountGuard(wchar_t driveLetter)
        : driveLetter_(driveLetter)
        , mounted_(driveLetter != 0) {
        if (mounted_) {
            std::wstring name = std::wstring(1, driveLetter_) + L":";
            EmergencyRegistry::instance().registerMount(
                { MountRecord::Type::DRIVE_LETTER, name, INVALID_HANDLE_VALUE, L"", 0, 0, L"" });
        }
    }

    ~TempMountGuard() noexcept {
        try {
            unmount();
        } catch (...) {
            try { EmergencyRegistry::writeStderr(L"[TempMountGuard] Exception in destructor\n"); } catch (...) {}
        }
    }

    // Move construction
    TempMountGuard(TempMountGuard&& other) noexcept
        : driveLetter_(other.driveLetter_)
        , mounted_(other.mounted_) {
        other.mounted_ = false;
        other.driveLetter_ = 0;
    }

    // Move assignment
    TempMountGuard& operator=(TempMountGuard&& other) noexcept {
        if (this != &other) {
            try { unmount(); } catch (...) {}
            driveLetter_ = other.driveLetter_;
            mounted_     = other.mounted_;
            other.mounted_ = false;
            other.driveLetter_ = 0;
        }
        return *this;
    }

    // Deleted copy
    TempMountGuard(const TempMountGuard&) = delete;
    TempMountGuard& operator=(const TempMountGuard&) = delete;

    void unmount(bool teardownLockHeld = false) noexcept {
        if (mounted_ && driveLetter_ != 0) {
            try {
                std::unique_lock<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex(), std::defer_lock);
                if (!teardownLockHeld) tlk.lock();
                if (!mounted_ || driveLetter_ == 0) return;
                std::wstring name = std::wstring(1, driveLetter_) + L":";
                if (!EmergencyRegistry::instance().unregister(name)) {
                    // EmergencyRegistry::teardownAll() already removed this drive letter
                    mounted_ = false;
                    driveLetter_ = 0;
                    return;
                }
                detail::removeDosDriveMapping(name);
            } catch (...) {}
            mounted_ = false;
            driveLetter_ = 0;
        }
    }

    void release(bool teardownLockHeld = false) noexcept {
        if (mounted_) {
            try {
                std::wstring name = std::wstring(1, driveLetter_) + L":";
                std::unique_lock<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex(), std::defer_lock);
                if (!teardownLockHeld) tlk.lock();
                EmergencyRegistry::instance().unregister(name);
            } catch (...) {}
            mounted_ = false;
            driveLetter_ = 0;
        }
    }

    wchar_t letter() const noexcept { return driveLetter_; }

private:
    wchar_t driveLetter_;
    bool    mounted_;
};

// ============================================================================
// IsoMountGuard — RAII guard for an ISO virtual-disk mount (handle + letter)
// ============================================================================
class IsoMountGuard {
public:
    explicit IsoMountGuard(HANDLE h = INVALID_HANDLE_VALUE) noexcept
        : h_(h) {}

    ~IsoMountGuard() noexcept {
        detach();
    }

    // Move construction
    IsoMountGuard(IsoMountGuard&& other) noexcept
        : h_(other.h_)
        , driveLetter_(other.driveLetter_)
        , attached_(other.attached_)
        , ownsAttachment_(other.ownsAttachment_)
        , customMapped_(other.customMapped_)
        , driveEmergencyTracked_(other.driveEmergencyTracked_)
        , emergencyDiskKey_(std::move(other.emergencyDiskKey_)) {
        other.resetStateLocked();
    }

    // Move assignment
    IsoMountGuard& operator=(IsoMountGuard&& other) noexcept {
        if (this != &other) {
            detach();
            h_                     = other.h_;
            driveLetter_           = other.driveLetter_;
            attached_              = other.attached_;
            ownsAttachment_        = other.ownsAttachment_;
            customMapped_          = other.customMapped_;
            driveEmergencyTracked_ = other.driveEmergencyTracked_;
            emergencyDiskKey_      = std::move(other.emergencyDiskKey_);
            other.resetStateLocked();
        }
        return *this;
    }

    // Deleted copy
    IsoMountGuard(const IsoMountGuard&) = delete;
    IsoMountGuard& operator=(const IsoMountGuard&) = delete;

    /// Set whether this guard owns the virtual-disk attachment (false if already attached before mountIso).
    void setOwnsAttachment(bool owns) noexcept {
        ownsAttachment_ = owns;
        if (!owns && attached_ && !emergencyDiskKey_.empty()) {
            try {
                bool stillTracked = true;
                {
                    std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
                    stillTracked = EmergencyRegistry::instance().unregister(emergencyDiskKey_);
                    emergencyDiskKey_.clear();
                }
                if (!stillTracked) {
                    resetStateLocked();
                }
            } catch (...) {}
        }
    }
    bool ownsAttachment() const noexcept { return ownsAttachment_; }

    void setAttached(bool a) noexcept {
        if (a && (h_ == INVALID_HANDLE_VALUE || h_ == nullptr)) {
            return;
        }
        if (a && ownsAttachment_ && !attached_) {
            try {
                std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
                std::wstring key = emergencyDiskKey_.empty()
                    ? (L"ISO_" + std::to_wstring(reinterpret_cast<uintptr_t>(h_)))
                    : emergencyDiskKey_;
                EmergencyRegistry::instance().registerMount(
                    { MountRecord::Type::VHDX, key, h_, L"", 0, 0, L"" });
                emergencyDiskKey_ = std::move(key);
            } catch (...) {}
            attached_ = true;
        } else if (!a && attached_) {
            if (!emergencyDiskKey_.empty()) {
                try {
                    std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
                    bool stillTracked = EmergencyRegistry::instance().unregister(emergencyDiskKey_);
                    emergencyDiskKey_.clear();
                    if (!stillTracked) {
                        // EmergencyRegistry::teardownAll() already detached and closed this handle
                        resetStateLocked();
                        return;
                    }
                } catch (...) {}
            }
            attached_ = false;
        } else {
            attached_ = a;
        }
    }

    void setDriveLetter(wchar_t dl, bool customMapped = false) noexcept {
        if (dl == driveLetter_ && customMapped == customMapped_) {
            return;
        }
        try {
            std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
            if (driveLetter_ != 0 && customMapped_) {
                unmapCustomDriveLocked();
            }
            driveLetter_ = dl;
            customMapped_ = (dl != 0 && customMapped);
            driveEmergencyTracked_ = false;
            if (customMapped_) {
                std::wstring name = std::wstring(1, dl) + L":";
                driveEmergencyTracked_ = EmergencyRegistry::instance().registerMount(
                    { MountRecord::Type::DRIVE_LETTER, name, INVALID_HANDLE_VALUE, L"", 0, 0, L"" });
            }
        } catch (...) {}
    }

    void detach() noexcept {
        try {
            std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
            bool wasTracked = !emergencyDiskKey_.empty();
            bool stillTracked = true;
            if (wasTracked) {
                stillTracked = EmergencyRegistry::instance().unregister(emergencyDiskKey_);
                emergencyDiskKey_.clear();
            }
            if (wasTracked && !stillTracked) {
                // EmergencyRegistry::teardownAll() already detached and closed this handle
                resetStateLocked();
                return;
            }
            if (driveLetter_ != 0) {
                if (customMapped_) {
                    unmapCustomDriveLocked();
                }
                driveLetter_ = 0;
            }
            if (attached_ && ownsAttachment_) {
                detail::detachVirtualDiskWithRetry(h_, 5);
            }
            if (h_ != INVALID_HANDLE_VALUE && h_ != nullptr) {
                ::CloseHandle(h_);
                h_ = INVALID_HANDLE_VALUE;
            }
        } catch (...) {}
        attached_ = false;
        customMapped_ = false;
        driveEmergencyTracked_ = false;
        ownsAttachment_ = true;
    }

    bool isAttached() const noexcept { return attached_; }
    wchar_t driveLetter() const noexcept { return driveLetter_; }

    HANDLE get() const noexcept { return h_; }

    HANDLE release() noexcept {
        HANDLE tmp = INVALID_HANDLE_VALUE;
        try {
            std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
            bool wasTracked = !emergencyDiskKey_.empty();
            bool stillTracked = true;
            if (wasTracked) {
                stillTracked = EmergencyRegistry::instance().unregister(emergencyDiskKey_);
                emergencyDiskKey_.clear();
            }
            tmp = (wasTracked && !stillTracked) ? INVALID_HANDLE_VALUE : h_;
            if (driveLetter_ != 0 && customMapped_) {
                unmapCustomDriveLocked();
            }
        } catch (...) {
            tmp = h_;
        }
        resetStateLocked();
        return tmp;
    }

    bool valid() const noexcept {
        return h_ != INVALID_HANDLE_VALUE && h_ != nullptr;
    }

private:
    void resetStateLocked() noexcept {
        h_ = INVALID_HANDLE_VALUE;
        driveLetter_ = 0;
        attached_ = false;
        ownsAttachment_ = true;
        customMapped_ = false;
        driveEmergencyTracked_ = false;
    }

    void unmapCustomDriveLocked() noexcept {
        std::wstring name = std::wstring(1, driveLetter_) + L":";
        if (EmergencyRegistry::instance().unregister(name) || !driveEmergencyTracked_) {
            detail::removeDosDriveMapping(name);
        }
    }

    HANDLE       h_ = INVALID_HANDLE_VALUE;
    wchar_t      driveLetter_ = 0;
    bool         attached_ = false;
    bool         ownsAttachment_ = true;
    bool         customMapped_ = false;
    bool         driveEmergencyTracked_ = false;
    std::wstring emergencyDiskKey_;
};

} // namespace core
