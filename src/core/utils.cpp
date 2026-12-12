// ============================================================================
// utils.cpp — Common utility functions implementation
// Part of vhdbootmgr / core
// ============================================================================

#include "core/utils.hpp"
#include "core/guards.hpp"
#include "core/logger.hpp"
#include "core/sysinfo.hpp"

#include <windows.h>
#include <winioctl.h>
#include <virtdisk.h>
#include <cstddef>
#include <filesystem>
#include <sstream>
#include <fstream>
#include <iomanip>
#include <algorithm>
#include <cwctype>
#include <cerrno>
#include <cwchar>
#include <atomic>

namespace core {

std::wstring formatBytes(uint64_t bytes, int precision) {
    if (bytes < 1024) {
        return std::to_wstring(bytes) + L" B";
    }
    double b = static_cast<double>(bytes);
    const wchar_t* units[] = { L"B", L"KB", L"MB", L"GB", L"TB" };
    int idx = 0;
    while (b >= 1024.0 && idx < 4) {
        b /= 1024.0;
        idx++;
    }
    std::wstringstream ss;
    ss << std::fixed << std::setprecision(precision) << b << L" " << units[idx];
    return ss.str();
}

std::wstring formatWin32ErrorSummary(unsigned long err) {
    switch (err) {
    case ERROR_FILE_NOT_FOUND:
        return L"The file could not be found.";
    case ERROR_PATH_NOT_FOUND:
        return L"The folder path could not be found.";
    case ERROR_ACCESS_DENIED:
        return L"Access was denied. Make sure you are running as Administrator and the file is not protected.";
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return L"The file is currently open, mounted, or in use by another program.";
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
        return L"A file with that name already exists.";
    case ERROR_HANDLE_DISK_FULL:
    case ERROR_DISK_FULL:
        return L"The destination drive does not have enough free space.";
    case ERROR_INVALID_PARAMETER:
        return L"Invalid setting or option unsupported by this version of Windows.";
    case ERROR_ELEVATION_REQUIRED:
        return L"Administrator permissions are required for this operation.";
    case 0xC03A000Eu: // ERROR_VHD_DIFFERENCING_CHAIN_CYCLE_DETECTED
        return L"Circular link detected: a sandbox disk cannot link to itself or one of its own copies.";
    case 0xC03A0014u: // ERROR_VHD_INVALID_FILE_SIZE
        return L"Virtual disk size is invalid or not aligned to a supported size.";
    case 0xC03A001Au: // ERROR_VHD_PARENT_VHD_ACCESS_DENIED
        return L"The base image is inaccessible or locked by another process.";
    default:
        break;
    }

    wchar_t* msgBuf = nullptr;
    DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        err,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&msgBuf),
        0,
        nullptr);
    if (len > 0 && msgBuf != nullptr) {
        std::wstring msg(msgBuf, len);
        LocalFree(msgBuf);
        msg = trim(msg);
        while (!msg.empty() && (msg.back() == L'.' || msg.back() == L'\r' || msg.back() == L'\n')) {
            msg.pop_back();
        }
        if (!msg.empty()) {
            return msg + L" (Error code " + std::to_wstring(err) + L").";
        }
    }
    if (msgBuf != nullptr) {
        LocalFree(msgBuf);
    }
    return L"Windows reported error code " + std::to_wstring(err) + L".";
}

std::wstring trim(const std::wstring& s) {
    size_t first = s.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return L"";
    size_t last = s.find_last_not_of(L" \t\r\n");
    return s.substr(first, (last - first + 1));
}

std::wstring toLower(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& c : out) {
        c = static_cast<wchar_t>(towlower(static_cast<wint_t>(c)));
    }
    return out;
}

bool equalsIgnoreCase(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

bool startsWithIgnoreCase(const std::wstring& str, const std::wstring& prefix) {
    return str.size() >= prefix.size() &&
           _wcsnicmp(str.c_str(), prefix.c_str(), prefix.size()) == 0;
}

bool hasExtensionIgnoreCase(const std::wstring& path, const std::wstring& ext) {
    return path.size() >= ext.size() &&
           _wcsicmp(path.c_str() + path.size() - ext.size(), ext.c_str()) == 0;
}

bool isAsciiDriveLetter(wchar_t ch) {
    return ch < 128 && iswalpha(static_cast<wint_t>(ch));
}

std::wstring stripQuotesAndTrim(const std::wstring& s) {
    std::wstring res = trim(s);
    if (res.size() >= 2 && res.front() == L'"' && res.back() == L'"') {
        res = trim(res.substr(1, res.size() - 2));
    }
    return res;
}

std::wstring normalizeDriveRootInput(const std::wstring& path) {
    if (path.size() == 2 && iswalpha(static_cast<wint_t>(path[0])) && path[1] == L':') {
        return path + L"\\";
    }
    return path;
}

std::wstring ensureTrailingBackslash(const std::wstring& path) {
    std::wstring p = path;
    if (p.size() == 2 && iswalpha(static_cast<wint_t>(p[0])) && p[1] == L':') {
        p += L'\\';
    } else if (!p.empty() && p.back() != L'\\' && p.back() != L'/') {
        p += L'\\';
    }
    return p;
}

std::wstring stripTrailingSlashes(const std::wstring& path) {
    std::wstring p = path;
    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) {
        p.pop_back();
    }
    return p;
}

std::wstring normalizePathLower(const std::wstring& path) {
    if (path.empty()) return L"";
    std::error_code ec;
    std::filesystem::path absP = std::filesystem::absolute(path, ec);
    return toLower((ec ? std::filesystem::path(path) : absP).lexically_normal().wstring());
}

std::wstring canonicalizeExistingPathLower(const std::wstring& path) {
    if (path.empty()) return L"";
    HandleGuard itemGuard(CreateFileW(path.c_str(), 0,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (itemGuard.valid()) {
        DWORD needed = GetFinalPathNameByHandleW(itemGuard.get(), nullptr, 0, VOLUME_NAME_DOS);
        if (needed > 0) {
            std::vector<wchar_t> buf(needed + 2, L'\0');
            DWORD len = GetFinalPathNameByHandleW(itemGuard.get(), buf.data(), needed + 1, VOLUME_NAME_DOS);
            if (len > 0 && len < buf.size()) {
                std::wstring canon(buf.data(), len);
                if (canon.size() >= 6 && canon.rfind(L"\\\\?\\", 0) == 0 &&
                    isAsciiDriveLetter(canon[4]) && canon[5] == L':') {
                    canon.erase(0, 4);
                }
                return normalizePathLower(canon);
            }
        }
    }
    return normalizePathLower(path);
}

std::wstring queryDosDeviceDynamic(const std::wstring& deviceName, DWORD* outLastError) {
    if (outLastError) *outLastError = ERROR_SUCCESS;
    if (deviceName.empty()) {
        if (outLastError) *outLastError = ERROR_INVALID_PARAMETER;
        return L"";
    }
    DWORD cap = MAX_PATH;
    for (int attempt = 0; attempt < 6; ++attempt) {
        std::vector<wchar_t> buf(cap, L'\0');
        DWORD len = QueryDosDeviceW(deviceName.c_str(), buf.data(), cap);
        if (len > 0) {
            return std::wstring(buf.data());
        }
        DWORD err = GetLastError();
        if (err != ERROR_INSUFFICIENT_BUFFER) {
            if (outLastError) *outLastError = err;
            return L"";
        }
        cap *= 2U;
    }
    if (outLastError) *outLastError = ERROR_INSUFFICIENT_BUFFER;
    return L"";
}

bool isDirectoryWritableAndHasSpace(const std::wstring& rawDir, uint64_t minFreeBytes) {
    if (rawDir.empty()) return false;
    std::wstring dir = ensureTrailingBackslash(rawDir);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(dir), ec);
    DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return false;
    }

    if (minFreeBytes > 0) {
        ULARGE_INTEGER avail = {}, total = {}, freeB = {};
        if (GetDiskFreeSpaceExW(dir.c_str(), &avail, &total, &freeB) && avail.QuadPart < minFreeBytes) {
            return false;
        }
    }

    static std::atomic<uint64_t> s_probeSeq{ 0 };
    std::wstring probeFile = dir + L".vhdbootmgr_tmp_probe_" +
                             std::to_wstring(GetCurrentProcessId()) + L"_" +
                             std::to_wstring(++s_probeSeq) + L".tmp";
    HANDLE hProbe = CreateFileW(probeFile.c_str(),
                                GENERIC_WRITE | DELETE,
                                0,
                                nullptr,
                                CREATE_ALWAYS,
                                FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                                nullptr);
    if (hProbe == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(hProbe);
    return true;
}

std::wstring getExecutableDirectory() {
    std::vector<wchar_t> buf(MAX_PATH, L'\0');
    for (int attempt = 0; attempt < 6; ++attempt) {
        DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) return L"";
        if (len < buf.size() - 1) {
            std::wstring exePath(buf.data(), len);
            if (startsWithIgnoreCase(exePath, L"\\\\?\\") && exePath.size() >= 6 &&
                isAsciiDriveLetter(exePath[4]) && exePath[5] == L':') {
                exePath.erase(0, 4);
            }
            auto lastSlash = exePath.find_last_of(L'\\');
            if (lastSlash == std::wstring::npos) {
                return exePath;
            }
            if (lastSlash == 2 && exePath.size() >= 3 &&
                isAsciiDriveLetter(exePath[0]) && exePath[1] == L':') {
                return exePath.substr(0, 3);
            }
            return exePath.substr(0, lastSlash);
        }
        buf.resize(buf.size() * 2, L'\0');
    }
    return L"";
}

static void trackProcessTempStagingDir(const std::wstring& dir) {
    if (dir.empty()) return;
    struct ProcessTempStagingCleaner {
        std::mutex mu;
        std::vector<std::wstring> dirs;
        void add(const std::wstring& p) {
            std::wstring clean = stripTrailingSlashes(p);
            if (clean.empty()) return;
            std::lock_guard<std::mutex> lk(mu);
            for (const auto& existing : dirs) {
                if (equalsIgnoreCase(existing, clean)) return;
            }
            dirs.push_back(clean);
            try {
                std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
                EmergencyRegistry::instance().registerMount(
                    { MountRecord::Type::TEMP_DIR, clean, INVALID_HANDLE_VALUE, L"", 0, 0, L"" });
            } catch (...) {}
        }
        ~ProcessTempStagingCleaner() noexcept {
            std::lock_guard<std::mutex> lk(mu);
            for (const auto& clean : dirs) {
                try {
                    std::lock_guard<std::mutex> tlk(EmergencyRegistry::instance().teardownMutex());
                    EmergencyRegistry::instance().unregister(clean);
                } catch (...) {}
                std::error_code de;
                std::filesystem::remove_all(clean, de);
            }
        }
    };
    static auto* s_cleaner = new ProcessTempStagingCleaner();
    static struct AtExitCleanup {
        ProcessTempStagingCleaner* ptr;
        ~AtExitCleanup() noexcept { delete ptr; }
    } s_atExit{ s_cleaner };
    s_cleaner->add(dir);
}

std::wstring getTempDirectory() {
    std::vector<std::wstring> candidates;
    DWORD needed = GetTempPathW(0, nullptr);
    if (needed > 0) {
        std::vector<wchar_t> buf(static_cast<size_t>(needed) + 1, L'\0');
        DWORD len = GetTempPathW(needed + 1, buf.data());
        if (len > 0 && len <= needed) {
            candidates.push_back(ensureTrailingBackslash(std::wstring(buf.data(), len)));
        }
    }
    candidates.push_back(getWindowsDriveRoot() + L"Windows\\Temp\\");
    std::wstring exeDir = getExecutableDirectory();
    if (!exeDir.empty()) {
        candidates.push_back(ensureTrailingBackslash(exeDir));
    }

    constexpr uint64_t kPreferredRamdiskHeadroom = 2ULL * 1024 * 1024;
    constexpr uint64_t kMinimalScriptHeadroom = 64ULL * 1024;
    for (const auto& cand : candidates) {
        uint64_t req = isWinPeRamdiskPath(cand) ? kPreferredRamdiskHeadroom : kMinimalScriptHeadroom;
        if (isDirectoryWritableAndHasSpace(cand, req)) {
            return cand;
        }
    }
    if (isWinPeEnvironment()) {
        std::wstring offRam = selectSafeStagingDirectory(
            L"$vhdbootmgr_tmp_" + std::to_wstring(GetCurrentProcessId()) + L"$",
            kPreferredRamdiskHeadroom, 0, {}, {}, false);
        if (!offRam.empty()) {
            trackProcessTempStagingDir(offRam);
            return ensureTrailingBackslash(offRam);
        }
    }
    for (const auto& cand : candidates) {
        if (isDirectoryWritableAndHasSpace(cand, 0)) {
            return cand;
        }
    }
    return candidates.empty() ? L".\\" : candidates.front();
}

std::vector<uint32_t> getVolumePhysicalDiskNumbers(wchar_t driveLetter) {
    std::vector<uint32_t> out;
    if (!isAsciiDriveLetter(driveLetter)) return out;
    wchar_t up = static_cast<wchar_t>(towupper(static_cast<wint_t>(driveLetter)));
    std::wstring dev = L"\\\\.\\" + std::wstring(1, up) + L":";
    HANDLE hVol = CreateFileW(dev.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (hVol == INVALID_HANDLE_VALUE) return out;
    HandleGuard vg(hVol);

    std::vector<BYTE> extBuf(4096, 0);
    DWORD bytesRet = 0;
    BOOL extOk = FALSE;
    for (int attempt = 0; attempt < 4; ++attempt) {
        extOk = DeviceIoControl(hVol, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                                extBuf.data(), static_cast<DWORD>(extBuf.size()), &bytesRet, nullptr);
        if (extOk || GetLastError() != ERROR_INSUFFICIENT_BUFFER) break;
        extBuf.resize(extBuf.size() * 2, 0);
    }
    constexpr DWORD kMinHdr = static_cast<DWORD>(offsetof(VOLUME_DISK_EXTENTS, Extents));
    if (extOk && bytesRet >= kMinHdr) {
        const auto* vde = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(extBuf.data());
        size_t avail = (bytesRet - kMinHdr) / sizeof(DISK_EXTENT);
        DWORD safeCount = static_cast<DWORD>((std::min)(static_cast<size_t>(vde->NumberOfDiskExtents), avail));
        for (DWORD i = 0; i < safeCount; ++i) {
            uint32_t dn = vde->Extents[i].DiskNumber;
            if (std::find(out.begin(), out.end(), dn) == out.end()) {
                out.push_back(dn);
            }
        }
    }
    return out;
}

std::wstring selectSafeStagingDirectory(const std::wstring& folderName,
                                        uint64_t minFreeBytes,
                                        wchar_t preferredDrive,
                                        const std::vector<uint32_t>& excludedDiskNumbers,
                                        const std::vector<wchar_t>& excludedDriveLetters,
                                        bool allowRamdiskFallback) {
    if (folderName.empty()) return L"";
    const bool inWinPE = isWinPeEnvironment();
    const std::wstring winRoot = getWindowsDriveRoot();
    ErrorModeGuard errGuard;

    auto isExcludedDrive = [&](wchar_t up) -> bool {
        for (wchar_t ex : excludedDriveLetters) {
            if (ex != 0 && static_cast<wchar_t>(towupper(static_cast<wint_t>(ex))) == up) {
                return true;
            }
        }
        if (!excludedDiskNumbers.empty()) {
            for (uint32_t dn : getVolumePhysicalDiskNumbers(up)) {
                if (std::find(excludedDiskNumbers.begin(), excludedDiskNumbers.end(), dn) != excludedDiskNumbers.end()) {
                    return true;
                }
            }
        }
        return false;
    };

    auto tryDrive = [&](wchar_t dl) -> std::wstring {
        if (!isAsciiDriveLetter(dl)) return L"";
        wchar_t up = static_cast<wchar_t>(towupper(static_cast<wint_t>(dl)));
        wchar_t root[4] = { up, L':', L'\\', 0 };
        if (isExcludedDrive(up)) return L"";
        if (inWinPE && (equalsIgnoreCase(root, winRoot) || isWinPeRamdiskPath(root))) return L"";
        UINT dt = GetDriveTypeW(root);
        if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE) return L"";
        if (isBitLockerProtected(root)) return L"";
        if (isDriveHibernatedVolume(root)) return L"";
        if (inspectAttachedVhdVolume(up).isVirtualDisk) return L"";
        if (!isDirectoryWritableAndHasSpace(root, minFreeBytes)) return L"";
        std::wstring cand = std::wstring(root) + folderName;
        if (isDirectoryWritableAndHasSpace(cand, minFreeBytes)) {
            return cand;
        }
        return L"";
    };

    if (preferredDrive != 0) {
        std::wstring res = tryDrive(preferredDrive);
        if (!res.empty()) return res;
    }
    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        std::wstring res = tryDrive(static_cast<wchar_t>(L'A' + i));
        if (!res.empty()) return res;
    }

    if (allowRamdiskFallback) {
        std::wstring tempCand = ensureTrailingBackslash(getTempDirectory()) + folderName;
        if (isDirectoryWritableAndHasSpace(tempCand, 0)) {
            return tempCand;
        }
    }
    return L"";
}

std::wstring getOffRamdiskTempDirectory(uint64_t minFreeBytes) {
    if (!isWinPeEnvironment()) {
        return getTempDirectory();
    }
    std::wstring exeDir = getExecutableDirectory();
    if (!exeDir.empty() && !isWinPeRamdiskPath(exeDir) && isDirectoryWritableAndHasSpace(exeDir, minFreeBytes)) {
        bool exeIsVirtOrHiber = false;
        if (exeDir.size() >= 2 && isAsciiDriveLetter(exeDir[0]) && exeDir[1] == L':') {
            if (isDriveHibernatedVolume(exeDir) || inspectAttachedVhdVolume(exeDir[0]).isVirtualDisk) {
                exeIsVirtOrHiber = true;
            }
        }
        if (!exeIsVirtOrHiber) {
            std::wstring sub = ensureTrailingBackslash(exeDir) + L"$vhdbootmgr_tmp_" +
                               std::to_wstring(GetCurrentProcessId()) + L"$";
            if (isDirectoryWritableAndHasSpace(sub, minFreeBytes)) {
                trackProcessTempStagingDir(sub);
                return sub;
            }
        }
    }
    std::wstring staged = selectSafeStagingDirectory(
        L"$vhdbootmgr_tmp_" + std::to_wstring(GetCurrentProcessId()) + L"$",
        minFreeBytes, 0, {}, {}, false);
    if (!staged.empty()) {
        trackProcessTempStagingDir(staged);
    }
    return staged;
}

std::vector<std::wstring> getVolumeMountPaths(const std::wstring& volumeName) {
    std::vector<std::wstring> out;
    if (volumeName.empty()) return out;
    std::wstring vol = ensureTrailingBackslash(volumeName);
    DWORD bufChars = MAX_PATH * 2;
    std::vector<wchar_t> buf(bufChars, L'\0');
    for (int attempt = 0; attempt < 6; ++attempt) {
        DWORD pathLen = 0;
        if (GetVolumePathNamesForVolumeNameW(vol.c_str(), buf.data(), bufChars, &pathLen)) {
            for (const wchar_t* p = buf.data(); *p != L'\0'; p += wcslen(p) + 1) {
                out.emplace_back(p);
            }
            return out;
        }
        if (GetLastError() != ERROR_MORE_DATA || pathLen == 0) {
            break;
        }
        bufChars = pathLen + 4;
        buf.assign(bufChars, L'\0');
    }
    return out;
}

std::wstring findVolumeGuidByDosTarget(const std::wstring& deviceTarget) {
    if (deviceTarget.empty()) return L"";
    wchar_t volName[MAX_PATH] = {};
    HANDLE hFind = FindFirstVolumeW(volName, ARRAYSIZE(volName));
    if (hFind == INVALID_HANDLE_VALUE) {
        return L"";
    }
    std::wstring matchedVol;
    do {
        std::wstring volDev = stripTrailingSlashes(volName);
        if (volDev.size() > 4) {
            std::wstring target = queryDosDeviceDynamic(volDev.substr(4));
            if (!target.empty() && _wcsicmp(target.c_str(), deviceTarget.c_str()) == 0) {
                matchedVol = volName;
                break;
            }
        }
    } while (FindNextVolumeW(hFind, volName, ARRAYSIZE(volName)));
    FindVolumeClose(hFind);
    return matchedVol;
}

bool isWinPeEnvironment() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\MiniNT",
                      0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        RegCloseKey(hKey);
        return true;
    }

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control",
                      0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        bool detected = false;
        const wchar_t* peMarkers[] = { L"PEBootType", L"PEFirmwareType", L"PEBootRamdiskSourceDrive" };
        for (const wchar_t* marker : peMarkers) {
            if (RegQueryValueExW(hKey, marker, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
                detected = true;
                break;
            }
        }
        if (!detected) {
            wchar_t startOpts[512] = {};
            DWORD cb = sizeof(startOpts) - sizeof(wchar_t);
            DWORD type = 0;
            if (RegQueryValueExW(hKey, L"SystemStartOptions", nullptr, &type,
                                 reinterpret_cast<BYTE*>(startOpts), &cb) == ERROR_SUCCESS &&
                (type == REG_SZ || type == REG_EXPAND_SZ)) {
                std::wstring opts = toLower(startOpts);
                size_t pos = 0;
                while ((pos = opts.find(L"minint", pos)) != std::wstring::npos) {
                    bool leftOk = (pos == 0 || opts[pos - 1] == L' ' || opts[pos - 1] == L'\t' ||
                                   opts[pos - 1] == L'/' || opts[pos - 1] == L'-');
                    size_t endPos = pos + 6;
                    bool rightOk = (endPos >= opts.size() || opts[endPos] == L' ' || opts[endPos] == L'\t' ||
                                    opts[endPos] == L'/' || opts[endPos] == L'-');
                    if (leftOk && rightOk) {
                        detected = true;
                        break;
                    }
                    pos = endPos;
                }
            }
        }
        RegCloseKey(hKey);
        if (detected) return true;
    }

    return GetDriveTypeW(getWindowsDriveRoot().c_str()) == DRIVE_RAMDISK;
}

static std::wstring extractDriveRootFromPath(const std::wstring& rawPath) {
    std::wstring p = stripQuotesAndTrim(rawPath);
    if (p.empty()) return L"";
    if (startsWithIgnoreCase(p, L"\\\\?\\UNC\\") ||
        (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\' &&
         !startsWithIgnoreCase(p, L"\\\\?\\") && !startsWithIgnoreCase(p, L"\\\\.\\"))) {
        return L"";
    }
    if (startsWithIgnoreCase(p, L"\\\\?\\Volume{")) {
        auto braceEnd = p.find(L'}');
        if (braceEnd != std::wstring::npos) {
            std::wstring volName = p.substr(0, braceEnd + 1) + L"\\";
            for (const auto& mp : getVolumeMountPaths(volName)) {
                if (mp.size() == 3 && isAsciiDriveLetter(mp[0]) && mp[1] == L':' && mp[2] == L'\\') {
                    wchar_t r[4] = { static_cast<wchar_t>(towupper(static_cast<wint_t>(mp[0]))), L':', L'\\', 0 };
                    return r;
                }
            }
            return volName;
        }
    }
    if ((startsWithIgnoreCase(p, L"\\\\?\\") || startsWithIgnoreCase(p, L"\\\\.\\")) &&
        p.size() >= 6 && isAsciiDriveLetter(p[4]) && p[5] == L':') {
        p.erase(0, 4);
    } else if (p.size() < 2 || p[1] != L':' || !isAsciiDriveLetter(p[0])) {
        if (p.size() < 2 || p[0] != L'\\' || p[1] != L'\\') {
            std::vector<wchar_t> fullBuf(MAX_PATH, L'\0');
            DWORD len = GetFullPathNameW(p.c_str(), static_cast<DWORD>(fullBuf.size()), fullBuf.data(), nullptr);
            if (len >= fullBuf.size()) {
                fullBuf.assign(static_cast<size_t>(len) + 2, L'\0');
                len = GetFullPathNameW(p.c_str(), static_cast<DWORD>(fullBuf.size()), fullBuf.data(), nullptr);
            }
            if (len > 0 && len < fullBuf.size()) {
                p.assign(fullBuf.data(), len);
            }
        }
    }
    if (p.size() >= 2 && isAsciiDriveLetter(p[0]) && p[1] == L':') {
        wchar_t r[4] = { static_cast<wchar_t>(towupper(static_cast<wint_t>(p[0]))), L':', L'\\', 0 };
        return r;
    }
    return L"";
}

bool isWinPeRamdiskPath(const std::wstring& path) {
    if (!isWinPeEnvironment()) return false;
    std::wstring cleanPath = stripQuotesAndTrim(path);
    if (cleanPath.empty()) return false;
    std::wstring driveRoot = extractDriveRootFromPath(cleanPath);
    if (driveRoot.empty()) return false;

    const std::wstring winRoot = getWindowsDriveRoot();
    const bool winIsRamdisk = (GetDriveTypeW(winRoot.c_str()) == DRIVE_RAMDISK);

    // Resolve actual mounted volume when path traverses an NTFS folder mount point (e.g. X:\mnt\usb\)
    if (startsWithIgnoreCase(driveRoot, L"\\\\?\\Volume{")) {
        if (!winIsRamdisk) return false;
        wchar_t winVol[128] = {};
        if (GetVolumeNameForVolumeMountPointW(winRoot.c_str(), winVol, ARRAYSIZE(winVol))) {
            return equalsIgnoreCase(ensureTrailingBackslash(winVol), driveRoot);
        }
        return false;
    }

    std::wstring probe = cleanPath;
    std::error_code ec;
    while (!probe.empty() && !std::filesystem::exists(probe, ec)) {
        auto parent = std::filesystem::path(probe).parent_path().wstring();
        if (parent.empty() || parent == probe) break;
        probe = parent;
    }
    if (!probe.empty() && std::filesystem::exists(probe, ec)) {
        wchar_t volMount[MAX_PATH] = {};
        if (GetVolumePathNameW(probe.c_str(), volMount, ARRAYSIZE(volMount)) && volMount[0] != L'\0') {
            std::wstring actualRoot = ensureTrailingBackslash(volMount);
            if (GetDriveTypeW(actualRoot.c_str()) == DRIVE_RAMDISK) return true;
            if (winIsRamdisk) {
                wchar_t winVol[128] = {};
                wchar_t actVol[128] = {};
                if (GetVolumeNameForVolumeMountPointW(winRoot.c_str(), winVol, ARRAYSIZE(winVol)) &&
                    GetVolumeNameForVolumeMountPointW(actualRoot.c_str(), actVol, ARRAYSIZE(actVol))) {
                    return equalsIgnoreCase(winVol, actVol);
                }
            }
            return false;
        }
    }

    if (GetDriveTypeW(driveRoot.c_str()) == DRIVE_RAMDISK) return true;
    return winIsRamdisk && equalsIgnoreCase(driveRoot, winRoot);
}

std::wstring normalizeArchToken(const std::wstring& raw) {
    std::wstring low = toLower(trim(raw));
    if (low == L"x64" || low == L"amd64" || low == L"x86_64") return L"amd64";
    if (low == L"arm64" || low == L"aarch64") return L"arm64";
    if (low == L"x86" || low == L"i386" || low == L"i686") return L"x86";
    return low;
}

static bool readPeMachineType(const std::wstring& rawPath, WORD& outMachine) {
    outMachine = 0;
    std::wstring clean = stripQuotesAndTrim(rawPath);
    if (clean.empty()) return false;
    HANDLE hFile = CreateFileW(clean.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    HandleGuard fg(hFile);

    IMAGE_DOS_HEADER dosHdr = {};
    DWORD br = 0;
    if (!ReadFile(hFile, &dosHdr, sizeof(dosHdr), &br, nullptr) || br < sizeof(dosHdr)) {
        return false;
    }
    if (dosHdr.e_magic != IMAGE_DOS_SIGNATURE || dosHdr.e_lfanew < 0) {
        return false;
    }
    LARGE_INTEGER liPos = {};
    liPos.QuadPart = dosHdr.e_lfanew;
    if (!SetFilePointerEx(hFile, liPos, nullptr, FILE_BEGIN)) {
        return false;
    }
    DWORD peSig = 0;
    IMAGE_FILE_HEADER fileHdr = {};
    if (!ReadFile(hFile, &peSig, sizeof(peSig), &br, nullptr) || br < sizeof(peSig) ||
        peSig != IMAGE_NT_SIGNATURE) {
        return false;
    }
    if (!ReadFile(hFile, &fileHdr, sizeof(fileHdr), &br, nullptr) || br < sizeof(fileHdr)) {
        return false;
    }
    outMachine = fileHdr.Machine;
    return true;
}

std::wstring getPeExecutableArch(const std::wstring& rawPath) {
    WORD machine = 0;
    if (!readPeMachineType(rawPath, machine)) return L"";
    switch (machine) {
    case IMAGE_FILE_MACHINE_AMD64: return L"amd64";
    case IMAGE_FILE_MACHINE_ARM64: return L"arm64";
    case IMAGE_FILE_MACHINE_I386:  return L"x86";
    default:                       return L"";
    }
}

bool isPeExecutableCompatibleWithHost(const std::wstring& rawPath) {
    WORD machine = 0;
    if (!readPeMachineType(rawPath, machine)) {
        return false;
    }

    const std::wstring hostArch = getHostArchitecture();
    if (hostArch == L"x86") {
        return machine == IMAGE_FILE_MACHINE_I386;
    }
    if (hostArch == L"amd64") {
        if (machine == IMAGE_FILE_MACHINE_AMD64) return true;
        if (machine == IMAGE_FILE_MACHINE_I386) {
            std::error_code ec;
            std::wstring wowNtdll = getWindowsDriveRoot() + L"Windows\\SysWOW64\\ntdll.dll";
            return std::filesystem::is_regular_file(wowNtdll, ec) && !ec;
        }
        return false;
    }
    if (hostArch == L"arm64") {
        if (machine == IMAGE_FILE_MACHINE_ARM64) return true;
        if (machine == IMAGE_FILE_MACHINE_AMD64) {
            std::error_code ec;
            return std::filesystem::is_regular_file(getWindowsDriveRoot() + L"Windows\\System32\\xtajit64.dll", ec) && !ec;
        }
        if (machine == IMAGE_FILE_MACHINE_I386) {
            std::error_code ec;
            return std::filesystem::is_regular_file(getWindowsDriveRoot() + L"Windows\\SysWOW64\\ntdll.dll", ec) && !ec;
        }
        return false;
    }
    return true;
}

std::wstring probeSystemToolPath(const wchar_t* exeName,
                                 const std::vector<std::wstring>& extraDirs) {
    if (!exeName || exeName[0] == L'\0') return L"";
    std::error_code ec;
    wchar_t sysDir[MAX_PATH] = {};
    UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::wstring full = std::wstring(sysDir) + L"\\" + exeName;
        if (std::filesystem::is_regular_file(full, ec) && !ec) {
            return L"\"" + full + L"\"";
        }
    }
    for (const auto& dir : extraDirs) {
        if (dir.empty()) continue;
        std::wstring full = ensureTrailingBackslash(dir) + exeName;
        if (std::filesystem::is_regular_file(full, ec) && !ec) {
            return L"\"" + full + L"\"";
        }
    }
    return L"";
}

std::wstring resolveSystemToolPath(const wchar_t* exeName) {
    std::wstring found = probeSystemToolPath(exeName);
    return found.empty() ? std::wstring(exeName ? exeName : L"") : found;
}

std::wstring sanitizeCliArgText(const std::wstring& text, const std::wstring& fallback) {
    std::wstring clean;
    clean.reserve(text.size());
    for (wchar_t c : text) {
        if (c == L'"' || c < 0x20) continue;
        clean.push_back(c);
    }
    // Avoid trailing backslash (or space + backslash) escaping closing quote in CommandLineToArgvW
    while (!clean.empty()) {
        clean = trim(clean);
        if (!clean.empty() && clean.back() == L'\\') {
            clean.pop_back();
            continue;
        }
        break;
    }
    return clean.empty() ? fallback : clean;
}

bool parseBoundedUint64(const std::wstring& raw, uint64_t minVal, uint64_t maxVal, uint64_t& outVal) {
    std::wstring s = trim(raw);
    if (s.empty()) return false;
    for (wchar_t ch : s) {
        if (ch < L'0' || ch > L'9') return false;
    }
    errno = 0;
    wchar_t* endPtr = nullptr;
    unsigned long long parsed = std::wcstoull(s.c_str(), &endPtr, 10);
    if (errno == ERANGE || endPtr != s.c_str() + s.size()) return false;
    if (parsed < minVal || parsed > maxVal) return false;
    outVal = static_cast<uint64_t>(parsed);
    return true;
}

std::wstring findDefaultVhdFolder(const std::wstring& fallback) {
    ErrorModeGuard errGuard;
    const bool inWinPE = isWinPeEnvironment();
    const std::wstring winRoot = getWindowsDriveRoot();
    auto isEligibleDrive = [&](const wchar_t* root) -> bool {
        UINT dt = GetDriveTypeW(root);
        if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE) return false;
        if (inWinPE && (equalsIgnoreCase(root, winRoot) || isWinPeRamdiskPath(root))) return false;
        return true;
    };

    auto queryDriveTotalBytes = [](const wchar_t* root) -> uint64_t {
        ULARGE_INTEGER avail = {}, total = {}, freeB = {};
        if (GetDiskFreeSpaceExW(root, &avail, &total, &freeB)) {
            return total.QuadPart;
        }
        return 0;
    };

    constexpr uint64_t kLargeVolumeMinBytes = 2ULL * 1024 * 1024 * 1024;
    constexpr uint64_t kSmallVolumeMinBytes = 256ULL * 1024 * 1024;

    struct DriveCand {
        std::wstring root;
        uint64_t totalBytes = 0;
        bool isNtfs = false;
        bool isBitLocker = false;
        bool hasVhdDir = false;
    };

    std::vector<DriveCand> cands;
    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        wchar_t root[4] = { static_cast<wchar_t>(L'A' + i), L':', L'\\', 0 };
        if (!isEligibleDrive(root)) continue;

        DriveCand c;
        c.root = root;
        c.isBitLocker = isBitLockerProtected(root);
        c.isNtfs = !c.isBitLocker && isVolumeNTFS(root);
        c.totalBytes = c.isBitLocker ? 0 : queryDriveTotalBytes(root);
        std::wstring vPath = std::wstring(root) + L"vhd";
        DWORD vAttrs = GetFileAttributesW(vPath.c_str());
        c.hasVhdDir = (vAttrs != INVALID_FILE_ATTRIBUTES && (vAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
        cands.push_back(std::move(c));
    }

    // 1. Existing \vhd directory on a large (>= 2 GB) unlocked NTFS drive
    for (const auto& c : cands) {
        if (c.hasVhdDir && c.isNtfs && c.totalBytes >= kLargeVolumeMinBytes) {
            return c.root + L"vhd";
        }
    }

    // 2. Caller fallback if it sits on a valid, large (>= 2 GB) unlocked NTFS drive
    if (!fallback.empty()) {
        std::wstring fbRoot = extractDriveRootFromPath(fallback);
        DWORD fbAttrs = GetFileAttributesW(fallback.c_str());
        bool fbPathValid = (fbAttrs == INVALID_FILE_ATTRIBUTES || (fbAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
        if (!fbRoot.empty() && isEligibleDrive(fbRoot.c_str()) && fbPathValid &&
            !isBitLockerProtected(fbRoot) && isVolumeNTFS(fbRoot) &&
            queryDriveTotalBytes(fbRoot.c_str()) >= kLargeVolumeMinBytes) {
            return fallback;
        }
    }

    // 3. Existing \vhd directory on a smaller unlocked NTFS drive (>= 256 MB)
    for (const auto& c : cands) {
        if (c.hasVhdDir && c.isNtfs && c.totalBytes >= kSmallVolumeMinBytes) {
            return c.root + L"vhd";
        }
    }

    // 4. Largest unlocked NTFS drive (avoids picking 100-500 MB System Reserved / WinRE volumes)
    const DriveCand* bestNtfs = nullptr;
    for (const auto& c : cands) {
        if (!c.isNtfs) continue;
        if (!bestNtfs || c.totalBytes > bestNtfs->totalBytes) {
            bestNtfs = &c;
        }
    }
    if (bestNtfs) {
        return bestNtfs->root + L"vhd";
    }

    // 5. Fallback non-RAMDisk root if no NTFS drive is visible yet
    if (!fallback.empty() && (!inWinPE || !isWinPeRamdiskPath(fallback))) {
        return fallback;
    }
    return inWinPE ? L"C:\\vhd" : (winRoot + L"vhd");
}

std::wstring extractVhdRelativePath(const std::wstring& rawPath,
                                    wchar_t* outDetectedDrive,
                                    bool cleanControlsAndTrailingSlash) {
    if (outDetectedDrive) *outDetectedDrive = 0;
    // Strip all quotes (and control chars when requested) up front before locator/drive parsing
    std::wstring cleanRel = trim(rawPath);
    cleanRel.erase(std::remove(cleanRel.begin(), cleanRel.end(), L'"'), cleanRel.end());
    if (cleanControlsAndTrailingSlash) {
        cleanRel.erase(std::remove_if(cleanRel.begin(), cleanRel.end(),
                                      [](wchar_t ch) { return ch < 0x20; }),
                       cleanRel.end());
    }
    cleanRel = trim(cleanRel);
    std::replace(cleanRel.begin(), cleanRel.end(), L'/', L'\\');

    if (startsWithIgnoreCase(cleanRel, L"vhd=")) {
        cleanRel = trim(cleanRel.substr(4));
    }

    // Reject UNC paths (\\server\share\... or \\?\UNC\...) because native VHD boot requires local volumes
    if (startsWithIgnoreCase(cleanRel, L"\\\\?\\UNC\\")) {
        return L"";
    }
    wchar_t detectedDrive = 0;
    if (startsWithIgnoreCase(cleanRel, L"\\\\?\\Volume{")) {
        size_t volEnd = cleanRel.find(L'}', 10);
        if (volEnd != std::wstring::npos) {
            std::wstring volRoot = cleanRel.substr(0, volEnd + 1) + L"\\";
            for (const auto& mp : getVolumeMountPaths(volRoot)) {
                if (mp.size() == 3 && isAsciiDriveLetter(mp[0]) && mp[1] == L':' && mp[2] == L'\\') {
                    detectedDrive = static_cast<wchar_t>(towupper(static_cast<wint_t>(mp[0])));
                    break;
                }
            }
            cleanRel.erase(0, volEnd + 1);
        }
    } else if (cleanRel.size() >= 6 &&
        (cleanRel.rfind(L"\\\\?\\", 0) == 0 || cleanRel.rfind(L"\\\\.\\", 0) == 0) &&
        isAsciiDriveLetter(cleanRel[4]) && cleanRel[5] == L':') {
        cleanRel.erase(0, 4);
    } else if (cleanRel.size() >= 2 && cleanRel[0] == L'\\' && cleanRel[1] == L'\\') {
        return L"";
    }

    if (startsWithIgnoreCase(cleanRel, L"[locate]")) {
        cleanRel = trim(cleanRel.substr(8));
    } else if (cleanRel.size() >= 4 && cleanRel[0] == L'[' &&
               isAsciiDriveLetter(cleanRel[1]) && cleanRel[2] == L':' && cleanRel[3] == L']') {
        detectedDrive = static_cast<wchar_t>(towupper(static_cast<wint_t>(cleanRel[1])));
        cleanRel = trim(cleanRel.substr(4));
    } else if (!cleanRel.empty() && cleanRel[0] == L'[') {
        auto closeBracket = cleanRel.find(L']');
        if (closeBracket != std::wstring::npos) {
            cleanRel = trim(cleanRel.substr(closeBracket + 1));
        }
    }

    while (!cleanRel.empty() && cleanRel[0] == L'\\') cleanRel.erase(0, 1);
    cleanRel = trim(cleanRel);
    if (cleanRel.size() >= 2 && isAsciiDriveLetter(cleanRel[0]) && cleanRel[1] == L':') {
        detectedDrive = static_cast<wchar_t>(towupper(static_cast<wint_t>(cleanRel[0])));
        cleanRel = cleanRel.substr(2);
    }
    while (!cleanRel.empty() && cleanRel[0] == L'\\') cleanRel.erase(0, 1);

    // Collapse repeated consecutive internal backslashes (e.g. "///vhd///os.vhdx" -> "vhd\\os.vhdx")
    std::wstring collapsed;
    collapsed.reserve(cleanRel.size());
    for (wchar_t ch : cleanRel) {
        if (ch == L'\\' && !collapsed.empty() && collapsed.back() == L'\\') continue;
        collapsed.push_back(ch);
    }
    cleanRel.swap(collapsed);

    cleanRel = trim(cleanRel);
    while (!cleanRel.empty() && cleanRel.back() == L'\\') cleanRel.pop_back();
    if (cleanRel.empty()) {
        return L"";
    }

    // Validate every path component: disallow ".", "..", invalid FAT/NTFS filename chars, control chars, or trailing '.' / ' '
    size_t pos = 0;
    while (pos <= cleanRel.size()) {
        size_t next = cleanRel.find(L'\\', pos);
        if (next == std::wstring::npos) next = cleanRel.size();
        std::wstring seg = cleanRel.substr(pos, next - pos);
        if (seg.empty() || seg == L"." || seg == L".." ||
            seg.back() == L' ' || seg.back() == L'.') {
            return L"";
        }
        for (wchar_t ch : seg) {
            if (ch < 0x20 || ch == L'<' || ch == L'>' || ch == L':' ||
                ch == L'"' || ch == L'/' || ch == L'|' || ch == L'?' || ch == L'*') {
                return L"";
            }
        }
        if (next == cleanRel.size()) break;
        pos = next + 1;
    }

    if (outDetectedDrive) *outDetectedDrive = detectedDrive;
    return cleanRel;
}

bool isAnsiCodepageRepresentable(const std::wstring& text,
                                  unsigned int* outCodepage,
                                  std::string* outEncoded) {
    if (outEncoded) outEncoded->clear();

    // Query real OS legacy ANSI codepage (unaffected by process activeCodePage=UTF-8) for diskpart /s
    UINT dpCodePage = CP_ACP;
    DWORD sysAcp = 0;
    if (GetLocaleInfoW(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                       reinterpret_cast<LPWSTR>(&sysAcp), sizeof(sysAcp) / sizeof(wchar_t)) > 0 && sysAcp > 0) {
        dpCodePage = sysAcp;
    }
    if (outCodepage) *outCodepage = dpCodePage;
    if (text.empty()) return true;

    BOOL usedDefaultChar = FALSE;
    bool useLossyCheck = (dpCodePage != CP_UTF8);
    DWORD convFlags = useLossyCheck ? WC_NO_BEST_FIT_CHARS : 0;
    int needed = WideCharToMultiByte(dpCodePage, convFlags, text.data(),
                                     static_cast<int>(text.size()), nullptr, 0,
                                     nullptr, useLossyCheck ? &usedDefaultChar : nullptr);
    bool verifyRoundTrip = false;
    if (needed <= 0 && useLossyCheck) {
        DWORD lastErr = GetLastError();
        if (lastErr == ERROR_INVALID_FLAGS || lastErr == ERROR_INVALID_PARAMETER) {
            // Some MBCS codepages (e.g. 54936 GB18030, 5022x, 65000) reject WC_NO_BEST_FIT_CHARS or lpUsedDefaultChar
            usedDefaultChar = FALSE;
            convFlags = 0;
            needed = WideCharToMultiByte(dpCodePage, convFlags, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0,
                                         nullptr, nullptr);
            verifyRoundTrip = true;
        }
    }
    if (needed <= 0) {
        return false;
    }
    std::string encoded(static_cast<size_t>(needed), '\0');
    int convWritten = WideCharToMultiByte(dpCodePage, convFlags, text.data(),
                                          static_cast<int>(text.size()), &encoded[0], needed,
                                          nullptr, nullptr);
    if (convWritten <= 0) {
        return false;
    }
    if (verifyRoundTrip) {
        int rtChars = MultiByteToWideChar(dpCodePage, 0, encoded.data(), static_cast<int>(encoded.size()), nullptr, 0);
        if (rtChars <= 0) return false;
        std::wstring roundTrip(static_cast<size_t>(rtChars), L'\0');
        MultiByteToWideChar(dpCodePage, 0, encoded.data(), static_cast<int>(encoded.size()), &roundTrip[0], rtChars);
        if (roundTrip != text) return false;
    }
    if (usedDefaultChar) return false;
    if (outEncoded) *outEncoded = std::move(encoded);
    return true;
}

bool isHibernatedHiberfilHeader(const void* buf, size_t len) {
    if (!buf || len < 4) return false;
    const char* hdr = static_cast<const char*>(buf);
    return (_strnicmp(hdr, "HIBR", 4) == 0 ||
            _strnicmp(hdr, "RSTR", 4) == 0);
}

bool isDriveHibernatedVolume(const std::wstring& rootOrPath) {
    std::wstring root = extractDriveRootFromPath(rootOrPath);
    if (root.empty()) return false;
    std::wstring hiberPath = ensureTrailingBackslash(root) + L"hiberfil.sys";
    ErrorModeGuard errGuard;
    HANDLE hFile = CreateFileW(hiberPath.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        return (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION);
    }
    HandleGuard hg(hFile);
    char hdr[4] = {};
    DWORD br = 0;
    if (!ReadFile(hFile, hdr, 4, &br, nullptr) || br < 4) {
        return false;
    }
    return isHibernatedHiberfilHeader(hdr, static_cast<size_t>(br));
}

ProcessResult runDiskpartScript(const std::wstring& scriptContent,
                                const std::wstring& scriptNamePrefix,
                                int timeoutMs) {
    std::wstring tempDir = getTempDirectory();
    {
        std::error_code dirEc;
        std::filesystem::create_directories(tempDir, dirEc);
    }

    static std::atomic<uint64_t> s_scriptSeq{ 0 };
    DWORD pid = GetCurrentProcessId();
    uint64_t seq = ++s_scriptSeq;
    std::wstring scriptPath = tempDir + scriptNamePrefix + L"_" +
                              std::to_wstring(pid) + L"_" + std::to_wstring(seq) + L".txt";

    // RAII guard for temporary script file cleanup
    struct TempFileGuard {
        std::wstring path;
        ~TempFileGuard() {
            if (!path.empty()) {
                DeleteFileW(path.c_str());
            }
        }
    } guard{ scriptPath };

    auto makeFail = [](const std::wstring& msg) -> ProcessResult {
        ProcessResult res;
        res.exitCode = -1;
        res.stderrStr = msg;
        return res;
    };

    std::ofstream script(std::filesystem::path(scriptPath), std::ios::binary);
    if (!script.is_open()) {
        LOG_ERR(L"Failed to create diskpart script file: " + scriptPath);
        return makeFail(L"Failed to create diskpart script file: " + scriptPath);
    }

    if (!scriptContent.empty()) {
        unsigned int dpCodePage = CP_ACP;
        std::string encoded;
        if (!isAnsiCodepageRepresentable(scriptContent, &dpCodePage, &encoded)) {
            script.close();
            LOG_ERR(L"Diskpart script contains characters unrepresentable in system ANSI codepage (" +
                    std::to_wstring(dpCodePage) + L"); aborting before diskpart execution.");
            return makeFail(L"Path or volume label contains characters unsupported by system ANSI codepage (" +
                            std::to_wstring(dpCodePage) + L") for diskpart scripts.");
        }
        script.write(encoded.data(), static_cast<std::streamsize>(encoded.size()));
    }
    script.flush();
    bool writeOk = !script.fail();
    script.close();
    writeOk = writeOk && !script.fail();
    if (!writeOk) {
        LOG_ERR(L"Failed writing diskpart script file cleanly: " + scriptPath);
        return makeFail(L"Failed writing diskpart script file: " + scriptPath);
    }

    std::wstring cmd = resolveSystemToolPath(L"diskpart.exe") + L" /s \"" + scriptPath + L"\"";
    return runProcess(cmd, L"", nullptr, timeoutMs);
}

AttachedVhdVolumeInfo inspectAttachedVhdVolume(wchar_t driveLetter) {
    AttachedVhdVolumeInfo info;
    if (!isAsciiDriveLetter(driveLetter)) {
        return info;
    }

    ErrorModeGuard errMode;
    const wchar_t upDrive = static_cast<wchar_t>(towupper(static_cast<wint_t>(driveLetter)));
    std::wstring volDev = L"\\\\.\\" + std::wstring(1, upDrive) + L":";
    HANDLE hVol = CreateFileW(volDev.c_str(), 0,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (hVol == INVALID_HANDLE_VALUE) {
        return info;
    }
    HandleGuard volGuard(hVol);

    std::vector<BYTE> sdiBuf(sizeof(STORAGE_DEPENDENCY_INFO), 0);
    auto* pSdi = reinterpret_cast<STORAGE_DEPENDENCY_INFO*>(sdiBuf.data());
    pSdi->Version = STORAGE_DEPENDENCY_INFO_VERSION_2;
    ULONG sz = static_cast<ULONG>(sdiBuf.size());
    DWORD ret = GetStorageDependencyInformation(volGuard.get(), GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES, sz, pSdi, &sz);
    if (ret == ERROR_INSUFFICIENT_BUFFER && sz > sizeof(STORAGE_DEPENDENCY_INFO)) {
        sdiBuf.assign(sz, 0);
        pSdi = reinterpret_cast<STORAGE_DEPENDENCY_INFO*>(sdiBuf.data());
        pSdi->Version = STORAGE_DEPENDENCY_INFO_VERSION_2;
        ret = GetStorageDependencyInformation(volGuard.get(), GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES, sz, pSdi, &sz);
    }
    volGuard.reset();

    if (ret != ERROR_SUCCESS || sdiBuf.size() < sizeof(STORAGE_DEPENDENCY_INFO) || pSdi->NumberEntries == 0) {
        return info;
    }

    const size_t availEntries = 1 + (sdiBuf.size() - sizeof(STORAGE_DEPENDENCY_INFO)) / sizeof(STORAGE_DEPENDENCY_INFO_TYPE_2);
    const ULONG safeEntries = static_cast<ULONG>((std::min)(static_cast<size_t>(pSdi->NumberEntries), availEntries));
    if (safeEntries == 0) {
        return info;
    }

    // Ignore mounted optical ISOs
    const auto& firstEnt = pSdi->Version2Entries[0];
    if (firstEnt.VirtualStorageType.DeviceId == VIRTUAL_STORAGE_TYPE_DEVICE_ISO) {
        return info;
    }

    info.isVirtualDisk = true;
    bool determinedFixed = false;

    for (ULONG idx = 0; idx < safeEntries; ++idx) {
        const auto& ent = pSdi->Version2Entries[idx];
        if (!ent.HostVolumeName || ent.HostVolumeName[0] == L'\0') continue;

        std::wstring rawHost = trim(ent.HostVolumeName);
        if (startsWithIgnoreCase(rawHost, L"\\Device\\")) {
            std::wstring mappedGuid = findVolumeGuidByDosTarget(rawHost);
            if (!mappedGuid.empty()) {
                rawHost = mappedGuid;
            } else {
                rawHost = L"\\\\?\\GLOBALROOT" + rawHost;
            }
        }
        if (info.hostDriveLetter == 0) {
            if (rawHost.size() >= 2 && isAsciiDriveLetter(rawHost[0]) && rawHost[1] == L':') {
                wchar_t cand = static_cast<wchar_t>(towupper(static_cast<wint_t>(rawHost[0])));
                if (cand != upDrive) info.hostDriveLetter = cand;
            } else {
                for (const auto& mp : getVolumeMountPaths(rawHost)) {
                    if (!mp.empty() && isAsciiDriveLetter(mp[0]) && mp.size() >= 2 && mp[1] == L':') {
                        wchar_t cand = static_cast<wchar_t>(towupper(static_cast<wint_t>(mp[0])));
                        if (cand != upDrive) {
                            info.hostDriveLetter = cand;
                            break;
                        }
                    }
                }
            }
        }

        if (idx == 0 && ent.DependentVolumeRelativePath && ent.DependentVolumeRelativePath[0] != L'\0') {
            std::wstring rel = trim(ent.DependentVolumeRelativePath);
            while (!rel.empty() && rel.front() == L'\\') rel.erase(0, 1);
            std::wstring backingPath = ensureTrailingBackslash(rawHost) + rel;

            VIRTUAL_STORAGE_TYPE vst = ent.VirtualStorageType;
            OPEN_VIRTUAL_DISK_PARAMETERS openParams = {};
            openParams.Version = OPEN_VIRTUAL_DISK_VERSION_2;
            openParams.Version2.GetInfoOnly = TRUE;
            openParams.Version2.ReadOnly = TRUE;
            HANDLE hVhd = INVALID_HANDLE_VALUE;
            DWORD openRet = OpenVirtualDisk(&vst, backingPath.c_str(), VIRTUAL_DISK_ACCESS_NONE,
                                            OPEN_VIRTUAL_DISK_FLAG_NO_PARENTS, &openParams, &hVhd);
            if (openRet != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
                hVhd = INVALID_HANDLE_VALUE;
                OPEN_VIRTUAL_DISK_PARAMETERS v1Params = {};
                v1Params.Version = OPEN_VIRTUAL_DISK_VERSION_1;
                v1Params.Version1.RWDepth = 1;
                openRet = OpenVirtualDisk(&vst, backingPath.c_str(), VIRTUAL_DISK_ACCESS_GET_INFO,
                                          OPEN_VIRTUAL_DISK_FLAG_NO_PARENTS, &v1Params, &hVhd);
            }
            if (openRet == ERROR_SUCCESS && hVhd != INVALID_HANDLE_VALUE) {
                HandleGuard vhdGuard(hVhd);
                bool isDyn = false;
                GET_VIRTUAL_DISK_INFO subInfo = {};
                subInfo.Version = GET_VIRTUAL_DISK_INFO_PROVIDER_SUBTYPE;
                ULONG subSz = sizeof(subInfo);
                if (GetVirtualDiskInformation(vhdGuard.get(), &subSz, &subInfo, nullptr) == ERROR_SUCCESS) {
                    // VirtDisk ProviderSubtype: 2 = Fixed, 3 = Dynamic, 4 = Differencing
                    if (subInfo.ProviderSubtype != 2) {
                        isDyn = true;
                    } else {
                        determinedFixed = true;
                    }
                }
                GET_VIRTUAL_DISK_INFO sizeInfo = {};
                sizeInfo.Version = GET_VIRTUAL_DISK_INFO_SIZE;
                ULONG sizeSz = sizeof(sizeInfo);
                if (GetVirtualDiskInformation(vhdGuard.get(), &sizeSz, &sizeInfo, nullptr) == ERROR_SUCCESS) {
                    if (sizeInfo.Size.PhysicalSize < sizeInfo.Size.VirtualSize) {
                        isDyn = true;
                        determinedFixed = false;
                    }
                }
                if (isDyn) {
                    info.isDynamicOrDiff = true;
                }
            }
        }
    }

    if (!determinedFixed) {
        info.isDynamicOrDiff = true;
    }
    return info;
}

namespace detail {

bool detachVdiskFallbackByPath(const std::wstring& vdiskPath) noexcept {
    if (vdiskPath.empty()) return false;
    try {
        std::wstring cleanPath = sanitizeCliArgText(vdiskPath);
        if (cleanPath.empty()) return false;
        LOG_WARN(L"VirtualDiskGuard: DetachVirtualDisk failed; attempting diskpart detach fallback for " + cleanPath);
        std::wstring script = L"select vdisk file=\"" + cleanPath + L"\"\ndetach vdisk noerr\n";
        ProcessResult res = runDiskpartScript(script, L"vhdbootmgr_dp_detach", 15000);
        return res.exitCode == 0;
    } catch (...) {
        return false;
    }
}

} // namespace detail

std::wstring extractProcessDetail(const ProcessResult& r) {
    return trim(!r.stderrStr.empty() ? r.stderrStr : r.stdoutStr);
}

bool forceDeleteFile(const std::wstring& path) {
    if (path.empty()) return true;
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND);
    }
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    return DeleteFileW(path.c_str()) != FALSE;
}

void cleanupHiveTransactionLogs(const std::wstring& hiveFile) {
    if (hiveFile.empty()) return;
    for (const wchar_t* ext : { L".LOG", L".LOG1", L".LOG2" }) {
        forceDeleteFile(hiveFile + ext);
    }
}

} // namespace core
