#include "os/reg_off.hpp"
#include "core/guards.hpp"
#include "core/logger.hpp"
#include "core/sysinfo.hpp"
#include "core/utils.hpp"

#include <windows.h>
#include <filesystem>
#include <algorithm>
#include <cwctype>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <vector>

namespace regoff {

static std::recursive_mutex& getHiveOpMutex() {
    static std::recursive_mutex mtx;
    return mtx;
}

static const std::wstring& getTempSysKey() {
    static const std::wstring key = L"VHDBOOTMGR_TMP_SYS_" + std::to_wstring(GetCurrentProcessId());
    return key;
}

static const std::wstring& getTempSftKey() {
    static const std::wstring key = L"VHDBOOTMGR_TMP_SFT_" + std::to_wstring(GetCurrentProcessId());
    return key;
}

struct TempDirCleanup {
    std::wstring* dir = nullptr;
    ~TempDirCleanup() {
        if (dir && !dir->empty()) {
            try {
                std::lock_guard<std::mutex> tlk(core::EmergencyRegistry::instance().teardownMutex());
                std::filesystem::path p(*dir);
                std::error_code ecClean;
                std::filesystem::remove_all(p, ecClean);
                std::filesystem::path parentP = p.parent_path();
                if (!parentP.empty() && core::equalsIgnoreCase(parentP.filename().wstring(), L"$vhdbootmgr_snapshot$")) {
                    std::filesystem::remove(parentP, ecClean); // Succeeds only when empty
                }
                core::EmergencyRegistry::instance().unregister(*dir);
            } catch (...) {}
        }
    }
};

struct OfflineHivePaths {
    std::wstring winDir;
    std::wstring configDir;
    std::wstring sysHive;
    std::wstring sftHive;
    std::wstring unattendPath;
};

static OfflineHivePaths buildOfflineHivePaths(wchar_t driveLetter) {
    wchar_t upperDrive = static_cast<wchar_t>(towupper(static_cast<wint_t>(driveLetter)));
    OfflineHivePaths p;
    p.winDir = std::wstring(1, upperDrive) + L":\\Windows";
    p.configDir = p.winDir + L"\\System32\\config";
    p.sysHive = p.configDir + L"\\SYSTEM";
    p.sftHive = p.configDir + L"\\SOFTWARE";
    p.unattendPath = p.winDir + L"\\Panther\\unattend.xml";
    return p;
}

using core::forceDeleteFile;

static bool readRegDword(HKEY hRoot, const std::wstring& subkey, const wchar_t* valName, DWORD& outVal) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(hRoot, subkey.c_str(), 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD val = 0;
    DWORD size = sizeof(val);
    DWORD type = 0;
    LSTATUS st = RegQueryValueExW(hKey, valName, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &size);
    RegCloseKey(hKey);
    if (st == ERROR_SUCCESS && type == REG_DWORD) {
        outVal = val;
        return true;
    }
    return false;
}

static bool readRegSz(HKEY hRoot, const std::wstring& subkey, const wchar_t* valName, std::wstring& outVal) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(hRoot, subkey.c_str(), 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t buf[512] = {};
    DWORD size = sizeof(buf) - sizeof(wchar_t);
    DWORD type = 0;
    LSTATUS st = RegQueryValueExW(hKey, valName, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &size);
    RegCloseKey(hKey);
    if (st == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) {
        outVal = buf;
        return true;
    }
    return false;
}

static bool writeRegDword(HKEY hRoot, const std::wstring& subkey, const wchar_t* valName, DWORD val) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(hRoot, subkey.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    LSTATUS st = RegSetValueExW(hKey, valName, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
    RegCloseKey(hKey);
    return st == ERROR_SUCCESS;
}

static bool writeRegSz(HKEY hRoot, const std::wstring& subkey, const wchar_t* valName, const std::wstring& val) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(hRoot, subkey.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    LSTATUS st = RegSetValueExW(hKey, valName, 0, REG_SZ,
                                reinterpret_cast<const BYTE*>(val.c_str()),
                                static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(hKey);
    return st == ERROR_SUCCESS;
}

std::wstring normalizeOfflineSubkey(const std::wstring& subkey,
                                    bool useSoftwareHive,
                                    const std::wstring& activeControlSet) {
    std::wstring s = core::trim(subkey);
    std::replace(s.begin(), s.end(), L'/', L'\\');

    // Collapse repeated backslashes and strip leading/trailing backslashes
    std::wstring collapsed;
    collapsed.reserve(s.size());
    for (wchar_t ch : s) {
        if (ch == L'\\' && !collapsed.empty() && collapsed.back() == L'\\') continue;
        collapsed.push_back(ch);
    }
    while (!collapsed.empty() && collapsed.front() == L'\\') collapsed.erase(0, 1);
    while (!collapsed.empty() && collapsed.back() == L'\\') collapsed.pop_back();

    auto stripPrefixCI = [](std::wstring& target, const wchar_t* prefix) -> bool {
        size_t plen = wcslen(prefix);
        if (target.size() == plen && _wcsicmp(target.c_str(), prefix) == 0) {
            target.clear();
            return true;
        }
        if (target.size() > plen && _wcsnicmp(target.c_str(), prefix, plen) == 0 && target[plen] == L'\\') {
            target.erase(0, plen + 1);
            return true;
        }
        return false;
    };

    stripPrefixCI(collapsed, L"HKEY_LOCAL_MACHINE");
    stripPrefixCI(collapsed, L"HKLM");
    if (useSoftwareHive) {
        stripPrefixCI(collapsed, L"SOFTWARE");
    } else {
        stripPrefixCI(collapsed, L"SYSTEM");
        if (stripPrefixCI(collapsed, L"CurrentControlSet")) {
            std::wstring cs = activeControlSet.empty() ? L"ControlSet001" : activeControlSet;
            collapsed = collapsed.empty() ? cs : (cs + L"\\" + collapsed);
        }
    }
    return collapsed;
}

// Helper to enumerate existing ControlSet subkeys in an offline SYSTEM hive
static std::vector<std::wstring> enumRawControlSets(const std::wstring& rootSysKey) {
    std::vector<std::wstring> discovered;
    HKEY hRoot = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, rootSysKey.c_str(), 0, KEY_ENUMERATE_SUB_KEYS, &hRoot) == ERROR_SUCCESS) {
        DWORD index = 0;
        wchar_t subkeyName[256] = {};
        DWORD nameLen = ARRAYSIZE(subkeyName);
        while (RegEnumKeyExW(hRoot, index++, subkeyName, &nameLen, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
            if (wcslen(subkeyName) == 13 &&
                _wcsnicmp(subkeyName, L"ControlSet", 10) == 0 &&
                iswdigit(subkeyName[10]) && iswdigit(subkeyName[11]) && iswdigit(subkeyName[12])) {
                discovered.push_back(subkeyName);
            }
            nameLen = ARRAYSIZE(subkeyName);
        }
        RegCloseKey(hRoot);
    }
    std::sort(discovered.begin(), discovered.end(), [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    return discovered;
}

// Helper to determine the active ControlSet (Select\Current -> Select\Default -> existing ControlSetNNN)
static std::wstring getActiveControlSetName(const std::wstring& rootSysKey) {
    auto existing = enumRawControlSets(rootSysKey);
    auto existsInHive = [&](const std::wstring& name) -> bool {
        return existing.empty() || std::any_of(existing.begin(), existing.end(), [&](const std::wstring& k) {
            return _wcsicmp(k.c_str(), name.c_str()) == 0;
        });
    };

    for (const wchar_t* selVal : { L"Current", L"Default" }) {
        DWORD num = 0;
        if (readRegDword(HKEY_LOCAL_MACHINE, rootSysKey + L"\\Select", selVal, num) &&
            num > 0 && num < 1000) {
            wchar_t buf[32] = {};
            swprintf_s(buf, L"ControlSet%03lu", static_cast<unsigned long>(num));
            if (existsInHive(buf)) {
                return buf;
            }
        }
    }
    if (!existing.empty()) {
        return existing.front();
    }
    return L"ControlSet001";
}

// Helper to retrieve all existing ControlSet subkeys dynamically (with active ControlSet first, without fabricating missing keys)
static std::vector<std::wstring> getAvailableControlSets(const std::wstring& rootSysKey) {
    std::vector<std::wstring> discovered = enumRawControlSets(rootSysKey);
    if (discovered.empty()) {
        return { getActiveControlSetName(rootSysKey) };
    }
    std::wstring active = getActiveControlSetName(rootSysKey);
    std::vector<std::wstring> ordered;
    for (const auto& k : discovered) {
        if (_wcsicmp(k.c_str(), active.c_str()) == 0) {
            ordered.push_back(k);
            break;
        }
    }
    for (const auto& k : discovered) {
        if (_wcsicmp(k.c_str(), active.c_str()) != 0) {
            ordered.push_back(k);
        }
    }
    return ordered;
}

// Helper to inspect BootDriverFlags inside real Windows SYSTEM\HardwareConfig
static bool readHardwareConfigBootFlags(const std::wstring& rootSysKey, DWORD& outVal) {
    std::wstring hwPath = rootSysKey + L"\\HardwareConfig";
    HKEY hHw = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, hwPath.c_str(), 0, KEY_READ, &hHw) != ERROR_SUCCESS) {
        return false;
    }

    bool found = false;
    DWORD val = 0;
    DWORD size = sizeof(val);
    DWORD type = 0;

    // 1. Prefer the active profile referenced by LastConfig
    wchar_t lastCfg[256] = {};
    DWORD lastCfgSize = sizeof(lastCfg) - sizeof(wchar_t);
    if (RegQueryValueExW(hHw, L"LastConfig", nullptr, &type, reinterpret_cast<LPBYTE>(lastCfg), &lastCfgSize) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && lastCfg[0] != 0) {
        HKEY hLast = nullptr;
        if (RegOpenKeyExW(hHw, lastCfg, 0, KEY_READ, &hLast) == ERROR_SUCCESS) {
            size = sizeof(val);
            if (RegQueryValueExW(hLast, L"BootDriverFlags", nullptr, &type, reinterpret_cast<LPBYTE>(&val), &size) == ERROR_SUCCESS &&
                type == REG_DWORD) {
                outVal = val;
                found = true;
            }
            RegCloseKey(hLast);
        }
    }

    // 2. Fallback: enumerate subkeys under SYSTEM\HardwareConfig
    if (!found) {
        DWORD index = 0;
        wchar_t subkeyName[256] = {};
        DWORD nameLen = ARRAYSIZE(subkeyName);
        while (RegEnumKeyExW(hHw, index++, subkeyName, &nameLen, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
            HKEY hSub = nullptr;
            if (RegOpenKeyExW(hHw, subkeyName, 0, KEY_READ, &hSub) == ERROR_SUCCESS) {
                size = sizeof(val);
                if (RegQueryValueExW(hSub, L"BootDriverFlags", nullptr, &type, reinterpret_cast<LPBYTE>(&val), &size) == ERROR_SUCCESS &&
                    type == REG_DWORD) {
                    outVal = val;
                    found = true;
                }
                RegCloseKey(hSub);
            }
            if (found) break;
            nameLen = ARRAYSIZE(subkeyName);
        }
    }

    // 3. Fallback: root BootDriverFlags value directly under SYSTEM\HardwareConfig
    if (!found) {
        size = sizeof(val);
        if (RegQueryValueExW(hHw, L"BootDriverFlags", nullptr, &type, reinterpret_cast<LPBYTE>(&val), &size) == ERROR_SUCCESS &&
            type == REG_DWORD) {
            outVal = val;
            found = true;
        }
    }

    RegCloseKey(hHw);
    return found;
}

// Helper to write BootDriverFlags into real Windows SYSTEM\HardwareConfig (root + all profile subkeys)
static bool writeHardwareConfigBootFlags(const std::wstring& rootSysKey, DWORD flags) {
    std::wstring hwPath = rootSysKey + L"\\HardwareConfig";
    HKEY hHw = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, hwPath.c_str(), 0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &hHw, nullptr) != ERROR_SUCCESS) {
        return false;
    }

    bool anyWritten = (RegSetValueExW(hHw, L"BootDriverFlags", 0, REG_DWORD,
                                      reinterpret_cast<const BYTE*>(&flags), sizeof(flags)) == ERROR_SUCCESS);

    DWORD index = 0;
    wchar_t subkeyName[256] = {};
    DWORD nameLen = ARRAYSIZE(subkeyName);
    DWORD subkeyCount = 0;
    while (RegEnumKeyExW(hHw, index++, subkeyName, &nameLen, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
        HKEY hSub = nullptr;
        if (RegOpenKeyExW(hHw, subkeyName, 0, KEY_SET_VALUE, &hSub) == ERROR_SUCCESS) {
            if (RegSetValueExW(hSub, L"BootDriverFlags", 0, REG_DWORD,
                               reinterpret_cast<const BYTE*>(&flags), sizeof(flags)) == ERROR_SUCCESS) {
                anyWritten = true;
            }
            RegCloseKey(hSub);
            subkeyCount++;
        }
        nameLen = ARRAYSIZE(subkeyName);
    }

    if (subkeyCount == 0) {
        HKEY hDef = nullptr;
        const wchar_t* defGuid = L"{00000000-0000-0000-0000-000000000000}";
        if (RegCreateKeyExW(hHw, defGuid, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hDef, nullptr) == ERROR_SUCCESS) {
            if (RegSetValueExW(hDef, L"BootDriverFlags", 0, REG_DWORD,
                               reinterpret_cast<const BYTE*>(&flags), sizeof(flags)) == ERROR_SUCCESS) {
                anyWritten = true;
            }
            RegCloseKey(hDef);
        }
    }

    RegCloseKey(hHw);
    return anyWritten;
}

bool isVolumeHibernatedOrSuspended(wchar_t driveLetter, std::wstring* outReason) {
    if (outReason) outReason->clear();
    if (!core::isAsciiDriveLetter(driveLetter)) return false;

    wchar_t upDrive = static_cast<wchar_t>(towupper(static_cast<wint_t>(driveLetter)));
    std::wstring hiberPath = std::wstring(1, upDrive) + L":\\hiberfil.sys";
    DWORD attrs = GetFileAttributesW(hiberPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }

    core::acquirePrivileges();
    HANDLE hFile = CreateFileW(hiberPath.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) {
            if (outReason) {
                *outReason = L"Volume " + std::wstring(1, upDrive) +
                             L": holds an active locked hiberfil.sys (Hibernation / Fast Startup).";
            }
            return true;
        }
        return false;
    }

    LARGE_INTEGER fsz = {};
    char hdr[4] = {};
    DWORD br = 0;
    BOOL sizeOk = GetFileSizeEx(hFile, &fsz);
    BOOL readOk = ReadFile(hFile, hdr, 4, &br, nullptr);
    CloseHandle(hFile);

    if (!sizeOk || fsz.QuadPart <= 0) {
        return false;
    }
    if (readOk && br == 4 && core::isHibernatedHiberfilHeader(hdr, static_cast<size_t>(br))) {
        if (outReason) {
            *outReason = L"Volume " + std::wstring(1, upDrive) +
                         L": contains an active Windows Hibernation / Fast Startup memory image (hiberfil.sys signature=" +
                         std::wstring(hdr, hdr + 4) + L"). Modifying offline files or hives risks NTFS corruption on resume.";
        }
        return true;
    }
    return false;
}

std::wstring sanitizeComputerName(const std::wstring& rawName) {
    std::wstring clean;
    for (wchar_t ch : rawName) {
        if (iswalnum(static_cast<wint_t>(ch)) || ch == L'-') {
            clean += static_cast<wchar_t>(towupper(static_cast<wint_t>(ch)));
        } else if (ch == L' ' || ch == L'_') {
            clean += L'-';
        }
    }
    while (!clean.empty() && clean.front() == L'-') clean.erase(0, 1);
    while (!clean.empty() && clean.back() == L'-') clean.pop_back();
    if (clean.size() > 15) {
        clean = clean.substr(0, 15);
    }
    while (!clean.empty() && clean.back() == L'-') clean.pop_back();
    if (clean.empty()) {
        clean = L"WIN-VHD";
    }
    return clean;
}

OfflineRegistryPatcher& OfflineRegistryPatcher::instance() {
    static OfflineRegistryPatcher patcher;
    return patcher;
}

static uint64_t computeHiveFamilySizeBytes(const std::wstring& hivePath) {
    std::error_code ec;
    uint64_t total = 0;
    uint64_t sz = std::filesystem::file_size(hivePath, ec);
    if (!ec) total += sz;
    for (const wchar_t* ext : { L".LOG", L".LOG1", L".LOG2" }) {
        uint64_t lsz = std::filesystem::file_size(hivePath + ext, ec);
        if (!ec) total += lsz;
    }
    return total;
}

static bool hasEnoughFreeSpaceForDir(const std::wstring& dirPath, uint64_t requiredBytes) {
    std::wstring clean = core::stripQuotesAndTrim(dirPath);
    if (clean.size() >= 2 && core::isAsciiDriveLetter(clean[0]) && clean[1] == L':') {
        std::wstring root = std::wstring(1, static_cast<wchar_t>(towupper(static_cast<wint_t>(clean[0])))) + L":\\";
        uint64_t freeB = core::getFreeSpaceBytes(root);
        return freeB >= requiredBytes;
    }
    return false;
}

static std::wstring chooseSafeTempDirForHiveOp(const std::wstring& preferredRoot,
                                               wchar_t targetOsDrive,
                                               uint64_t requiredBytes,
                                               bool allowTargetDriveFallback) {
    auto isWritableDir = [](const std::wstring& candidate) -> bool {
        std::error_code ec;
        std::filesystem::create_directories(candidate, ec);
        if (ec || !std::filesystem::is_directory(candidate, ec)) return false;
        std::wstring probe = core::ensureTrailingBackslash(candidate) +
                             L".vhdbootmgr_probe_" + std::to_wstring(GetCurrentProcessId());
        HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        CloseHandle(h);
        return true;
    };

    const bool inWinPE = core::isWinPeEnvironment();
    const core::AttachedVhdVolumeInfo targetVhd = core::isAsciiDriveLetter(targetOsDrive)
        ? core::inspectAttachedVhdVolume(targetOsDrive)
        : core::AttachedVhdVolumeInfo{};
    const wchar_t upTarget = core::isAsciiDriveLetter(targetOsDrive)
        ? static_cast<wchar_t>(towupper(static_cast<wint_t>(targetOsDrive)))
        : 0;
    auto isInsideDynamicVhdTarget = [&](const std::wstring& p) -> bool {
        if (!targetVhd.isDynamicOrDiff || upTarget == 0 || p.size() < 2) return false;
        return core::isAsciiDriveLetter(p[0]) && p[1] == L':' &&
               towupper(static_cast<wint_t>(p[0])) == upTarget;
    };
    auto isInsideTargetDrive = [&](const std::wstring& p) -> bool {
        if (upTarget == 0 || p.size() < 2) return false;
        return core::isAsciiDriveLetter(p[0]) && p[1] == L':' &&
               towupper(static_cast<wint_t>(p[0])) == upTarget;
    };

    // 1. Use preferredRoot if NOT WinPE X: RAMDisk, NOT inside Dynamic VHDX (or blocked target), non-hibernated, and has space
    if (!preferredRoot.empty() &&
        !(inWinPE && core::isWinPeRamdiskPath(preferredRoot)) &&
        !isInsideDynamicVhdTarget(preferredRoot) &&
        (allowTargetDriveFallback || !isInsideTargetDrive(preferredRoot)) &&
        !core::isDriveHibernatedVolume(preferredRoot) &&
        hasEnoughFreeSpaceForDir(preferredRoot, requiredBytes) &&
        isWritableDir(preferredRoot)) {
        return preferredRoot;
    }

    // 2. Try exe directory backups folder only after confirming exeDir itself has space & writability (no empty leftovers)
    std::wstring exeDir = core::getExecutableDirectory();
    if (!exeDir.empty() &&
        !(inWinPE && core::isWinPeRamdiskPath(exeDir)) &&
        !isInsideDynamicVhdTarget(exeDir) &&
        (allowTargetDriveFallback || !isInsideTargetDrive(exeDir)) &&
        !core::isDriveHibernatedVolume(exeDir) &&
        hasEnoughFreeSpaceForDir(exeDir, requiredBytes) &&
        core::isDirectoryWritableAndHasSpace(exeDir, requiredBytes)) {
        std::wstring cand = exeDir + L"\\backups";
        if (isWritableDir(cand)) {
            return cand;
        }
    }

    // 3. When target OS is inside a VHD/VHDX, prefer its backing host NTFS volume BEFORE touching targetOsDrive
    if (targetVhd.isVirtualDisk && targetVhd.hostDriveLetter != 0) {
        std::wstring hostRoot = std::wstring(1, targetVhd.hostDriveLetter) + L":\\";
        std::wstring hostCand = hostRoot + L"$vhdbootmgr_snapshot$";
        if (!(inWinPE && core::isWinPeRamdiskPath(hostCand)) &&
            !core::inspectAttachedVhdVolume(targetVhd.hostDriveLetter).isVirtualDisk &&
            !core::isDriveHibernatedVolume(hostRoot) &&
            hasEnoughFreeSpaceForDir(hostRoot, requiredBytes) &&
            core::isDirectoryWritableAndHasSpace(hostRoot, requiredBytes) &&
            isWritableDir(hostCand)) {
            return hostCand;
        }
    }

    // 4. Try any writable non-X: fixed/removable non-VHD non-hibernated NTFS drive (excluding targetOsDrive)
    const std::wstring winRoot = core::getWindowsDriveRoot();
    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        wchar_t dl = static_cast<wchar_t>(L'A' + i);
        if (upTarget != 0 && dl == upTarget) continue;
        wchar_t root[4] = { dl, L':', L'\\', 0 };
        if (inWinPE && core::equalsIgnoreCase(root, winRoot)) continue;
        UINT dt = GetDriveTypeW(root);
        if ((dt == DRIVE_FIXED || dt == DRIVE_REMOVABLE) && core::isVolumeNTFS(root) &&
            !core::inspectAttachedVhdVolume(dl).isVirtualDisk &&
            !core::isDriveHibernatedVolume(root) &&
            hasEnoughFreeSpaceForDir(root, requiredBytes) &&
            core::isDirectoryWritableAndHasSpace(root, requiredBytes)) {
            std::wstring cand = std::wstring(root) + L"$vhdbootmgr_snapshot$";
            if (isWritableDir(cand)) {
                return cand;
            }
        }
    }

    // 5. Try target offline Windows drive ONLY when explicitly allowed, NOT Dynamic/Diff VHDX, and NOT hibernated
    if (allowTargetDriveFallback && upTarget != 0 && !targetVhd.isDynamicOrDiff &&
        !isVolumeHibernatedOrSuspended(upTarget)) {
        std::wstring targetRoot = std::wstring(1, upTarget) + L":\\";
        std::wstring targetCand = targetRoot + L"$vhdbootmgr_snapshot$";
        if (!(inWinPE && core::isWinPeRamdiskPath(targetCand)) &&
            hasEnoughFreeSpaceForDir(targetRoot, requiredBytes) &&
            core::isDirectoryWritableAndHasSpace(targetRoot, requiredBytes) &&
            isWritableDir(targetCand)) {
            return targetCand;
        }
    }

    // 6. Fallback to preferredRoot only when allowed, not WinPE RAMDisk, not inside Dynamic VHDX, non-hibernated, and has enough free bytes
    if (!preferredRoot.empty() &&
        !(inWinPE && core::isWinPeRamdiskPath(preferredRoot)) &&
        !isInsideDynamicVhdTarget(preferredRoot) &&
        (allowTargetDriveFallback || !isInsideTargetDrive(preferredRoot)) &&
        !core::isDriveHibernatedVolume(preferredRoot) &&
        hasEnoughFreeSpaceForDir(preferredRoot, requiredBytes) &&
        isWritableDir(preferredRoot)) {
        return preferredRoot;
    }
    return L"";
}

static bool loadHiveImpl(wchar_t driveLetter,
                         const wchar_t* hiveName,
                         const wchar_t* tmpSubkey,
                         core::OfflineHiveGuard& outGuard,
                         std::wstring* outTempCopyDir = nullptr,
                         bool readOnlyCopyFirst = false) {
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    outGuard.unload();
    if (outTempCopyDir) outTempCopyDir->clear();
    if (!core::isAsciiDriveLetter(driveLetter)) {
        LOG_ERR(std::wstring(L"loadHive failed for ") + hiveName + L": invalid drive letter.");
        return false;
    }
    if (!core::acquirePrivileges()) {
        LOG_WARN(std::wstring(L"acquirePrivileges incomplete before loading ") + hiveName + L" hive.");
    }

    wchar_t upperDrive = static_cast<wchar_t>(towupper(static_cast<wint_t>(driveLetter)));
    std::wstring hivePath = std::wstring(1, upperDrive) + L":\\Windows\\System32\\config\\" + hiveName;
    std::error_code ec;
    if (!std::filesystem::exists(hivePath, ec) || ec) {
        LOG_ERR(std::wstring(hiveName) + L" registry hive not found: " + hivePath);
        return false;
    }

    const bool wasHibernated = isVolumeHibernatedOrSuspended(upperDrive);
    if (wasHibernated) {
        readOnlyCopyFirst = true;
    }

    bool preRegisteredHive = false;
    LONG ret = ERROR_WRITE_PROTECT;
    if (!readOnlyCopyFirst) {
        core::EmergencyRegistry::instance().registerMount(
            { core::MountRecord::Type::HIVE, tmpSubkey, INVALID_HANDLE_VALUE, L"", 0, 0, L"" });
        preRegisteredHive = true;
        ret = RegLoadKeyW(HKEY_LOCAL_MACHINE, tmpSubkey, hivePath.c_str());
        if (ret != ERROR_SUCCESS && ret != ERROR_WRITE_PROTECT) {
            RegUnLoadKeyW(HKEY_LOCAL_MACHINE, tmpSubkey);
            ret = RegLoadKeyW(HKEY_LOCAL_MACHINE, tmpSubkey, hivePath.c_str());
        }
        if (ret != ERROR_SUCCESS) {
            core::EmergencyRegistry::instance().unregister(tmpSubkey);
            preRegisteredHive = false;
        }
    }

    // For read-only inspection (or ERROR_WRITE_PROTECT), copy to isolated staging so target NTFS/.LOG* stay untouched
    std::wstring loadedPath = hivePath;
    std::wstring tempSnapDir;
    if ((readOnlyCopyFirst || ret == ERROR_WRITE_PROTECT) && outTempCopyDir != nullptr) {
        uint64_t needBytes = computeHiveFamilySizeBytes(hivePath) + (16ULL * 1024 * 1024);
        std::wstring safeBase = chooseSafeTempDirForHiveOp(core::getTempDirectory(), upperDrive, needBytes, false);
        if (safeBase.empty()) {
            LOG_ERR(L"Insufficient free space outside target volume / WinPE RAMDisk for RO hive snapshot of " + hivePath);
            return false;
        }
        tempSnapDir = core::ensureTrailingBackslash(safeBase) + L"vhdbootmgr_ro_hive_" +
                      std::to_wstring(GetCurrentProcessId()) + L"_" + hiveName;
        std::filesystem::remove_all(tempSnapDir, ec);
        core::EmergencyRegistry::instance().registerMount(
            { core::MountRecord::Type::TEMP_DIR, tempSnapDir, INVALID_HANDLE_VALUE, L"", 0, 0, L"" });
        if (std::filesystem::create_directories(tempSnapDir, ec) && !ec) {
            std::wstring tempHive = tempSnapDir + L"\\" + hiveName;
            if (CopyFileW(hivePath.c_str(), tempHive.c_str(), FALSE)) {
                SetFileAttributesW(tempHive.c_str(), FILE_ATTRIBUTE_NORMAL);
                for (const wchar_t* logExt : { L".LOG", L".LOG1", L".LOG2" }) {
                    std::wstring srcLog = hivePath + logExt;
                    std::wstring dstLog = tempHive + logExt;
                    if (std::filesystem::exists(srcLog, ec) && !ec && CopyFileW(srcLog.c_str(), dstLog.c_str(), FALSE)) {
                        SetFileAttributesW(dstLog.c_str(), FILE_ATTRIBUTE_NORMAL);
                    }
                }
                core::EmergencyRegistry::instance().registerMount(
                    { core::MountRecord::Type::HIVE, tmpSubkey, INVALID_HANDLE_VALUE, L"", 0, 0, L"" });
                preRegisteredHive = true;
                ret = RegLoadKeyW(HKEY_LOCAL_MACHINE, tmpSubkey, tempHive.c_str());
                if (ret == ERROR_SUCCESS) {
                    loadedPath = tempHive + L" (RO snapshot)";
                    *outTempCopyDir = tempSnapDir;
                } else {
                    core::EmergencyRegistry::instance().unregister(tmpSubkey);
                    preRegisteredHive = false;
                }
            } else {
                DWORD cpErr = GetLastError();
                LOG_ERR(L"Failed copying RO hive snapshot to " + tempHive +
                        L" (" + core::formatWin32ErrorSummary(cpErr) + L")");
            }
        }
        if (ret != ERROR_SUCCESS) {
            std::filesystem::path snapP(tempSnapDir);
            std::filesystem::remove_all(snapP, ec);
            if (!snapP.parent_path().empty() &&
                core::equalsIgnoreCase(snapP.parent_path().filename().wstring(), L"$vhdbootmgr_snapshot$")) {
                std::filesystem::remove(snapP.parent_path(), ec);
            }
            core::EmergencyRegistry::instance().unregister(tempSnapDir);
        }
    }

    if (ret != ERROR_SUCCESS) {
        if (preRegisteredHive) core::EmergencyRegistry::instance().unregister(tmpSubkey);
        if (ret == ERROR_WRITE_PROTECT && wasHibernated) {
            LOG_ERR(L"Blocked direct RW RegLoadKeyW for hibernated/suspended volume " + hivePath +
                    L" (and RO off-target snapshot unavailable).");
        } else if (ret == ERROR_WRITE_PROTECT) {
            LOG_ERR(L"RegLoadKeyW write-protected for " + hivePath +
                    L" (read-only VHDX, BitLocker RO, or write-protect policy); cannot mount RW.");
        } else {
            LOG_ERR(L"RegLoadKeyW failed for " + hivePath + L", error: " + std::to_wstring(ret));
        }
        return false;
    }

    outGuard = core::OfflineHiveGuard(tmpSubkey, preRegisteredHive);
    LOG_INFO(std::wstring(L"Loaded offline ") + hiveName + L" hive: " + loadedPath);
    return true;
}

bool OfflineRegistryPatcher::loadSystemHive(wchar_t driveLetter, core::OfflineHiveGuard& outGuard) {
    return loadHiveImpl(driveLetter, L"SYSTEM", getTempSysKey().c_str(), outGuard);
}

bool OfflineRegistryPatcher::loadSoftwareHive(wchar_t driveLetter, core::OfflineHiveGuard& outGuard) {
    return loadHiveImpl(driveLetter, L"SOFTWARE", getTempSftKey().c_str(), outGuard);
}

TargetOsGeneration classifyTargetOs(uint32_t major, uint32_t minor, uint32_t build) {
    if (major == 0) {
        return TargetOsGeneration::UNKNOWN;
    }
    if (major < 6 || (major == 6 && minor <= 1)) {
        return TargetOsGeneration::WINDOWS_7;
    }
    if (major == 6 && (minor == 2 || minor == 3)) {
        return TargetOsGeneration::WINDOWS_8;
    }
    if (major >= 11) {
        return TargetOsGeneration::WINDOWS_11_24H2_PLUS;
    }
    if (major == 10) {
        if (build >= 26100) {
            return TargetOsGeneration::WINDOWS_11_24H2_PLUS;
        }
        if (build >= 22000) {
            return TargetOsGeneration::WINDOWS_11_21H2_23H2;
        }
        return TargetOsGeneration::WINDOWS_10;
    }
    return TargetOsGeneration::UNKNOWN;
}

static void readVersionFromSoftwareKey(const std::wstring& sftRootKey,
                                       uint32_t& outMajor,
                                       uint32_t& outMinor,
                                       uint32_t& outBuild,
                                       std::wstring* outProductName = nullptr,
                                       std::wstring* outDisplayVersion = nullptr) {
    outMajor = 0;
    outMinor = 0;
    outBuild = 0;
    std::wstring curVerKey = sftRootKey + L"\\Microsoft\\Windows NT\\CurrentVersion";
    DWORD maj = 0, min = 0;
    if (readRegDword(HKEY_LOCAL_MACHINE, curVerKey, L"CurrentMajorVersionNumber", maj)) {
        outMajor = maj;
    }
    if (readRegDword(HKEY_LOCAL_MACHINE, curVerKey, L"CurrentMinorVersionNumber", min)) {
        outMinor = min;
    }
    auto parseRegUint32 = [](const std::wstring& s, uint32_t& out) -> bool {
        uint64_t parsed = 0;
        if (!core::parseBoundedUint64(s, 0ULL, 0xFFFFFFFFULL, parsed)) return false;
        out = static_cast<uint32_t>(parsed);
        return true;
    };
    std::wstring buildStr;
    if (readRegSz(HKEY_LOCAL_MACHINE, curVerKey, L"CurrentBuildNumber", buildStr) ||
        readRegSz(HKEY_LOCAL_MACHINE, curVerKey, L"CurrentBuild", buildStr)) {
        parseRegUint32(buildStr, outBuild);
    }
    if (outMajor == 0) {
        std::wstring cvStr;
        if (readRegSz(HKEY_LOCAL_MACHINE, curVerKey, L"CurrentVersion", cvStr)) {
            auto dot = cvStr.find(L'.');
            if (dot != std::wstring::npos) {
                parseRegUint32(cvStr.substr(0, dot), outMajor);
                parseRegUint32(cvStr.substr(dot + 1), outMinor);
            }
        }
    }
    if (outProductName) {
        readRegSz(HKEY_LOCAL_MACHINE, curVerKey, L"ProductName", *outProductName);
    }
    if (outDisplayVersion) {
        if (!readRegSz(HKEY_LOCAL_MACHINE, curVerKey, L"DisplayVersion", *outDisplayVersion) ||
            outDisplayVersion->empty()) {
            readRegSz(HKEY_LOCAL_MACHINE, curVerKey, L"ReleaseId", *outDisplayVersion);
        }
    }
}

static void readVersionFromNtoskrnl(wchar_t driveLetter, uint32_t& outMaj, uint32_t& outMin, uint32_t& outBld) {
    if (!core::isAsciiDriveLetter(driveLetter)) return;
    wchar_t upDrv = static_cast<wchar_t>(towupper(static_cast<wint_t>(driveLetter)));
    std::wstring ntosPath = std::wstring(1, upDrv) + L":\\Windows\\System32\\ntoskrnl.exe";
    DWORD dummyHandle = 0;
    DWORD verSize = GetFileVersionInfoSizeW(ntosPath.c_str(), &dummyHandle);
    if (verSize == 0) return;
    std::vector<BYTE> verBuf(verSize, 0);
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT ffiLen = 0;
    if (GetFileVersionInfoW(ntosPath.c_str(), 0, verSize, verBuf.data()) &&
        VerQueryValueW(verBuf.data(), L"\\", reinterpret_cast<void**>(&ffi), &ffiLen) &&
        ffi && ffiLen >= sizeof(VS_FIXEDFILEINFO)) {
        outMaj = HIWORD(ffi->dwProductVersionMS);
        outMin = LOWORD(ffi->dwProductVersionMS);
        outBld = HIWORD(ffi->dwProductVersionLS);
    }
}

static void populateNtoskrnlFallback(wchar_t driveLetter, OfflineSettingsStatus& status) {
    if (!core::isAsciiDriveLetter(driveLetter)) return;
    wchar_t upDrv = static_cast<wchar_t>(towupper(static_cast<wint_t>(driveLetter)));
    std::wstring ntosPath = std::wstring(1, upDrv) + L":\\Windows\\System32\\ntoskrnl.exe";
    if (status.osArchitecture.empty()) {
        std::wstring peArch = core::getPeExecutableArch(ntosPath);
        if (!peArch.empty()) {
            status.osArchitecture = peArch;
        }
    }
    if (status.osMajorVersion == 0) {
        readVersionFromNtoskrnl(upDrv, status.osMajorVersion, status.osMinorVersion, status.osBuildNumber);
    }
}

OfflineSettingsStatus OfflineRegistryPatcher::inspectSystem(wchar_t vhdDriveLetter) {
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    OfflineSettingsStatus status;
    std::wstring sysSnapDir;
    TempDirCleanup sysSnapClean{ &sysSnapDir };
    {
        core::OfflineHiveGuard hiveGuard;
        if (!loadHiveImpl(vhdDriveLetter, L"SYSTEM", getTempSysKey().c_str(), hiveGuard, &sysSnapDir, true)) {
            populateNtoskrnlFallback(vhdDriveLetter, status);
            return status;
        }
        status.hiveLoaded = true;

        std::wstring activeCtrl = getActiveControlSetName(getTempSysKey());
        status.activeControlSet = activeCtrl;
        std::wstring ctrlPath = getTempSysKey() + L"\\" + activeCtrl + L"\\Control";

        DWORD val = 0;
        if (readRegDword(HKEY_LOCAL_MACHINE, ctrlPath, L"PortableOperatingSystem", val)) {
            status.portableOsEnabled = (val == 1);
        }

        if (readHardwareConfigBootFlags(getTempSysKey(), val)) {
            status.bootDriverFlagsSet = ((val & 0x14u) == 0x14u);
        }

        if (readRegDword(HKEY_LOCAL_MACHINE, ctrlPath + L"\\Session Manager\\Power", L"HiberbootEnabled", val)) {
            status.fastStartupDisabled = (val == 0);
        }

        readRegSz(HKEY_LOCAL_MACHINE, ctrlPath + L"\\ComputerName\\ComputerName", L"ComputerName", status.computerName);

        std::wstring procArch;
        if (readRegSz(HKEY_LOCAL_MACHINE, ctrlPath + L"\\Session Manager\\Environment", L"PROCESSOR_ARCHITECTURE", procArch)) {
            status.osArchitecture = core::toLower(procArch);
        }

        DWORD tpmBypass = 0;
        if (readRegDword(HKEY_LOCAL_MACHINE, getTempSysKey() + L"\\Setup\\LabConfig", L"BypassTPMCheck", tpmBypass) &&
            tpmBypass == 1) {
            status.labConfigPresent = true;
        }
    }

    // Best-effort inspect offline SOFTWARE hive for exact OS version/build
    std::wstring sftSnapDir;
    TempDirCleanup sftSnapClean{ &sftSnapDir };
    {
        core::OfflineHiveGuard sftGuard;
        if (loadHiveImpl(vhdDriveLetter, L"SOFTWARE", getTempSftKey().c_str(), sftGuard, &sftSnapDir, true)) {
            readVersionFromSoftwareKey(getTempSftKey(),
                                       status.osMajorVersion,
                                       status.osMinorVersion,
                                       status.osBuildNumber,
                                       &status.productName,
                                       &status.displayVersion);
        }
    }

    // Fallback: if SYSTEM/SOFTWARE hive missed arch/version, read PE header + version from offline ntoskrnl.exe
    populateNtoskrnlFallback(vhdDriveLetter, status);

    return status;
}

bool OfflineRegistryPatcher::enableSmartDualModeUsbBoot(wchar_t vhdDriveLetter) {
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    LOG_INFO(L"Applying Smart Dual-Mode USB/NVMe Boot tweaks to " + std::wstring(1, vhdDriveLetter) + L":");

    core::OfflineHiveGuard hiveGuard;
    if (!loadSystemHive(vhdDriveLetter, hiveGuard)) return false;

    if (!writeHardwareConfigBootFlags(getTempSysKey(), 0x14)) {
        LOG_ERR(L"Failed writing BootDriverFlags to SYSTEM\\HardwareConfig");
        return false;
    }

    LOG_INFO(L"Set BootDriverFlags = 0x14 in SYSTEM\\HardwareConfig");
    return true;
}

bool OfflineRegistryPatcher::setPortableOperatingSystem(wchar_t vhdDriveLetter, bool enable) {
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    LOG_INFO(L"Setting PortableOperatingSystem = " + std::to_wstring(enable ? 1 : 0) + L" on " + std::wstring(1, vhdDriveLetter) + L":");
    core::OfflineHiveGuard hiveGuard;
    if (!loadSystemHive(vhdDriveLetter, hiveGuard)) return false;

    bool anyWritten = false;
    auto ctrlSets = getAvailableControlSets(getTempSysKey());
    DWORD val = enable ? 1 : 0;
    for (const auto& cs : ctrlSets) {
        std::wstring ctrlPath = getTempSysKey() + L"\\" + cs + L"\\Control";
        if (writeRegDword(HKEY_LOCAL_MACHINE, ctrlPath, L"PortableOperatingSystem", val)) {
            anyWritten = true;
            LOG_INFO(L"Set " + cs + L"\\Control\\PortableOperatingSystem = " + std::to_wstring(val));
        }
    }
    return anyWritten;
}

bool OfflineRegistryPatcher::enableWindows7UsbVhdBoot(wchar_t vhdDriveLetter) {
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    LOG_INFO(L"Applying Windows 7 USB/VHD Boot stability tweaks to " + std::wstring(1, vhdDriveLetter) + L":");

    core::OfflineHiveGuard hiveGuard;
    if (!loadSystemHive(vhdDriveLetter, hiveGuard)) return false;

    bool anyWritten = false;

    const wchar_t* usbServices[] = {
        L"usbstor", L"usbhub", L"usbehci", L"usbuhci", L"usbohci", L"usbccgp", L"usbxhci"
    };
    auto ctrlSets = getAvailableControlSets(getTempSysKey());
    for (const auto& cs : ctrlSets) {
        std::wstring pnpPath = getTempSysKey() + L"\\" + cs + L"\\Control\\PnP";
        // PollBootPartitionTimeout is in milliseconds (30000 ms = 30 s) for slow USB enumeration
        if (writeRegDword(HKEY_LOCAL_MACHINE, pnpPath, L"PollBootPartitionTimeout", 30000)) {
            anyWritten = true;
        }

        for (const wchar_t* svc : usbServices) {
            std::wstring svcPath = getTempSysKey() + L"\\" + cs + L"\\Services\\" + svc;
            HKEY hSvc = nullptr;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, svcPath.c_str(), 0, KEY_SET_VALUE, &hSvc) == ERROR_SUCCESS) {
                DWORD startBoot = 0;
                if (RegSetValueExW(hSvc, L"Start", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&startBoot), sizeof(startBoot)) == ERROR_SUCCESS) {
                    anyWritten = true;
                }
                RegCloseKey(hSvc);
            }
        }
    }

    return anyWritten;
}

static bool applyOobeBypassFlags(TargetOsGeneration targetOs, BypassApplyReport& rep) {
    std::wstring oobePath = getTempSftKey() + L"\\Microsoft\\Windows\\CurrentVersion\\OOBE";
    bool ok = true;
    if (targetOs != TargetOsGeneration::WINDOWS_10) {
        if (!writeRegDword(HKEY_LOCAL_MACHINE, oobePath, L"BypassNRO", 1)) {
            ok = false;
        } else {
            rep.bypassNroApplied = true;
        }
    }
    if (!writeRegDword(HKEY_LOCAL_MACHINE, oobePath, L"HideOnlineAccountScreens", 1)) {
        ok = false;
    }
    return ok;
}

bool OfflineRegistryPatcher::injectWindows11HardwareBypasses(wchar_t vhdDriveLetter,
                                                                   BypassApplyReport* outReport,
                                                                   bool includeOobeBypassFlags) {
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    LOG_INFO(L"Injecting version-gated hardware/OOBE bypasses into " + std::wstring(1, vhdDriveLetter) + L":");

    BypassApplyReport rep;
    core::OfflineHiveGuard sysGuard;
    core::OfflineHiveGuard sftGuard;
    // Load both SYSTEM and SOFTWARE hives up front so a locked/missing SOFTWARE hive never leaves SYSTEM half-patched
    if (!loadSystemHive(vhdDriveLetter, sysGuard) || !loadSoftwareHive(vhdDriveLetter, sftGuard)) {
        if (outReport) *outReport = rep;
        return false;
    }

    readVersionFromSoftwareKey(getTempSftKey(), rep.major, rep.minor, rep.build);
    if (rep.major == 0) {
        readVersionFromNtoskrnl(vhdDriveLetter, rep.major, rep.minor, rep.build);
    }
    rep.targetOs = classifyTargetOs(rep.major, rep.minor, rep.build);

    if (rep.targetOs == TargetOsGeneration::WINDOWS_7 ||
        rep.targetOs == TargetOsGeneration::WINDOWS_8 ||
        rep.targetOs == TargetOsGeneration::UNKNOWN) {
        rep.blocked = true;
        rep.summaryNote = (rep.targetOs == TargetOsGeneration::UNKNOWN)
            ? L"Blocked: Could not identify target Windows version from offline SOFTWARE hive."
            : (L"Blocked on Windows 7 / 8.x (NT " + std::to_wstring(rep.major) + L"." +
               std::to_wstring(rep.minor) +
               L"): LabConfig, MoSetup, BypassNRO, and modern Device Encryption do not apply.");
        LOG_INFO(rep.summaryNote);
        if (outReport) *outReport = rep;
        return false;
    }

    bool needLabAndMo = (rep.targetOs == TargetOsGeneration::WINDOWS_11_21H2_23H2 ||
                         rep.targetOs == TargetOsGeneration::WINDOWS_11_24H2_PLUS);
    bool labOk = true;
    bool moOk = true;
    if (needLabAndMo) {
        std::wstring labPath = getTempSysKey() + L"\\Setup\\LabConfig";
        labOk = writeRegDword(HKEY_LOCAL_MACHINE, labPath, L"BypassTPMCheck", 1) &&
                writeRegDword(HKEY_LOCAL_MACHINE, labPath, L"BypassSecureBootCheck", 1) &&
                writeRegDword(HKEY_LOCAL_MACHINE, labPath, L"BypassRAMCheck", 1) &&
                writeRegDword(HKEY_LOCAL_MACHINE, labPath, L"BypassCPUCheck", 1) &&
                writeRegDword(HKEY_LOCAL_MACHINE, labPath, L"BypassStorageCheck", 1) &&
                writeRegDword(HKEY_LOCAL_MACHINE, labPath, L"BypassDiskCheck", 1);
        if (labOk) LOG_INFO(L"Injected LabConfig hardware bypasses (TPM, SecureBoot, CPU, RAM, Storage, Disk)");

        std::wstring moPath = getTempSysKey() + L"\\Setup\\MoSetup";
        moOk = writeRegDword(HKEY_LOCAL_MACHINE, moPath, L"AllowUpgradesWithUnsupportedTPMOrCPU", 1);
        if (moOk) LOG_INFO(L"Injected MoSetup AllowUpgradesWithUnsupportedTPMOrCPU = 1");
    } else {
        LOG_INFO(L"Target is Windows 10 (Build " + std::to_wstring(rep.build) + L"); skipped Windows 11 LabConfig & MoSetup.");
    }

    bool blOk = false;
    auto ctrlSets = getAvailableControlSets(getTempSysKey());
    for (const auto& cs : ctrlSets) {
        std::wstring blPath = getTempSysKey() + L"\\" + cs + L"\\Control\\BitLocker";
        if (writeRegDword(HKEY_LOCAL_MACHINE, blPath, L"PreventDeviceEncryption", 1)) {
            blOk = true;
        }
    }
    if (blOk) LOG_INFO(L"Injected Control\\BitLocker\\PreventDeviceEncryption = 1 across ControlSets");

    bool sftOk = true;
    if (includeOobeBypassFlags) {
        sftOk = applyOobeBypassFlags(rep.targetOs, rep);
        if (sftOk) {
            LOG_INFO(rep.bypassNroApplied
                         ? L"Injected OOBE BypassNRO = 1 and HideOnlineAccountScreens = 1"
                         : L"Injected OOBE HideOnlineAccountScreens = 1 (Windows 10)");
        }
    } else {
        LOG_INFO(L"Stock Windows Setup selected; preserved stock SOFTWARE\\...\\OOBE keys.");
    }

    if (rep.targetOs == TargetOsGeneration::WINDOWS_10) {
        rep.summaryNote = includeOobeBypassFlags
            ? (L"Windows 10 target (Build " + std::to_wstring(rep.build) +
               L"): skipped Win11 LabConfig/MoSetup; applied PreventDeviceEncryption=1 and HideOnlineAccountScreens=1.")
            : (L"Windows 10 target (Build " + std::to_wstring(rep.build) +
               L"): applied PreventDeviceEncryption=1 (OOBE flags kept stock).");
    } else if (rep.targetOs == TargetOsGeneration::WINDOWS_11_24H2_PLUS) {
        rep.summaryNote = includeOobeBypassFlags
            ? (L"Windows 11 24H2+ (Build " + std::to_wstring(rep.build) +
               L"): applied LabConfig, MoSetup, PreventDeviceEncryption, and OOBE flags.\n"
               L"Note: Windows 11 24H2+ (Build 26100+) blocks oobe\\bypassnro.cmd — use Option [7] to inject a local-account unattend.xml if OOBE requires internet.\n"
               L"Advisory: Target CPU must still support POPCNT & SSE4.2 at the kernel level.")
            : (L"Windows 11 24H2+ (Build " + std::to_wstring(rep.build) +
               L"): applied LabConfig, MoSetup, and PreventDeviceEncryption (OOBE flags kept stock).");
    } else {
        rep.summaryNote = includeOobeBypassFlags
            ? L"Applied LabConfig hardware bypasses (TPM, Secure Boot, RAM, CPU), MoSetup, BitLocker Device Encryption opt-out, and OOBE local-account flags."
            : L"Applied LabConfig hardware bypasses (TPM, Secure Boot, RAM, CPU), MoSetup, and BitLocker Device Encryption opt-out.";
    }

    if (outReport) *outReport = rep;
    return labOk && moOk && blOk && sftOk;
}

bool OfflineRegistryPatcher::allowOfflineLocalAccountOobe(wchar_t targetDriveLetter, BypassApplyReport* outReport) {
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    LOG_INFO(L"Allowing offline local account OOBE setup on " + std::wstring(1, targetDriveLetter) + L":");

    BypassApplyReport rep;
    core::OfflineHiveGuard sftGuard;
    if (!loadSoftwareHive(targetDriveLetter, sftGuard)) {
        if (outReport) *outReport = rep;
        return false;
    }

    readVersionFromSoftwareKey(getTempSftKey(), rep.major, rep.minor, rep.build);
    if (rep.major == 0) {
        readVersionFromNtoskrnl(targetDriveLetter, rep.major, rep.minor, rep.build);
    }
    rep.targetOs = classifyTargetOs(rep.major, rep.minor, rep.build);

    if (rep.targetOs == TargetOsGeneration::WINDOWS_7 ||
        rep.targetOs == TargetOsGeneration::WINDOWS_8 ||
        rep.targetOs == TargetOsGeneration::UNKNOWN) {
        rep.blocked = true;
        rep.summaryNote = (rep.targetOs == TargetOsGeneration::UNKNOWN)
            ? L"Blocked: Could not identify target Windows version from offline SOFTWARE hive."
            : L"Blocked on Windows 7 / 8.x: BypassNRO does not apply.";
        if (outReport) *outReport = rep;
        return false;
    }

    bool ok = applyOobeBypassFlags(rep.targetOs, rep);
    if (ok) {
        rep.summaryNote = rep.bypassNroApplied
            ? L"Injected OOBE BypassNRO = 1 and HideOnlineAccountScreens = 1."
            : L"Injected OOBE HideOnlineAccountScreens = 1 (Windows 10 target).";
    } else {
        rep.summaryNote = L"Failed writing OOBE offline local-account registry flags.";
    }
    if (outReport) *outReport = rep;
    return ok;
}

bool OfflineRegistryPatcher::disableFastStartup(wchar_t vhdDriveLetter) {
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    LOG_INFO(L"Disabling Fast Startup & Hybrid Sleep on " + std::wstring(1, vhdDriveLetter) + L":");

    core::OfflineHiveGuard hiveGuard;
    if (!loadSystemHive(vhdDriveLetter, hiveGuard)) return false;

    bool anyWritten = false;
    auto ctrlSets = getAvailableControlSets(getTempSysKey());
    for (const auto& cs : ctrlSets) {
        std::wstring pwrPath = getTempSysKey() + L"\\" + cs + L"\\Control\\Session Manager\\Power";
        if (writeRegDword(HKEY_LOCAL_MACHINE, pwrPath, L"HiberbootEnabled", 0)) {
            anyWritten = true;
        }
        std::wstring pwrPath2 = getTempSysKey() + L"\\" + cs + L"\\Control\\Power";
        if (writeRegDword(HKEY_LOCAL_MACHINE, pwrPath2, L"HibernateEnabled", 0)) {
            anyWritten = true;
        }
    }
    if (anyWritten) LOG_INFO(L"Disabled HiberbootEnabled and HibernateEnabled across all ControlSets");
    return anyWritten;
}

bool OfflineRegistryPatcher::setComputerName(wchar_t vhdDriveLetter, const std::wstring& newName) {
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    std::wstring cleanName = sanitizeComputerName(newName);
    LOG_INFO(L"Updating ComputerName to " + cleanName + L" on " + std::wstring(1, vhdDriveLetter) + L":");

    core::OfflineHiveGuard hiveGuard;
    if (!loadSystemHive(vhdDriveLetter, hiveGuard)) return false;

    bool anyWritten = false;
    auto ctrlSets = getAvailableControlSets(getTempSysKey());
    for (const auto& cs : ctrlSets) {
        std::wstring ctrlPath = getTempSysKey() + L"\\" + cs + L"\\Control";
        bool cnOk = writeRegSz(HKEY_LOCAL_MACHINE, ctrlPath + L"\\ComputerName\\ComputerName", L"ComputerName", cleanName);
        bool acnOk = writeRegSz(HKEY_LOCAL_MACHINE, ctrlPath + L"\\ComputerName\\ActiveComputerName", L"ComputerName", cleanName);
        std::wstring tcpPath = getTempSysKey() + L"\\" + cs + L"\\Services\\Tcpip\\Parameters";
        bool hostOk = writeRegSz(HKEY_LOCAL_MACHINE, tcpPath, L"Hostname", cleanName);
        bool nvOk = writeRegSz(HKEY_LOCAL_MACHINE, tcpPath, L"NV Hostname", cleanName);
        if (cnOk || acnOk || hostOk || nvOk) {
            anyWritten = true;
        }
    }

    return anyWritten;
}

static bool prepareCustomHiveKey(wchar_t vhdDriveLetter,
                                 bool useSoftwareHive,
                                 const std::wstring& subkey,
                                 const std::wstring& valueName,
                                 const wchar_t* callerName,
                                 core::OfflineHiveGuard& outGuard,
                                 std::wstring& outFullSubkey) {
    if (core::trim(valueName).empty()) {
        LOG_ERR(std::wstring(callerName) + L" rejected empty value name.");
        return false;
    }

    const std::wstring& root = useSoftwareHive ? getTempSftKey() : getTempSysKey();
    bool loaded = false;
    {
        // Load through the same OfflineHiveGuard contract
        if (useSoftwareHive) {
            loaded = loadHiveImpl(vhdDriveLetter, L"SOFTWARE", getTempSftKey().c_str(), outGuard);
        } else {
            loaded = loadHiveImpl(vhdDriveLetter, L"SYSTEM", getTempSysKey().c_str(), outGuard);
        }
    }
    if (!loaded) return false;

    std::wstring activeCs = useSoftwareHive ? L"" : getActiveControlSetName(getTempSysKey());
    std::wstring normSubkey = normalizeOfflineSubkey(subkey, useSoftwareHive, activeCs);
    outFullSubkey = normSubkey.empty() ? root : (root + L"\\" + normSubkey);
    return true;
}

bool OfflineRegistryPatcher::setDwordValue(wchar_t vhdDriveLetter,
                                          bool useSoftwareHive,
                                          const std::wstring& subkey,
                                          const std::wstring& valueName,
                                          uint32_t dwordValue)
{
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    core::OfflineHiveGuard hiveGuard;
    std::wstring fullSubkey;
    if (!prepareCustomHiveKey(vhdDriveLetter, useSoftwareHive, subkey, valueName, L"setDwordValue", hiveGuard, fullSubkey)) {
        return false;
    }

    if (!writeRegDword(HKEY_LOCAL_MACHINE, fullSubkey, valueName.c_str(), dwordValue)) {
        LOG_ERR(L"Failed writing registry DWORD: " + fullSubkey + L"\\" + valueName);
        return false;
    }
    LOG_INFO(L"Set registry DWORD: " + fullSubkey + L"\\" + valueName + L" = " + std::to_wstring(dwordValue));
    return true;
}

bool OfflineRegistryPatcher::setStringValue(wchar_t vhdDriveLetter,
                                           bool useSoftwareHive,
                                           const std::wstring& subkey,
                                           const std::wstring& valueName,
                                           const std::wstring& stringValue)
{
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    core::OfflineHiveGuard hiveGuard;
    std::wstring fullSubkey;
    if (!prepareCustomHiveKey(vhdDriveLetter, useSoftwareHive, subkey, valueName, L"setStringValue", hiveGuard, fullSubkey)) {
        return false;
    }

    if (!writeRegSz(HKEY_LOCAL_MACHINE, fullSubkey, valueName.c_str(), stringValue)) {
        LOG_ERR(L"Failed writing registry SZ: " + fullSubkey + L"\\" + valueName);
        return false;
    }
    LOG_INFO(L"Set registry SZ: " + fullSubkey + L"\\" + valueName + L" = " + stringValue);
    return true;
}

bool OfflineRegistryPatcher::createSessionSnapshot(wchar_t targetDriveLetter,
                                                   const std::wstring& backupsRootDir,
                                                   SessionHiveSnapshot& outSnapshot,
                                                   std::wstring* outError)
{
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    outSnapshot = SessionHiveSnapshot{};
    if (outError) outError->clear();

    if (!core::isAsciiDriveLetter(targetDriveLetter)) {
        if (outError) *outError = L"Invalid target drive letter for session snapshot.";
        return false;
    }

    wchar_t upperDrive = static_cast<wchar_t>(towupper(static_cast<wint_t>(targetDriveLetter)));
    OfflineHivePaths paths = buildOfflineHivePaths(upperDrive);

    std::error_code ec;
    if (!std::filesystem::is_regular_file(paths.sysHive, ec) || !std::filesystem::is_regular_file(paths.sftHive, ec)) {
        if (outError) *outError = L"Offline SYSTEM or SOFTWARE hive missing on " + std::wstring(1, upperDrive) + L":";
        return false;
    }

    uint64_t totalSnapBytes = computeHiveFamilySizeBytes(paths.sysHive) +
                              computeHiveFamilySizeBytes(paths.sftHive) +
                              (32ULL * 1024 * 1024);
    std::wstring effectiveBackupRoot = chooseSafeTempDirForHiveOp(backupsRootDir, upperDrive, totalSnapBytes, true);
    if (effectiveBackupRoot.empty()) {
        if (outError) {
            *outError = L"Insufficient free disk space (" + core::formatBytes(totalSnapBytes) +
                        L" needed) outside WinPE RAMDisk to store session hive snapshot.";
        }
        return false;
    }

    auto now = std::chrono::system_clock::now();
    auto tt = std::chrono::system_clock::to_time_t(now);
    std::tm tmNow = {};
    localtime_s(&tmNow, &tt);

    std::wstringstream stampSs;
    stampSs << L"offline_"
            << std::setfill(L'0')
            << std::setw(4) << (tmNow.tm_year + 1900)
            << std::setw(2) << (tmNow.tm_mon + 1)
            << std::setw(2) << tmNow.tm_mday << L"_"
            << std::setw(2) << tmNow.tm_hour
            << std::setw(2) << tmNow.tm_min
            << std::setw(2) << tmNow.tm_sec;

    std::wstring snapDir = core::stripTrailingSlashes(effectiveBackupRoot) + L"\\" + stampSs.str();
    if (std::filesystem::exists(snapDir, ec)) {
        snapDir += L"_" + std::to_wstring(GetTickCount64() % 10000ULL);
    }
    core::EmergencyRegistry::instance().registerMount(
        { core::MountRecord::Type::TEMP_DIR, snapDir, INVALID_HANDLE_VALUE, L"", 0, 0, L"" });
    if (!std::filesystem::create_directories(snapDir, ec) || ec) {
        core::EmergencyRegistry::instance().unregister(snapDir);
        if (outError) *outError = L"Failed creating snapshot folder: " + snapDir;
        return false;
    }

    auto copyArtifact = [&](const std::wstring& src, const std::wstring& dstName, bool required) -> bool {
        if (!std::filesystem::is_regular_file(src, ec) || ec) {
            return !required;
        }
        std::wstring dst = snapDir + L"\\" + dstName;
        if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
            DWORD err = GetLastError();
            if (outError) {
                *outError = L"Failed copying " + dstName + L" (" + core::formatWin32ErrorSummary(err) + L")";
            }
            return false;
        }
        SetFileAttributesW(dst.c_str(), FILE_ATTRIBUTE_NORMAL);
        return true;
    };

    if (!copyArtifact(paths.sysHive, L"SYSTEM", true) || !copyArtifact(paths.sftHive, L"SOFTWARE", true)) {
        std::filesystem::remove_all(snapDir, ec);
        core::EmergencyRegistry::instance().unregister(snapDir);
        return false;
    }
    for (const wchar_t* ext : { L".LOG", L".LOG1", L".LOG2" }) {
        if (!copyArtifact(paths.sysHive + ext, std::wstring(L"SYSTEM") + ext, false) ||
            !copyArtifact(paths.sftHive + ext, std::wstring(L"SOFTWARE") + ext, false)) {
            std::filesystem::remove_all(snapDir, ec);
            core::EmergencyRegistry::instance().unregister(snapDir);
            return false;
        }
    }

    if (std::filesystem::is_regular_file(paths.unattendPath, ec) && !ec) {
        if (!copyArtifact(paths.unattendPath, L"unattend.xml", true)) {
            std::filesystem::remove_all(snapDir, ec);
            core::EmergencyRegistry::instance().unregister(snapDir);
            return false;
        }
        outSnapshot.unattendExisted = true;
    }

    outSnapshot.active = true;
    outSnapshot.backupDir = snapDir;
    LOG_INFO(L"Created offline session hive snapshot at " + snapDir);
    return true;
}

bool OfflineRegistryPatcher::restoreSessionSnapshot(wchar_t targetDriveLetter,
                                                    const SessionHiveSnapshot& snapshot,
                                                    std::wstring* outError)
{
    std::lock_guard<std::recursive_mutex> lk(getHiveOpMutex());
    if (outError) outError->clear();

    if (!snapshot.active || snapshot.backupDir.empty()) {
        if (outError) *outError = L"No active session snapshot to restore.";
        return false;
    }
    if (!core::isAsciiDriveLetter(targetDriveLetter)) {
        if (outError) *outError = L"Invalid target drive letter.";
        return false;
    }

    std::error_code ec;
    // Validate required snapshot artifacts up front BEFORE flushing/unloading or overwriting target hives
    std::wstring snapSys = snapshot.backupDir + L"\\SYSTEM";
    std::wstring snapSft = snapshot.backupDir + L"\\SOFTWARE";
    std::wstring snapUnattend = snapshot.backupDir + L"\\unattend.xml";
    if (!std::filesystem::is_regular_file(snapSys, ec) || ec ||
        !std::filesystem::is_regular_file(snapSft, ec) || ec ||
        (snapshot.unattendExisted && (!std::filesystem::is_regular_file(snapUnattend, ec) || ec))) {
        if (outError) *outError = L"Snapshot backup directory is incomplete or missing required hive files: " + snapshot.backupDir;
        return false;
    }

    OfflineHivePaths paths = buildOfflineHivePaths(targetDriveLetter);
    auto safeFileSize = [](const std::wstring& p) -> uint64_t {
        std::error_code szEc;
        uint64_t sz = static_cast<uint64_t>(std::filesystem::file_size(p, szEc));
        return szEc ? 0ULL : sz;
    };
    uint64_t needTargetBytes = safeFileSize(snapSys) +
                               safeFileSize(snapSft) +
                               safeFileSize(paths.sysHive) +
                               safeFileSize(paths.sftHive) +
                               (8ULL * 1024 * 1024);
    std::wstring targetRoot(1, static_cast<wchar_t>(towupper(static_cast<wint_t>(targetDriveLetter))));
    targetRoot += L":\\";
    if (core::getFreeSpaceBytes(targetRoot) < needTargetBytes) {
        if (outError) *outError = L"Insufficient free space on " + targetRoot + L" to stage atomic hive restore.";
        return false;
    }

    core::acquirePrivileges();
    // Flush & unload any temporarily mounted offline hives before touching files on disk
    core::detail::flushAndUnloadHive(HKEY_LOCAL_MACHINE, getTempSysKey(), 10);
    core::detail::flushAndUnloadHive(HKEY_LOCAL_MACHINE, getTempSftKey(), 10);

    // Stage SYSTEM, SOFTWARE, and pre-restore rollback copies beside targets first
    std::wstring sysStage = paths.sysHive + L".vhdbootmgr_restore_tmp";
    std::wstring sftStage = paths.sftHive + L".vhdbootmgr_restore_tmp";
    std::wstring sysRollback = paths.sysHive + L".vhdbootmgr_prev_tmp";
    std::wstring sftRollback = paths.sftHive + L".vhdbootmgr_prev_tmp";
    bool haveSysRollback = false;
    bool haveSftRollback = false;
    auto cleanupStages = [&]() {
        forceDeleteFile(sysStage);
        forceDeleteFile(sftStage);
        forceDeleteFile(sysRollback);
        forceDeleteFile(sftRollback);
    };
    auto rollbackBothHives = [&]() {
        if (haveSysRollback && std::filesystem::is_regular_file(sysRollback, ec) && !ec) {
            SetFileAttributesW(paths.sysHive.c_str(), FILE_ATTRIBUTE_NORMAL);
            MoveFileExW(sysRollback.c_str(), paths.sysHive.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        }
        if (haveSftRollback && std::filesystem::is_regular_file(sftRollback, ec) && !ec) {
            SetFileAttributesW(paths.sftHive.c_str(), FILE_ATTRIBUTE_NORMAL);
            MoveFileExW(sftRollback.c_str(), paths.sftHive.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        }
    };
    cleanupStages();
    if (!CopyFileW(snapSys.c_str(), sysStage.c_str(), FALSE)) {
        DWORD err = GetLastError();
        cleanupStages();
        if (outError) *outError = L"Failed staging SYSTEM restore (" + core::formatWin32ErrorSummary(err) + L")";
        return false;
    }
    if (!CopyFileW(snapSft.c_str(), sftStage.c_str(), FALSE)) {
        DWORD err = GetLastError();
        cleanupStages();
        if (outError) *outError = L"Failed staging SOFTWARE restore (" + core::formatWin32ErrorSummary(err) + L")";
        return false;
    }
    if (std::filesystem::is_regular_file(paths.sysHive, ec) && !ec) {
        if (!CopyFileW(paths.sysHive.c_str(), sysRollback.c_str(), FALSE)) {
            DWORD err = GetLastError();
            cleanupStages();
            if (outError) *outError = L"Failed staging SYSTEM rollback copy (" + core::formatWin32ErrorSummary(err) + L")";
            return false;
        }
        haveSysRollback = true;
    }
    if (std::filesystem::is_regular_file(paths.sftHive, ec) && !ec) {
        if (!CopyFileW(paths.sftHive.c_str(), sftRollback.c_str(), FALSE)) {
            DWORD err = GetLastError();
            cleanupStages();
            if (outError) *outError = L"Failed staging SOFTWARE rollback copy (" + core::formatWin32ErrorSummary(err) + L")";
            return false;
        }
        haveSftRollback = true;
    }
    SetFileAttributesW(paths.sysHive.c_str(), FILE_ATTRIBUTE_NORMAL);
    SetFileAttributesW(paths.sftHive.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!MoveFileExW(sysStage.c_str(), paths.sysHive.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = GetLastError();
        cleanupStages();
        if (outError) *outError = L"Failed committing SYSTEM hive restore (" + core::formatWin32ErrorSummary(err) + L")";
        return false;
    }
    if (!MoveFileExW(sftStage.c_str(), paths.sftHive.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = GetLastError();
        rollbackBothHives();
        cleanupStages();
        if (outError) *outError = L"Failed committing SOFTWARE hive restore; rolled back SYSTEM (" + core::formatWin32ErrorSummary(err) + L")";
        return false;
    }

    auto restoreFile = [&](const std::wstring& srcName, const std::wstring& dstPath, bool required) -> bool {
        std::wstring src = snapshot.backupDir + L"\\" + srcName;
        if (!std::filesystem::is_regular_file(src, ec) || ec) {
            if (!required) {
                if (!forceDeleteFile(dstPath)) {
                    if (outError) *outError = L"Failed removing post-edit hive log/artifact file: " + dstPath;
                    return false;
                }
                return true;
            }
            if (outError) *outError = L"Missing snapshot file: " + src;
            return false;
        }
        DWORD attrs = GetFileAttributesW(dstPath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            SetFileAttributesW(dstPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        }
        if (!CopyFileW(src.c_str(), dstPath.c_str(), FALSE)) {
            DWORD err = GetLastError();
            if (outError) *outError = L"Failed restoring " + srcName + L" (" + core::formatWin32ErrorSummary(err) + L")";
            return false;
        }
        return true;
    };

    for (const wchar_t* ext : { L".LOG", L".LOG1", L".LOG2" }) {
        if (!restoreFile(std::wstring(L"SYSTEM") + ext, paths.sysHive + ext, false) ||
            !restoreFile(std::wstring(L"SOFTWARE") + ext, paths.sftHive + ext, false)) {
            rollbackBothHives();
            cleanupStages();
            return false;
        }
    }

    if (snapshot.unattendExisted) {
        std::filesystem::create_directories(paths.winDir + L"\\Panther", ec);
        if (!restoreFile(L"unattend.xml", paths.unattendPath, true)) {
            rollbackBothHives();
            cleanupStages();
            return false;
        }
    } else if (!forceDeleteFile(paths.unattendPath)) {
        rollbackBothHives();
        cleanupStages();
        if (outError) *outError = L"Failed removing post-edit unattend.xml at: " + paths.unattendPath;
        return false;
    }

    cleanupStages();
    LOG_INFO(L"Restored offline session hive snapshot from " + snapshot.backupDir);
    return true;
}

} // namespace regoff
