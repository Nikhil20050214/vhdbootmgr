#include "disk/disk_mgr.hpp"
#include "bcd/bcd_mgr.hpp"
#include "os/reg_off.hpp"
#include "core/guards.hpp"
#include "core/logger.hpp"
#include "core/proc.hpp"
#include "core/sysinfo.hpp"
#include "core/utils.hpp"

#include <windows.h>
#include <virtdisk.h>
#include <winver.h>
#include <winioctl.h>
#include <cstddef>
#include <functional>
#include <sstream>
#include <iomanip>
#include <filesystem>
#include <algorithm>
#include <regex>
#include <chrono>
#include <ctime>
#include <utility>
#include <cwctype>
#include <cwchar>

namespace disk {

constexpr GUID kGptLdmMetaGuid = {
    0x5808c8aa, 0x7e8f, 0x42e0, { 0x85, 0xd2, 0xe1, 0xe9, 0x04, 0x34, 0xcf, 0xb3 }
};
constexpr GUID kGptLdmDataGuid = {
    0xaf9b60a0, 0x1431, 0x4f62, { 0xbc, 0x68, 0x33, 0x11, 0x71, 0x4a, 0x69, 0xad }
};

using core::extractProcessDetail;

static std::wstring formatCurrentTimestampCompact() {
    auto now = std::chrono::system_clock::now();
    auto tt = std::chrono::system_clock::to_time_t(now);
    std::tm tmNow = {};
    localtime_s(&tmNow, &tt);
    std::wstringstream ss;
    ss << std::setfill(L'0')
       << std::setw(4) << (tmNow.tm_year + 1900)
       << std::setw(2) << (tmNow.tm_mon + 1)
       << std::setw(2) << tmNow.tm_mday << L"_"
       << std::setw(2) << tmNow.tm_hour
       << std::setw(2) << tmNow.tm_min
       << std::setw(2) << tmNow.tm_sec;
    return ss.str();
}

static bool isFileSharingLocked(const std::wstring& filePath) {
    HANDLE hProbe = CreateFileW(filePath.c_str(), GENERIC_READ, 0, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hProbe != INVALID_HANDLE_VALUE) {
        CloseHandle(hProbe);
        return false;
    }
    return GetLastError() == ERROR_SHARING_VIOLATION;
}

static bool isTargetWindows7OrOlder(const std::wstring& winDir) {
    uint32_t maj = 0, min = 0, bld = 0;
    return readPeFileVersion(winDir + L"\\System32\\ntoskrnl.exe", maj, min, bld) &&
           (maj < 6 || (maj == 6 && min <= 1));
}

static const PhysicalDiskInfo* findDiskByNumber(const std::vector<PhysicalDiskInfo>& disks,
                                                uint32_t diskNumber) {
    for (const auto& d : disks) {
        if (d.diskNumber == diskNumber) return &d;
    }
    return nullptr;
}

static const PartitionInfo* findPartitionByNumber(const PhysicalDiskInfo& disk,
                                                  uint32_t partNumber) {
    for (const auto& p : disk.partitions) {
        if (p.partitionNumber == partNumber) return &p;
    }
    return nullptr;
}

static wchar_t findCurrentDriveLetterForDiskPartition(uint32_t diskNumber, uint32_t partNumber) {
    if (partNumber == 0) return 0;
    DWORD driveMask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((driveMask & (1u << i)) == 0) continue;
        wchar_t letter = static_cast<wchar_t>(L'A' + i);
        std::wstring devPath = L"\\\\.\\" + std::wstring(1, letter) + L":";
        HANDLE hVol = CreateFileW(devPath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
        if (hVol == INVALID_HANDLE_VALUE) continue;
        STORAGE_DEVICE_NUMBER sdn = {};
        DWORD bytesRet = 0;
        BOOL ok = DeviceIoControl(hVol, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0,
                                  &sdn, sizeof(sdn), &bytesRet, nullptr);
        CloseHandle(hVol);
        if (ok && sdn.DeviceType == FILE_DEVICE_DISK &&
            sdn.DeviceNumber == diskNumber &&
            sdn.PartitionNumber == partNumber) {
            return letter;
        }
    }
    return 0;
}

static core::ProcessResult assignDriveLetterByDiskpart(uint32_t diskNumber,
                                                     uint32_t partNumber,
                                                     wchar_t letter,
                                                     const wchar_t* tag) {
    std::wstringstream script;
    script << L"select disk " << diskNumber << L"\n";
    script << L"online disk noerr\n";
    script << L"attributes disk clear readonly noerr\n";
    script << L"select partition " << partNumber << L"\n";
    script << L"attributes volume clear readonly noerr\n";
    script << L"attributes volume clear nodefaultdriveletter noerr\n";
    script << L"assign letter=" << letter << L"\n";
    script << L"exit\n";
    return core::runDiskpartScript(script.str(), tag);
}

std::wstring PhysicalDiskInfo::getBusTypeString() const {
    switch (busType) {
    case BusType::NVME:    return L"NVMe";
    case BusType::SATA:    return L"SATA";
    case BusType::USB:     return L"USB";
    case BusType::SCSI:    return L"SCSI";
    case BusType::VIRTUAL: return L"Virtual";
    case BusType::OTHER:   return L"Other";
    default:               return L"Unknown";
    }
}

std::wstring PhysicalDiskInfo::getPartStyleString() const {
    switch (partStyle) {
    case PartitionStyle::GPT: return L"GPT";
    case PartitionStyle::MBR: return L"MBR";
    default:                  return L"RAW / None";
    }
}

std::wstring PhysicalDiskInfo::getFormattedSize() const {
    return core::formatBytes(sizeBytes);
}

static BusType mapStorageBusType(STORAGE_BUS_TYPE sbt) {
    switch (sbt) {
    case BusTypeNvme:      return BusType::NVME;
    case BusTypeSata:      return BusType::SATA;
    case BusTypeUsb:       return BusType::USB;
    case BusTypeScsi:      return BusType::SCSI;
    case BusTypeVirtual:
    case BusTypeFileBackedVirtual: return BusType::VIRTUAL;
    default:
        return BusType::OTHER;
    }
}

// Clean string helper (trims trailing spaces/nulls)
static std::wstring cleanString(const std::string& str) {
    size_t first = str.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return L"";
    size_t last = str.find_last_not_of(" \t\r\n");
    std::string trimmed = str.substr(first, (last - first + 1));
    DWORD sysAcp = 1252;
    GetLocaleInfoW(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                   reinterpret_cast<LPWSTR>(&sysAcp), sizeof(sysAcp) / sizeof(wchar_t));
    UINT cp = (sysAcp != 0 && sysAcp != CP_UTF8) ? sysAcp : CP_ACP;
    int req = MultiByteToWideChar(cp, 0, trimmed.c_str(), -1, nullptr, 0);
    if (req <= 1) return L"";
    std::wstring out(static_cast<size_t>(req - 1), 0);
    MultiByteToWideChar(cp, 0, trimmed.c_str(), -1, &out[0], req);
    return out;
}

std::wstring sanitizeVolumeLabel(const std::wstring& rawLabel, const std::wstring& fallback, size_t maxLen) {
    size_t cap = (maxLen > 0) ? (std::min)(maxLen, static_cast<size_t>(32)) : static_cast<size_t>(32);
    std::wstring out;
    out.reserve(rawLabel.size());
    for (wchar_t ch : rawLabel) {
        if (ch < 0x20 || ch == L'"' || ch == L'/' || ch == L'\\' ||
            ch == L'*' || ch == L'?' || ch == L'<' || ch == L'>' ||
            ch == L'|' || ch == L':') {
            continue;
        }
        out.push_back(ch);
    }
    out = core::trim(out);
    if (out.size() > cap) {
        size_t cut = cap;
        if (cut > 0 && IS_HIGH_SURROGATE(out[cut - 1])) {
            --cut;
        }
        out.resize(cut);
        out = core::trim(out);
    }
    // FAT32 labels have a strict 11-byte ANSI/OEM cap in the directory entry (DBCS chars take 2 bytes).
    if (cap <= 11 && !out.empty()) {
        while (!out.empty()) {
            int bytes = WideCharToMultiByte(CP_ACP, 0, out.c_str(), static_cast<int>(out.size()),
                                            nullptr, 0, nullptr, nullptr);
            if (bytes > 0 && static_cast<size_t>(bytes) <= cap) break;
            if (out.size() >= 2 && IS_LOW_SURROGATE(out.back()) && IS_HIGH_SURROGATE(out[out.size() - 2])) {
                out.resize(out.size() - 2);
            } else {
                out.pop_back();
            }
        }
        out = core::trim(out);
    }
    if (out.empty()) {
        out = fallback;
        if (out.size() > cap) {
            out.resize(cap);
            out = core::trim(out);
        }
    }
    return out;
}

bool isSafeEspForWipe(const PartitionInfo& part, std::wstring* outReason) {
    if (!part.isEsp) {
        if (outReason) {
            *outReason = L"Partition " + std::to_wstring(part.partitionNumber) +
                         L" is NOT an EFI System Partition (ESP). Operation permanently aborted to prevent data loss.";
        }
        return false;
    }
    constexpr uint64_t MAX_ESP_SIZE_BYTES = 1024ULL * 1024 * 1024; // 1 GB
    if (part.partitionLength > MAX_ESP_SIZE_BYTES) {
        if (outReason) {
            *outReason = L"Partition size (" + core::formatBytes(part.partitionLength) +
                         L") exceeds the maximum safe ESP size of 1 GB. Operation aborted to protect user data.";
        }
        return false;
    }
    return true;
}

struct VolumeDiskExtentSpan {
    DWORD diskNumber = 0;
    uint64_t startingOffset = 0;
    uint64_t extentLength = 0;
};

static bool getVolumeDiskExtentsWithSpans(HANDLE hVol,
                                          std::vector<VolumeDiskExtentSpan>& outExtents)
{
    if (hVol == INVALID_HANDLE_VALUE) return false;
    std::vector<BYTE> buf(sizeof(VOLUME_DISK_EXTENTS) + 15 * sizeof(DISK_EXTENT), 0);
    DWORD bytesRet = 0;
    BOOL ok = FALSE;
    for (int attempt = 0; attempt < 5; ++attempt) {
        ok = DeviceIoControl(hVol,
                             IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                             nullptr, 0,
                             buf.data(), static_cast<DWORD>(buf.size()),
                             &bytesRet, nullptr);
        if (ok || GetLastError() != ERROR_MORE_DATA) {
            break;
        }
        buf.resize(buf.size() * 2, 0);
    }
    if (!ok || bytesRet < sizeof(VOLUME_DISK_EXTENTS)) return false;

    const size_t safeBytes = (std::min)(static_cast<size_t>(bytesRet), buf.size());
    const auto* ext = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(buf.data());
    const size_t availExtents = (safeBytes - offsetof(VOLUME_DISK_EXTENTS, Extents)) / sizeof(DISK_EXTENT);
    const DWORD safeCount = static_cast<DWORD>((std::min)(static_cast<size_t>(ext->NumberOfDiskExtents), availExtents));
    if (safeCount == 0) return false;

    for (DWORD e = 0; e < safeCount; ++e) {
        uint64_t startOff = (ext->Extents[e].StartingOffset.QuadPart >= 0)
            ? static_cast<uint64_t>(ext->Extents[e].StartingOffset.QuadPart)
            : 0ULL;
        uint64_t lenBytes = (ext->Extents[e].ExtentLength.QuadPart >= 0)
            ? static_cast<uint64_t>(ext->Extents[e].ExtentLength.QuadPart)
            : 0ULL;
        outExtents.push_back({ext->Extents[e].DiskNumber, startOff, lenBytes});
    }
    return true;
}

static bool getVolumeDiskExtentsWithOffsets(HANDLE hVol,
                                            std::vector<std::pair<DWORD, uint64_t>>& outExtents)
{
    std::vector<VolumeDiskExtentSpan> spans;
    if (!getVolumeDiskExtentsWithSpans(hVol, spans)) return false;
    for (const auto& sp : spans) {
        outExtents.emplace_back(sp.diskNumber, sp.startingOffset);
    }
    return !outExtents.empty();
}

static bool getVolumeDiskExtents(HANDLE hVol,
                                 std::vector<DWORD>& outDiskNumbers,
                                 uint64_t* outFirstStartOffset = nullptr)
{
    std::vector<VolumeDiskExtentSpan> extents;
    if (!getVolumeDiskExtentsWithSpans(hVol, extents) || extents.empty()) {
        return false;
    }
    if (outFirstStartOffset) {
        *outFirstStartOffset = extents[0].startingOffset;
    }
    for (const auto& ex : extents) {
        outDiskNumbers.push_back(ex.diskNumber);
    }
    return true;
}

static bool resolvePathToVolumeGuidAndLetter(const std::wstring& path,
                                             std::wstring* outVolGuid,
                                             wchar_t* outDriveLetter,
                                             std::wstring* outOpenTarget,
                                             std::wstring* outFallbackOpenTarget = nullptr)
{
    if (outVolGuid) outVolGuid->clear();
    if (outDriveLetter) *outDriveLetter = 0;
    if (outOpenTarget) outOpenTarget->clear();
    if (outFallbackOpenTarget) outFallbackOpenTarget->clear();

    std::wstring clean = core::normalizeDriveRootInput(core::stripQuotesAndTrim(path));
    if (clean.empty()) return false;

    // Never resolve UNC network paths (including \\?\UNC\ and //?/UNC/); allow local \\?\ and \\.\ namespaces
    if (core::startsWithIgnoreCase(clean, L"\\\\?\\UNC\\") ||
        core::startsWithIgnoreCase(clean, L"//?/UNC/")) {
        return false;
    }
    auto hasWin32DevicePrefix = [](const std::wstring& s) {
        return s.rfind(L"\\\\?\\", 0) == 0 || s.rfind(L"\\\\.\\", 0) == 0;
    };
    if (clean.size() >= 2 && (clean[0] == L'\\' || clean[0] == L'/') &&
        (clean[1] == L'\\' || clean[1] == L'/') && !hasWin32DevicePrefix(clean)) {
        return false;
    }

    auto resolveMountedLetterFromVolGuid = [](const std::wstring& guidWithSlash) -> wchar_t {
        for (const auto& mp : core::getVolumeMountPaths(guidWithSlash)) {
            if (mp.size() == 3 && core::isAsciiDriveLetter(mp[0]) && mp[1] == L':' &&
                (mp[2] == L'\\' || mp[2] == L'/')) {
                return static_cast<wchar_t>(towupper(static_cast<wint_t>(mp[0])));
            }
        }
        return 0;
    };

    // Handle direct \\?\Volume{...} paths (including unmounted volumes with no drive letter)
    if (core::startsWithIgnoreCase(clean, L"\\\\?\\Volume{")) {
        size_t closeBrace = clean.find(L'}', 10);
        if (closeBrace != std::wstring::npos) {
            std::wstring guidOpen = clean.substr(0, closeBrace + 1);
            std::wstring guidSlash = guidOpen + L"\\";
            if (outOpenTarget) *outOpenTarget = guidOpen;
            if (outVolGuid) *outVolGuid = guidSlash;
            if (outDriveLetter) *outDriveLetter = resolveMountedLetterFromVolGuid(guidSlash);
            return true;
        }
    }

    std::wstring probe = clean;
    bool foundExisting = false;
    std::error_code ec;
    if (std::filesystem::exists(probe, ec) && !ec) {
        foundExisting = true;
    } else {
        std::filesystem::path walk(clean);
        while (!walk.empty()) {
            std::wstring ws = walk.wstring();
            if (ws == L"\\\\" || ws == L"//") break;
            if (std::filesystem::exists(walk, ec) && !ec) {
                probe = ws;
                foundExisting = true;
                break;
            }
            std::filesystem::path parent = walk.parent_path();
            if (parent == walk) break;
            walk = std::move(parent);
        }
    }

    bool hasDrivePrefix = (clean.size() >= 2 && core::isAsciiDriveLetter(clean[0]) && clean[1] == L':');
    if (!foundExisting && !hasDrivePrefix && !hasWin32DevicePrefix(clean)) {
        return false;
    }

    // Resolve existing path/ancestor via GetFinalPathNameByHandleW(VOLUME_NAME_GUID) so SUBST drives,
    // junctions, symlinks, and NTFS folder mount points map straight to their underlying volume.
    if (foundExisting) {
        core::ErrorModeGuard errGuard;
        HANDLE hItem = CreateFileW(probe.c_str(), 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (hItem != INVALID_HANDLE_VALUE) {
            core::HandleGuard itemGuard(hItem);
            DWORD needed = GetFinalPathNameByHandleW(hItem, nullptr, 0, VOLUME_NAME_GUID);
            if (needed > 0) {
                std::vector<wchar_t> buf(static_cast<size_t>(needed) + 2, L'\0');
                DWORD len = GetFinalPathNameByHandleW(hItem, buf.data(), needed + 1, VOLUME_NAME_GUID);
                if (len > 0 && len < buf.size()) {
                    std::wstring guidPath(buf.data(), len);
                    if (core::startsWithIgnoreCase(guidPath, L"\\\\?\\Volume{")) {
                        size_t closeBrace = guidPath.find(L'}', 10);
                        if (closeBrace != std::wstring::npos) {
                            std::wstring guidOpen = guidPath.substr(0, closeBrace + 1);
                            std::wstring guidSlash = guidOpen + L"\\";
                            if (outOpenTarget) *outOpenTarget = guidOpen;
                            if (outVolGuid) *outVolGuid = guidSlash;
                            if (outDriveLetter) *outDriveLetter = resolveMountedLetterFromVolGuid(guidSlash);
                            return true;
                        }
                    }
                }
            }
        }
    }

    // Fallback: unwind SUBST / DosDevice symlinks (\??\X:\...) before volume mount lookup
    std::wstring resolvedProbe = probe;
    for (int hop = 0; hop < 8; ++hop) {
        if (resolvedProbe.size() >= 2 && core::isAsciiDriveLetter(resolvedProbe[0]) && resolvedProbe[1] == L':') {
            wchar_t drv[3] = { static_cast<wchar_t>(towupper(static_cast<wint_t>(resolvedProbe[0]))), L':', L'\0' };
            std::wstring dosTarget = core::queryDosDeviceDynamic(drv);
            if (core::startsWithIgnoreCase(dosTarget, L"\\??\\") && dosTarget.size() >= 6) {
                std::wstring sub = dosTarget.substr(4);
                if (core::startsWithIgnoreCase(sub, L"UNC\\")) {
                    return false;
                }
                if (sub.size() >= 2 && core::isAsciiDriveLetter(sub[0]) && sub[1] == L':') {
                    resolvedProbe = sub + resolvedProbe.substr(2);
                    continue;
                }
            }
        }
        break;
    }

    wchar_t mountRoot[MAX_PATH] = {};
    if (!GetVolumePathNameW(resolvedProbe.c_str(), mountRoot, MAX_PATH)) {
        if (resolvedProbe.size() >= 2 && core::isAsciiDriveLetter(resolvedProbe[0]) && resolvedProbe[1] == L':') {
            mountRoot[0] = static_cast<wchar_t>(towupper(static_cast<wint_t>(resolvedProbe[0])));
            mountRoot[1] = L':';
            mountRoot[2] = L'\\';
            mountRoot[3] = L'\0';
        } else {
            return false;
        }
    }

    std::wstring rootSlash = core::ensureTrailingBackslash(mountRoot);
    UINT drvType = GetDriveTypeW(rootSlash.c_str());
    if (drvType == DRIVE_REMOTE || drvType == DRIVE_NO_ROOT_DIR) {
        return false;
    }

    wchar_t volName[128] = {};
    std::wstring drvOpen;
    if (rootSlash.size() >= 2 && core::isAsciiDriveLetter(rootSlash[0]) && rootSlash[1] == L':') {
        wchar_t upL = static_cast<wchar_t>(towupper(static_cast<wint_t>(rootSlash[0])));
        if (outDriveLetter) *outDriveLetter = upL;
        drvOpen = L"\\\\.\\" + std::wstring(1, upL) + L":";
    }
    if (GetVolumeNameForVolumeMountPointW(rootSlash.c_str(), volName, static_cast<DWORD>(ARRAYSIZE(volName)))) {
        std::wstring guidSlash = core::ensureTrailingBackslash(volName);
        if (outVolGuid) *outVolGuid = guidSlash;
        if (outOpenTarget) *outOpenTarget = core::stripTrailingSlashes(guidSlash);
        if (outFallbackOpenTarget) *outFallbackOpenTarget = drvOpen;
    } else if (!drvOpen.empty()) {
        if (outOpenTarget) *outOpenTarget = drvOpen;
    } else {
        return false;
    }
    return true;
}

static void collectHostVhdDiskNumbers(HANDLE hVol,
                                      std::vector<DWORD>& outDiskNumbers,
                                      GET_STORAGE_DEPENDENCY_FLAG flags = GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES);

std::vector<uint32_t> getPhysicalDiskNumbersForPath(const std::wstring& path) {
    std::vector<uint32_t> result;
    std::wstring openTarget;
    std::wstring fallbackTarget;
    if (!resolvePathToVolumeGuidAndLetter(path, nullptr, nullptr, &openTarget, &fallbackTarget)) {
        return result;
    }

    auto queryExtentsForTarget = [&](const std::wstring& volTarget) -> bool {
        if (volTarget.empty()) return false;
        core::ErrorModeGuard errGuard;
        HANDLE hVol = CreateFileW(volTarget.c_str(), 0,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
        if (hVol == INVALID_HANDLE_VALUE) return false;
        core::HandleGuard volGuard(hVol);

        std::vector<DWORD> dwords;
        if (!getVolumeDiskExtents(hVol, dwords)) {
            // Virtual CD/ISO drives (DRIVE_CDROM) return ERROR_INVALID_FUNCTION for DISK_EXTENTS;
            // unwrap the backing .iso host physical disk via GetStorageDependencyInformation.
            collectHostVhdDiskNumbers(hVol, dwords, GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES);
            if (dwords.empty()) {
                const auto diskDepFlags = static_cast<GET_STORAGE_DEPENDENCY_FLAG>(
                    GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES | GET_STORAGE_DEPENDENCY_FLAG_DISK_HANDLE);
                collectHostVhdDiskNumbers(hVol, dwords, diskDepFlags);
            }
            if (dwords.empty()) return false;
        }
        for (DWORD dn : dwords) {
            uint32_t u = static_cast<uint32_t>(dn);
            if (std::find(result.begin(), result.end(), u) == result.end()) {
                result.push_back(u);
            }
        }
        return !result.empty();
    };

    if (!queryExtentsForTarget(openTarget) && !fallbackTarget.empty()) {
        queryExtentsForTarget(fallbackTarget);
    }
    return result;
}

static std::wstring normalizeVhdHostOpenPath(const std::wstring& rawHost) {
    std::wstring raw = core::trim(rawHost);
    if (raw.empty()) return {};
    std::wstring host = raw;
    while (!host.empty() && host.back() == L'\\') host.pop_back();
    if (host.size() == 2 && core::isAsciiDriveLetter(host[0]) && host[1] == L':') {
        wchar_t up = static_cast<wchar_t>(towupper(static_cast<wint_t>(host[0])));
        return L"\\\\.\\" + std::wstring(1, up) + L":";
    }
    if (core::startsWithIgnoreCase(host, L"\\Device\\")) {
        return L"\\\\?\\GLOBALROOT" + host;
    }
    if (!core::startsWithIgnoreCase(host, L"\\\\?\\Volume{")) {
        wchar_t volGuid[128] = {};
        std::wstring mountSlash = core::ensureTrailingBackslash(raw);
        if (!mountSlash.empty() &&
            GetVolumeNameForVolumeMountPointW(mountSlash.c_str(), volGuid, ARRAYSIZE(volGuid))) {
            return core::stripTrailingSlashes(volGuid);
        }
    }
    return host;
}

static bool collectStorageDependencyHostNames(HANDLE hTarget,
                                              GET_STORAGE_DEPENDENCY_FLAG flags,
                                              std::vector<std::wstring>& outHosts) {
    outHosts.clear();
    if (hTarget == INVALID_HANDLE_VALUE) return false;

    std::vector<BYTE> sdiBuf(sizeof(STORAGE_DEPENDENCY_INFO), 0);
    auto* pSdi = reinterpret_cast<STORAGE_DEPENDENCY_INFO*>(sdiBuf.data());
    pSdi->Version = STORAGE_DEPENDENCY_INFO_VERSION_2;
    ULONG sz = static_cast<ULONG>(sdiBuf.size());
    DWORD ret = GetStorageDependencyInformation(hTarget, flags, sz, pSdi, &sz);
    if (ret == ERROR_INSUFFICIENT_BUFFER && sz > sizeof(STORAGE_DEPENDENCY_INFO)) {
        sdiBuf.assign(sz, 0);
        pSdi = reinterpret_cast<STORAGE_DEPENDENCY_INFO*>(sdiBuf.data());
        pSdi->Version = STORAGE_DEPENDENCY_INFO_VERSION_2;
        ret = GetStorageDependencyInformation(hTarget, flags, sz, pSdi, &sz);
    }
    if (ret != ERROR_SUCCESS || sdiBuf.size() < sizeof(STORAGE_DEPENDENCY_INFO)) {
        return false;
    }
    const size_t availEntries = 1 + (sdiBuf.size() - sizeof(STORAGE_DEPENDENCY_INFO)) / sizeof(STORAGE_DEPENDENCY_INFO_TYPE_2);
    const ULONG safeEntries = static_cast<ULONG>((std::min)(static_cast<size_t>(pSdi->NumberEntries), availEntries));
    for (ULONG i = 0; i < safeEntries; ++i) {
        const auto& dep = pSdi->Version2Entries[i];
        if (dep.HostVolumeName && dep.HostVolumeName[0] != L'\0') {
            outHosts.push_back(dep.HostVolumeName);
        }
    }
    return !outHosts.empty();
}

static void collectHostVhdDiskNumbers(HANDLE hVol,
                                      std::vector<DWORD>& outDiskNumbers,
                                      GET_STORAGE_DEPENDENCY_FLAG flags) {
    std::vector<std::wstring> hosts;
    if (!collectStorageDependencyHostNames(hVol, flags, hosts)) return;
    for (const auto& rawHost : hosts) {
        std::wstring hostVol = normalizeVhdHostOpenPath(rawHost);
        if (hostVol.empty()) continue;
        HANDLE hHost = CreateFileW(hostVol.c_str(), 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
        if (hHost != INVALID_HANDLE_VALUE) {
            getVolumeDiskExtents(hHost, outDiskNumbers);
            CloseHandle(hHost);
        }
    }
}

static std::vector<DWORD> collectSystemDiskNumbers(wchar_t& outSysLetter) {
    outSysLetter = 0;
    std::vector<DWORD> systemDiskNumbers;
    wchar_t winDir[MAX_PATH] = {};
    if (GetWindowsDirectoryW(winDir, MAX_PATH) > 0 && iswalpha(winDir[0])) {
        outSysLetter = static_cast<wchar_t>(towupper(winDir[0]));
        std::wstring volPath = L"\\\\.\\" + std::wstring(1, outSysLetter) + L":";
        HANDLE hVol = CreateFileW(volPath.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
        if (hVol == INVALID_HANDLE_VALUE) {
            hVol = CreateFileW(volPath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        }
        if (hVol != INVALID_HANDLE_VALUE) {
            getVolumeDiskExtents(hVol, systemDiskNumbers);
            collectHostVhdDiskNumbers(hVol, systemDiskNumbers);
            CloseHandle(hVol);
        }
    }
    return systemDiskNumbers;
}

static bool readPhysicalDriveLayout(HANDLE hDisk, std::vector<BYTE>& outBuf, DWORD& outBytes) {
    outBytes = 0;
    outBuf.assign(16384, 0);
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (DeviceIoControl(hDisk, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, nullptr, 0,
                            outBuf.data(), static_cast<DWORD>(outBuf.size()),
                            &outBytes, nullptr)) {
            return true;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            return false;
        }
        outBuf.resize(outBuf.size() * 2, 0);
    }
    return false;
}

static std::vector<uint32_t> collectWinPeBootMediaDiskNumbers() {
    std::vector<uint32_t> bootDisks;
    if (!core::isWinPeEnvironment()) return bootDisks;

    auto pushDiskUnique = [&](uint32_t d) {
        if (d != UINT32_MAX && std::find(bootDisks.begin(), bootDisks.end(), d) == bootDisks.end()) {
            bootDisks.push_back(d);
        }
    };
    auto addDisksForPath = [&](const std::wstring& p) {
        if (p.empty() || core::isWinPeRamdiskPath(p)) return;
        for (uint32_t d : getPhysicalDiskNumbersForPath(p)) {
            pushDiskUnique(d);
        }
    };
    auto resolveNtDeviceToDisks = [&](const std::wstring& rawDev, std::vector<uint32_t>& outTarget) {
        auto pushLocal = [&](uint32_t d) {
            if (d != UINT32_MAX && std::find(outTarget.begin(), outTarget.end(), d) == outTarget.end()) {
                outTarget.push_back(d);
            }
        };
        std::wstring src = core::stripTrailingSlashes(core::stripQuotesAndTrim(rawDev));
        if (src.empty()) return;
        if (src.size() >= 2 && core::isAsciiDriveLetter(src[0]) && src[1] == L':') {
            std::wstring p = std::wstring(1, src[0]) + L":\\";
            if (!core::isWinPeRamdiskPath(p)) {
                for (uint32_t d : getPhysicalDiskNumbersForPath(p)) pushLocal(d);
            }
            return;
        }
        std::wstring vol = core::findVolumeGuidByDosTarget(src);
        if (!vol.empty()) {
            if (!core::isWinPeRamdiskPath(vol)) {
                for (uint32_t d : getPhysicalDiskNumbersForPath(vol)) pushLocal(d);
            }
            return;
        }
        std::wstring low = core::toLower(src);
        size_t hvPos = low.find(L"\\device\\harddiskvolume");
        if (hvPos != std::wstring::npos) {
            const wchar_t* vDigits = low.c_str() + hvPos + 22;
            if (iswdigit(static_cast<wint_t>(vDigits[0]))) {
                wchar_t* endPtr = nullptr;
                unsigned long vn = std::wcstoul(vDigits, &endPtr, 10);
                if (endPtr != vDigits) {
                    std::wstring globalVol = L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolume" + std::to_wstring(vn);
                    HANDLE hVol = CreateFileW(globalVol.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                              nullptr, OPEN_EXISTING, 0, nullptr);
                    if (hVol != INVALID_HANDLE_VALUE) {
                        std::vector<DWORD> extDisks;
                        getVolumeDiskExtents(hVol, extDisks);
                        CloseHandle(hVol);
                        for (DWORD d : extDisks) pushLocal(static_cast<uint32_t>(d));
                        if (!extDisks.empty()) return;
                    }
                }
            }
        }
        size_t hdPos = low.find(L"\\device\\harddisk");
        if (hdPos != std::wstring::npos && hvPos != hdPos) {
            const wchar_t* digits = low.c_str() + hdPos + 16;
            if (iswdigit(static_cast<wint_t>(digits[0]))) {
                wchar_t* endPtr = nullptr;
                unsigned long dn = std::wcstoul(digits, &endPtr, 10);
                if (endPtr != digits) pushLocal(static_cast<uint32_t>(dn));
            }
        }
        if (low.find(L"ramdisk(") == std::wstring::npos &&
            (low.find(L"multi(") != std::wstring::npos || low.find(L"scsi(") != std::wstring::npos)) {
            size_t rdPos = low.find(L"rdisk(");
            if (rdPos != std::wstring::npos) {
                const wchar_t* digits = low.c_str() + rdPos + 6;
                if (iswdigit(static_cast<wint_t>(digits[0]))) {
                    wchar_t* endPtr = nullptr;
                    unsigned long dn = std::wcstoul(digits, &endPtr, 10);
                    if (endPtr != digits) pushLocal(static_cast<uint32_t>(dn));
                }
            }
        }
    };

    auto isPhysicalDiskUsbBus = [](uint32_t diskNumber) -> bool {
        std::wstring diskPath = L"\\\\.\\PhysicalDrive" + std::to_wstring(diskNumber);
        HANDLE hDisk = CreateFileW(diskPath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
        if (hDisk == INVALID_HANDLE_VALUE) return false;
        STORAGE_PROPERTY_QUERY query = {};
        query.PropertyId = StorageDeviceProperty;
        query.QueryType = PropertyStandardQuery;
        BYTE buf[512] = {};
        DWORD ret = 0;
        bool isUsb = false;
        if (DeviceIoControl(hDisk, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                            buf, sizeof(buf), &ret, nullptr) &&
            ret >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
            const auto* desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(buf);
            isUsb = (desc->BusType == BusTypeUsb);
        }
        CloseHandle(hDisk);
        return isUsb;
    };

    std::vector<std::wstring> candidateVolRoots;
    {
        wchar_t volName[MAX_PATH] = {};
        HANDLE hFindVol = FindFirstVolumeW(volName, ARRAYSIZE(volName));
        if (hFindVol != INVALID_HANDLE_VALUE) {
            do {
                candidateVolRoots.emplace_back(core::ensureTrailingBackslash(volName));
            } while (FindNextVolumeW(hFindVol, volName, ARRAYSIZE(volName)));
            FindVolumeClose(hFindVol);
        }
        DWORD drives = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if (!(drives & (1u << i))) continue;
            wchar_t root[4] = { static_cast<wchar_t>(L'A' + i), L':', L'\\', 0 };
            candidateVolRoots.emplace_back(root);
        }
    }

    std::vector<uint32_t> internalFixedOsDisks;
    std::vector<uint32_t> explicitExternalMediaDisks;
    std::vector<std::wstring> wimWithBcdRoots;
    std::vector<std::wstring> wimDiskRoots;
    std::vector<std::wstring> winreRoots;
    std::vector<std::pair<uint32_t, std::wstring>> efiLoaderDisks;
    std::error_code ec;
    for (const auto& root : candidateVolRoots) {
        if (root.empty() || core::isWinPeRamdiskPath(root)) continue;
        UINT dt = GetDriveTypeW(root.c_str());
        if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE && dt != DRIVE_CDROM) continue;

        bool hasDesktopOs = (dt == DRIVE_FIXED) &&
            ((std::filesystem::is_regular_file(root + L"Windows\\System32\\ntoskrnl.exe", ec) && !ec) ||
             core::isBitLockerProtected(root));
        if (hasDesktopOs) {
            for (uint32_t d : getPhysicalDiskNumbersForPath(root)) {
                if (!isPhysicalDiskUsbBus(d) &&
                    std::find(internalFixedOsDisks.begin(), internalFixedOsDisks.end(), d) == internalFixedOsDisks.end()) {
                    internalFixedOsDisks.push_back(d);
                }
            }
        }

        std::wstring wimPath = root + L"sources\\boot.wim";
        bool hasBootWim = std::filesystem::is_regular_file(wimPath, ec) && !ec;
        bool hasBcd = (std::filesystem::is_regular_file(root + L"EFI\\Microsoft\\Boot\\BCD", ec) && !ec) ||
                      (std::filesystem::is_regular_file(root + L"Boot\\BCD", ec) && !ec);
        if (hasBootWim) {
            for (uint32_t d : getPhysicalDiskNumbersForPath(wimPath)) {
                if (std::find(explicitExternalMediaDisks.begin(), explicitExternalMediaDisks.end(), d) == explicitExternalMediaDisks.end()) {
                    explicitExternalMediaDisks.push_back(d);
                }
            }
        }
        if (hasBootWim && hasBcd) {
            wimWithBcdRoots.push_back(wimPath);
        } else if (hasBootWim) {
            wimDiskRoots.push_back(wimPath);
        }

        if (std::filesystem::is_regular_file(root + L"Recovery\\WindowsRE\\Winre.wim", ec) && !ec) {
            winreRoots.push_back(root + L"Recovery\\WindowsRE\\Winre.wim");
        }

        bool hasUefiFallback =
            (std::filesystem::is_regular_file(root + L"EFI\\Boot\\bootx64.efi", ec) && !ec) ||
            (std::filesystem::is_regular_file(root + L"EFI\\Boot\\bootaa64.efi", ec) && !ec) ||
            (std::filesystem::is_regular_file(root + L"EFI\\Boot\\bootia32.efi", ec) && !ec) ||
            (std::filesystem::is_regular_file(root + L"EFI\\Boot\\grubx64.efi", ec) && !ec);
        if (hasBcd || hasUefiFallback) {
            for (uint32_t d : getPhysicalDiskNumbersForPath(root)) {
                efiLoaderDisks.emplace_back(d, root);
            }
        }

        if (dt == DRIVE_REMOVABLE || dt == DRIVE_FIXED) {
            wchar_t labelBuf[64] = {};
            GetVolumeInformationW(root.c_str(), labelBuf, ARRAYSIZE(labelBuf), nullptr, nullptr, nullptr, nullptr, 0);
            if (core::equalsIgnoreCase(labelBuf, L"VTOYEFI") ||
                (std::filesystem::is_directory(root + L"ventoy", ec) && !ec)) {
                addDisksForPath(root);
                for (uint32_t d : getPhysicalDiskNumbersForPath(root)) {
                    if (std::find(explicitExternalMediaDisks.begin(), explicitExternalMediaDisks.end(), d) == explicitExternalMediaDisks.end()) {
                        explicitExternalMediaDisks.push_back(d);
                    }
                }
            }
        }
    }

    auto isInternalDesktopOsDisk = [&](uint32_t d) {
        return std::find(internalFixedOsDisks.begin(), internalFixedOsDisks.end(), d) != internalFixedOsDisks.end();
    };
    auto hasExternalMediaMarker = [&](uint32_t d) {
        return std::find(explicitExternalMediaDisks.begin(), explicitExternalMediaDisks.end(), d) != explicitExternalMediaDisks.end();
    };

    std::wstring startOptsLower;
    std::vector<uint32_t> peBootSourceDisks;
    HKEY hCtrl = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control", 0, KEY_READ, &hCtrl) == ERROR_SUCCESS) {
        wchar_t valBuf[512] = {};
        DWORD valSize = sizeof(valBuf);
        if (RegGetValueW(hCtrl, nullptr, L"SystemStartOptions", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                         nullptr, valBuf, &valSize) == ERROR_SUCCESS) {
            startOptsLower = core::toLower(valBuf);
        }
        valSize = sizeof(valBuf);
        if (RegGetValueW(hCtrl, nullptr, L"PEBootRamdiskSourceDrive", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                         nullptr, valBuf, &valSize) == ERROR_SUCCESS) {
            resolveNtDeviceToDisks(valBuf, peBootSourceDisks);
        }
        if (peBootSourceDisks.empty()) {
            valSize = sizeof(valBuf);
            if (RegGetValueW(hCtrl, nullptr, L"SystemBootDevice", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                             nullptr, valBuf, &valSize) == ERROR_SUCCESS) {
                resolveNtDeviceToDisks(valBuf, peBootSourceDisks);
            }
        }
        RegCloseKey(hCtrl);
    }

    const bool bootedWinre = (startOptsLower.find(L"winre.wim") != std::wstring::npos);
    for (uint32_t d : peBootSourceDisks) {
        // When booted into WinRE RAMDisk from an internal non-USB OS/BitLocker PC disk, do not lock the OS disk out of [5].
        if (bootedWinre && !isPhysicalDiskUsbBus(d) && isInternalDesktopOsDisk(d) && !hasExternalMediaMarker(d)) {
            continue;
        }
        pushDiskUnique(d);
    }

    // UEFI BootCurrent -> BootXXXX resolution catches Offline USB WinPE media even under SAN Policy = OfflineAll.
    if (core::isUefiFirmware()) {
        core::acquirePrivileges();
        static constexpr const wchar_t* kEfiGlobalGuid = L"{8be4df61-93ca-11d2-aa0d-00e098032b8c}";
        WORD bootCur = 0;
        if (GetFirmwareEnvironmentVariableW(L"BootCurrent", kEfiGlobalGuid, &bootCur, sizeof(bootCur)) == sizeof(bootCur)) {
            wchar_t bootVar[16] = {};
            swprintf_s(bootVar, L"Boot%04X", static_cast<unsigned>(bootCur));
            std::vector<BYTE> optBuf(4096, 0);
            DWORD optBytes = GetFirmwareEnvironmentVariableW(bootVar, kEfiGlobalGuid, optBuf.data(),
                                                             static_cast<DWORD>(optBuf.size()));
            if (optBytes > 8) {
                WORD fpListLen = static_cast<WORD>(optBuf[4]) | (static_cast<WORD>(optBuf[5]) << 8);
                size_t descOff = 6;
                bool foundDescEnd = false;
                while (descOff + 1 < optBytes) {
                    WORD ch = static_cast<WORD>(optBuf[descOff]) | (static_cast<WORD>(optBuf[descOff + 1]) << 8);
                    descOff += 2;
                    if (ch == 0) {
                        foundDescEnd = true;
                        break;
                    }
                }
                if (foundDescEnd && descOff <= optBytes && fpListLen >= 4) {
                    size_t fpEnd = (std::min)(static_cast<size_t>(optBytes), descOff + static_cast<size_t>(fpListLen));
                    std::vector<GUID> gptPartGuids;
                    std::vector<DWORD> mbrDiskSigs;
                    std::wstring fpTextLower;
                    size_t pos = descOff;
                    while (pos + 4 <= fpEnd) {
                        BYTE dpType = optBuf[pos];
                        BYTE dpSub = optBuf[pos + 1];
                        WORD dpLen = static_cast<WORD>(optBuf[pos + 2]) | (static_cast<WORD>(optBuf[pos + 3]) << 8);
                        if (dpLen < 4 || pos + dpLen > fpEnd) break;
                        if (dpType == 0x7F) break;
                        if (dpType == 0x04 && dpSub == 0x01 && dpLen >= 42) {
                            BYTE sigType = optBuf[pos + 41];
                            if (sigType == 0x02) {
                                GUID g{};
                                g.Data1 = static_cast<DWORD>(optBuf[pos + 24]) |
                                          (static_cast<DWORD>(optBuf[pos + 25]) << 8) |
                                          (static_cast<DWORD>(optBuf[pos + 26]) << 16) |
                                          (static_cast<DWORD>(optBuf[pos + 27]) << 24);
                                g.Data2 = static_cast<WORD>(optBuf[pos + 28]) |
                                          (static_cast<WORD>(optBuf[pos + 29]) << 8);
                                g.Data3 = static_cast<WORD>(optBuf[pos + 30]) |
                                          (static_cast<WORD>(optBuf[pos + 31]) << 8);
                                for (size_t b = 0; b < 8; ++b) g.Data4[b] = optBuf[pos + 32 + b];
                                gptPartGuids.push_back(g);
                            } else if (sigType == 0x01) {
                                DWORD sig = static_cast<DWORD>(optBuf[pos + 24]) |
                                            (static_cast<DWORD>(optBuf[pos + 25]) << 8) |
                                            (static_cast<DWORD>(optBuf[pos + 26]) << 16) |
                                            (static_cast<DWORD>(optBuf[pos + 27]) << 24);
                                if (sig != 0) mbrDiskSigs.push_back(sig);
                            }
                        } else if (dpType == 0x04 && dpSub == 0x04 && dpLen > 4) {
                            std::wstring seg;
                            for (size_t k = pos + 4; k + 1 < pos + dpLen; k += 2) {
                                wchar_t wch = static_cast<wchar_t>(
                                    static_cast<WORD>(optBuf[k]) | (static_cast<WORD>(optBuf[k + 1]) << 8));
                                if (wch == L'\0') break;
                                seg.push_back(wch);
                            }
                            fpTextLower += core::toLower(seg);
                        }
                        pos += dpLen;
                    }
                    if (!gptPartGuids.empty() || !mbrDiskSigs.empty()) {
                        constexpr DWORD kMinHdr = static_cast<DWORD>(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry));
                        for (uint32_t dn = 0; dn < 64; ++dn) {
                            std::wstring phys = L"\\\\.\\PhysicalDrive" + std::to_wstring(dn);
                            HANDLE hDisk = CreateFileW(phys.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                                       nullptr, OPEN_EXISTING, 0, nullptr);
                            if (hDisk == INVALID_HANDLE_VALUE) continue;
                            std::vector<BYTE> layoutBuf;
                            DWORD lBytes = 0;
                            bool lOk = readPhysicalDriveLayout(hDisk, layoutBuf, lBytes);
                            CloseHandle(hDisk);
                            if (!lOk || lBytes < kMinHdr) continue;
                            const auto* layout = reinterpret_cast<const DRIVE_LAYOUT_INFORMATION_EX*>(layoutBuf.data());
                            bool matched = false;
                            if (layout->PartitionStyle == PARTITION_STYLE_GPT && !gptPartGuids.empty()) {
                                size_t avail = (lBytes - kMinHdr) / sizeof(PARTITION_INFORMATION_EX);
                                DWORD safeN = static_cast<DWORD>((std::min)(static_cast<size_t>(layout->PartitionCount), avail));
                                for (DWORD pi = 0; pi < safeN && !matched; ++pi) {
                                    const auto& pe = layout->PartitionEntry[pi];
                                    for (const auto& g : gptPartGuids) {
                                        if (IsEqualGUID(pe.Gpt.PartitionId, g)) {
                                            matched = true;
                                            break;
                                        }
                                    }
                                }
                            } else if (layout->PartitionStyle == PARTITION_STYLE_MBR && !mbrDiskSigs.empty()) {
                                for (DWORD sig : mbrDiskSigs) {
                                    if (layout->Mbr.Signature == sig) {
                                        matched = true;
                                        break;
                                    }
                                }
                            }
                            if (matched) {
                                bool looksWinreBoot = bootedWinre || (fpTextLower.find(L"winre") != std::wstring::npos);
                                if (looksWinreBoot && !isPhysicalDiskUsbBus(dn) && isInternalDesktopOsDisk(dn) && !hasExternalMediaMarker(dn)) {
                                    continue;
                                }
                                pushDiskUnique(dn);
                            }
                        }
                    }
                }
            }
        }
    }

    if (bootDisks.empty()) {
        for (const auto& wimPath : wimWithBcdRoots) {
            for (uint32_t d : getPhysicalDiskNumbersForPath(wimPath)) {
                if (!isInternalDesktopOsDisk(d)) pushDiskUnique(d);
            }
        }
        if (bootedWinre) {
            for (const auto& winrePath : winreRoots) {
                for (uint32_t d : getPhysicalDiskNumbersForPath(winrePath)) {
                    if (isPhysicalDiskUsbBus(d) || !isInternalDesktopOsDisk(d)) {
                        pushDiskUnique(d);
                    }
                }
            }
        }
        for (const auto& wimPath : wimDiskRoots) {
            for (uint32_t d : getPhysicalDiskNumbersForPath(wimPath)) {
                if (isInternalDesktopOsDisk(d)) continue;
                bool paired = std::any_of(efiLoaderDisks.begin(), efiLoaderDisks.end(),
                                          [d](const auto& e) { return e.first == d; });
                if (paired) pushDiskUnique(d);
            }
        }
    }
    return bootDisks;
}

static bool probePhysicalDisk(uint32_t diskIndex,
                              const std::vector<DWORD>& systemDiskNumbers,
                              const std::vector<uint32_t>& winPeBootDisks,
                              PhysicalDiskInfo& outInfo)
{
    std::wstring diskPath = L"\\\\.\\PhysicalDrive" + std::to_wstring(diskIndex);
    HANDLE hDisk = CreateFileW(diskPath.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
    if (hDisk == INVALID_HANDLE_VALUE) {
        return false;
    }

    core::HandleGuard diskGuard(hDisk);
    outInfo = PhysicalDiskInfo{};
    outInfo.diskNumber = diskIndex;
    outInfo.isSystemOrBoot = (std::find(systemDiskNumbers.begin(), systemDiskNumbers.end(), diskIndex) != systemDiskNumbers.end());
    outInfo.isWinPeBootMedia = (std::find(winPeBootDisks.begin(), winPeBootDisks.end(), diskIndex) != winPeBootDisks.end());

    // 1. Query Device Properties (Model, Serial, BusType)
    STORAGE_PROPERTY_QUERY query = {};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;
    BYTE propBuffer[2048] = {};
    DWORD bytesReturned = 0;
    if (DeviceIoControl(hDisk, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                        propBuffer, sizeof(propBuffer) - 1, &bytesReturned, nullptr) &&
        bytesReturned >= sizeof(STORAGE_DEVICE_DESCRIPTOR))
    {
        propBuffer[sizeof(propBuffer) - 1] = 0;
        const auto* desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(propBuffer);
        outInfo.busType = mapStorageBusType(desc->BusType);
        if (desc->RemovableMedia) {
            outInfo.isHotplugOrRemovable = true;
        }

        if (desc->ProductIdOffset > 0 && desc->ProductIdOffset < bytesReturned) {
            outInfo.model = cleanString(reinterpret_cast<const char*>(propBuffer + desc->ProductIdOffset));
        }
        if (desc->VendorIdOffset > 0 && desc->VendorIdOffset < bytesReturned) {
            std::wstring vendor = cleanString(reinterpret_cast<const char*>(propBuffer + desc->VendorIdOffset));
            if (!vendor.empty()) {
                outInfo.model = outInfo.model.empty() ? vendor : (vendor + L" " + outInfo.model);
            }
        }
        if (desc->SerialNumberOffset > 0 && desc->SerialNumberOffset < bytesReturned) {
            outInfo.serialNumber = cleanString(reinterpret_cast<const char*>(propBuffer + desc->SerialNumberOffset));
        }
    }
    {
        STORAGE_HOTPLUG_INFO hotplug = {};
        DWORD hpBytes = 0;
        if (DeviceIoControl(hDisk, IOCTL_STORAGE_GET_HOTPLUG_INFO, nullptr, 0,
                            &hotplug, sizeof(hotplug), &hpBytes, nullptr) &&
            hpBytes >= sizeof(STORAGE_HOTPLUG_INFO)) {
            if (hotplug.DeviceHotplug || hotplug.MediaHotplug || hotplug.MediaRemovable) {
                outInfo.isHotplugOrRemovable = true;
            }
        }
    }
    if (outInfo.model.empty()) {
        outInfo.model = L"Disk Drive";
    }

    // 2. Query Disk Capacity & Offline attribute (WinPE SAN Policy = OfflineAll)
    GET_LENGTH_INFORMATION lenInfo = {};
    if (DeviceIoControl(hDisk, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                        &lenInfo, sizeof(lenInfo), &bytesReturned, nullptr) &&
        lenInfo.Length.QuadPart >= 0)
    {
        outInfo.sizeBytes = static_cast<uint64_t>(lenInfo.Length.QuadPart);
    }
    {
        struct DiskAttributesInfo {
            DWORD Version;
            DWORD Reserved1;
            ULONGLONG Attributes;
        };
        constexpr DWORD kIoctlDiskGetDiskAttributes =
            CTL_CODE(IOCTL_DISK_BASE, 0x003c, METHOD_BUFFERED, FILE_ANY_ACCESS);
        constexpr ULONGLONG kDiskAttrOffline = 0x0000000000000001ULL;
        DiskAttributesInfo attrInfo = {};
        DWORD attrBytes = 0;
        if (DeviceIoControl(hDisk, kIoctlDiskGetDiskAttributes, nullptr, 0,
                            &attrInfo, sizeof(attrInfo), &attrBytes, nullptr) &&
            attrBytes >= sizeof(attrInfo) && (attrInfo.Attributes & kDiskAttrOffline) != 0) {
            outInfo.isOffline = true;
        }
    }

    // 3. Query Partition Layout (grow buffer dynamically for high partition count disks)
    std::vector<BYTE> layoutBuffer;
    BOOL layoutOk = readPhysicalDriveLayout(hDisk, layoutBuffer, bytesReturned) ? TRUE : FALSE;
    constexpr DWORD kMinLayoutHeaderBytes =
        static_cast<DWORD>(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry));
    if (layoutOk && bytesReturned >= kMinLayoutHeaderBytes) {
        const auto* layout = reinterpret_cast<const DRIVE_LAYOUT_INFORMATION_EX*>(layoutBuffer.data());
        size_t availEntries = (bytesReturned - kMinLayoutHeaderBytes) / sizeof(PARTITION_INFORMATION_EX);
        DWORD safeCount = static_cast<DWORD>((std::min)(static_cast<size_t>(layout->PartitionCount), availEntries));
        if (layout->PartitionStyle == PARTITION_STYLE_GPT) {
            outInfo.partStyle = PartitionStyle::GPT;
            for (DWORD p = 0; p < safeCount; ++p) {
                const auto& pe = layout->PartitionEntry[p];
                if (pe.StartingOffset.QuadPart <= 0 && pe.PartitionLength.QuadPart <= 0) continue;

                PartitionInfo part;
                part.partitionNumber = pe.PartitionNumber;
                part.startingOffset = (pe.StartingOffset.QuadPart >= 0) ? static_cast<uint64_t>(pe.StartingOffset.QuadPart) : 0;
                part.partitionLength = (pe.PartitionLength.QuadPart >= 0) ? static_cast<uint64_t>(pe.PartitionLength.QuadPart) : 0;
                part.partitionTypeGuid = pe.Gpt.PartitionType;
                part.partitionId = pe.Gpt.PartitionId;
                part.isEsp = (IsEqualGUID(pe.Gpt.PartitionType, ESP_GUID) != 0);
                if (IsEqualGUID(pe.Gpt.PartitionType, kGptLdmMetaGuid) ||
                    IsEqualGUID(pe.Gpt.PartitionType, kGptLdmDataGuid)) {
                    outInfo.isDynamicDisk = true;
                }
                outInfo.partitions.push_back(part);
            }
        } else if (layout->PartitionStyle == PARTITION_STYLE_MBR) {
            outInfo.partStyle = PartitionStyle::MBR;
            // Pass 1: collect MBR Extended Partition containers (0x05 / 0x0F) from the 4 primary MBR slots only;
            // indices >= 4 are chained EBR link records and must not inflate mbrPrimarySlotCount.
            const DWORD primaryMbrLimit = (std::min<DWORD>)(safeCount, 4);
            for (DWORD p = 0; p < primaryMbrLimit; ++p) {
                const auto& pe = layout->PartitionEntry[p];
                if (pe.StartingOffset.QuadPart < 0 || pe.PartitionLength.QuadPart <= 0) continue;
                if (pe.Mbr.PartitionType == PARTITION_EXTENDED ||
                    pe.Mbr.PartitionType == PARTITION_XINT13_EXTENDED) {
                    outInfo.mbrExtendedContainers.push_back({
                        static_cast<uint64_t>(pe.StartingOffset.QuadPart),
                        static_cast<uint64_t>(pe.PartitionLength.QuadPart),
                        pe.PartitionNumber
                    });
                }
            }
            uint32_t primaryNonExtendedCount = 0;
            // Pass 2: collect active MBR partitions and classify primary vs logical
            for (DWORD p = 0; p < safeCount; ++p) {
                const auto& pe = layout->PartitionEntry[p];
                if (pe.StartingOffset.QuadPart <= 0 && pe.PartitionLength.QuadPart <= 0) continue;
                if (pe.Mbr.PartitionType == PARTITION_LDM) {
                    outInfo.isDynamicDisk = true;
                }
                if (pe.PartitionNumber == 0 ||
                    pe.Mbr.PartitionType == PARTITION_ENTRY_UNUSED ||
                    pe.Mbr.PartitionType == PARTITION_EXTENDED ||
                    pe.Mbr.PartitionType == PARTITION_XINT13_EXTENDED) {
                    continue;
                }

                PartitionInfo part;
                part.partitionNumber = pe.PartitionNumber;
                part.startingOffset = (pe.StartingOffset.QuadPart >= 0) ? static_cast<uint64_t>(pe.StartingOffset.QuadPart) : 0;
                part.partitionLength = (pe.PartitionLength.QuadPart >= 0) ? static_cast<uint64_t>(pe.PartitionLength.QuadPart) : 0;
                part.mbrPartitionType = pe.Mbr.PartitionType;
                part.isMbrActive = (pe.Mbr.BootIndicator != FALSE);
                for (const auto& ext : outInfo.mbrExtendedContainers) {
                    if (part.startingOffset >= ext.startingOffset &&
                        part.startingOffset + part.partitionLength <= ext.startingOffset + ext.partitionLength) {
                        part.isLogical = true;
                        break;
                    }
                }
                if (!part.isLogical) {
                    ++primaryNonExtendedCount;
                }
                outInfo.partitions.push_back(part);
            }
            outInfo.mbrPrimarySlotCount = primaryNonExtendedCount +
                                          static_cast<uint32_t>(outInfo.mbrExtendedContainers.size());
        } else {
            outInfo.partStyle = PartitionStyle::RAW;
        }
    }
    return true;
}

static wchar_t resolveVolumeDriveLetter(const std::wstring& volName, const std::wstring& trimmedVol) {
    // Prefer strict root drive letter ("X:\"), ignoring folder mount points like "C:\mnt\esp\"
    for (const auto& mp : core::getVolumeMountPaths(volName)) {
        if (mp.size() == 3 && core::isAsciiDriveLetter(mp[0]) && mp[1] == L':' && mp[2] == L'\\') {
            return static_cast<wchar_t>(towupper(static_cast<wint_t>(mp[0])));
        }
    }
    // Fallback for temporarily assigned letters (e.g. diskpart ESP mounts omitted by GetVolumePathNamesForVolumeNameW)
    if (trimmedVol.size() > 4) {
        std::wstring volDevTarget = core::queryDosDeviceDynamic(trimmedVol.substr(4));
        if (!volDevTarget.empty()) {
            DWORD allDrives = GetLogicalDrives();
            for (int di = 0; di < 26; ++di) {
                if (!(allDrives & (1u << di))) continue;
                wchar_t drv[3] = { static_cast<wchar_t>(L'A' + di), L':', L'\0' };
                std::wstring drvTarget = core::queryDosDeviceDynamic(drv);
                if (!drvTarget.empty() && _wcsicmp(drvTarget.c_str(), volDevTarget.c_str()) == 0) {
                    return drv[0];
                }
            }
        }
    }
    return 0;
}

static void mapVolumesToDisks(std::vector<PhysicalDiskInfo>& disks, wchar_t sysLetter) {
    wchar_t volName[MAX_PATH] = {};
    HANDLE hFindVol = FindFirstVolumeW(volName, MAX_PATH);
    if (hFindVol == INVALID_HANDLE_VALUE) return;

    do {
        size_t len = wcslen(volName);
        if (len == 0 || volName[len - 1] != L'\\') continue;

        std::wstring trimmedVol(volName, len - 1);
        HANDLE hVol = CreateFileW(trimmedVol.c_str(), 0,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
        if (hVol == INVALID_HANDLE_VALUE) continue;

        core::HandleGuard volGuard(hVol);
        std::vector<std::pair<DWORD, uint64_t>> volExtents;
        if (!getVolumeDiskExtentsWithOffsets(hVol, volExtents) || volExtents.empty()) continue;

        wchar_t letter = resolveVolumeDriveLetter(volName, trimmedVol);
        bool isSysDrive = (letter != 0 && sysLetter != 0 && letter == sysLetter);
        for (const auto& extPair : volExtents) {
            for (auto& d : disks) {
                if (d.diskNumber != extPair.first) continue;
                if (isSysDrive) {
                    d.isSystemOrBoot = true;
                }
                for (auto& p : d.partitions) {
                    if (p.startingOffset == extPair.second) {
                        p.currentDriveLetter = letter;
                        p.volumeDevicePath = volName;
                    }
                }
            }
        }
    } while (FindNextVolumeW(hFindVol, volName, MAX_PATH));
    FindVolumeClose(hFindVol);
}

static void markActiveLockedBcdDisks(std::vector<PhysicalDiskInfo>& disks) {
    // Dual-disk UEFI & Legacy MBR safeguard: detect any disk hosting the active kernel-locked BCD hive
    for (auto& d : disks) {
        if (d.isSystemOrBoot) continue;
        for (const auto& p : d.partitions) {
            if (p.volumeDevicePath.empty()) continue;
            std::wstring volBase = core::ensureTrailingBackslash(p.volumeDevicePath);
            if ((p.isEsp && isFileSharingLocked(volBase + L"EFI\\Microsoft\\Boot\\BCD")) ||
                isFileSharingLocked(volBase + L"Boot\\BCD")) {
                d.isSystemOrBoot = true;
                break;
            }
        }
    }
}

static void populatePartitionFilesystems(std::vector<PhysicalDiskInfo>& disks) {
    // Resolve human-readable filesystem labels (including 68 KiB aligned boot-sector forensics for Linux/BitLocker)
    for (auto& d : disks) {
        std::wstring physPath = L"\\\\.\\PhysicalDrive" + std::to_wstring(d.diskNumber);
        for (auto& p : d.partitions) {
            if (d.partStyle == PartitionStyle::GPT && IsEqualGUID(p.partitionTypeGuid, MSR_GUID)) {
                p.fsLabel = L"MSR";
                continue;
            }
            std::wstring volRoot = p.currentDriveLetter
                ? (std::wstring(1, p.currentDriveLetter) + L":\\")
                : p.volumeDevicePath;
            if (!volRoot.empty()) {
                volRoot = core::ensureTrailingBackslash(volRoot);
                wchar_t fsBuf[64] = {};
                if (GetVolumeInformationW(volRoot.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fsBuf, ARRAYSIZE(fsBuf)) &&
                    fsBuf[0] != L'\0') {
                    p.fsLabel = fsBuf;
                    if (_wcsicmp(fsBuf, L"NTFS") == 0) p.fsSig = core::FilesystemSignature::NTFS;
                    else if (_wcsicmp(fsBuf, L"FAT32") == 0) p.fsSig = core::FilesystemSignature::FAT32;
                    else if (_wcsicmp(fsBuf, L"exFAT") == 0) p.fsSig = core::FilesystemSignature::EXFAT;
                }
            }
            if (p.fsLabel.empty() && p.partitionLength >= 512) {
                core::FilesystemSignature sig = core::detectDeviceFilesystemSignature(physPath, p.startingOffset);
                if (sig == core::FilesystemSignature::UNKNOWN && !p.volumeDevicePath.empty()) {
                    sig = core::detectDeviceFilesystemSignature(core::stripTrailingSlashes(p.volumeDevicePath), 0);
                }
                p.fsSig = sig;
                if (sig != core::FilesystemSignature::UNKNOWN) {
                    p.fsLabel = core::filesystemSignatureName(sig);
                } else if (d.partStyle == PartitionStyle::GPT && IsEqualGUID(p.partitionTypeGuid, LINUX_SWAP_GUID)) {
                    p.fsSig = core::FilesystemSignature::LINUX_SWAP;
                    p.fsLabel = L"Linux Swap";
                } else if (d.partStyle == PartitionStyle::GPT &&
                           (IsEqualGUID(p.partitionTypeGuid, LINUX_FS_GUID) ||
                            IsEqualGUID(p.partitionTypeGuid, LINUX_ROOT_X64_GUID))) {
                    p.fsLabel = L"Linux RAW";
                } else {
                    p.fsLabel = L"RAW";
                }
            }
        }
    }
}

std::vector<PhysicalDiskInfo> enumerateDisks() {
    core::ErrorModeGuard errMode;
    core::acquirePrivileges();
    std::vector<PhysicalDiskInfo> disks;

    wchar_t sysLetter = 0;
    std::vector<DWORD> systemDiskNumbers = collectSystemDiskNumbers(sysLetter);
    std::vector<uint32_t> winPeBootDisks = collectWinPeBootMediaDiskNumbers();

    for (uint32_t i = 0; i < 64; ++i) {
        PhysicalDiskInfo info;
        if (probePhysicalDisk(i, systemDiskNumbers, winPeBootDisks, info)) {
            disks.push_back(std::move(info));
        }
    }

    mapVolumesToDisks(disks, sysLetter);
    markActiveLockedBcdDisks(disks);
    populatePartitionFilesystems(disks);
    return disks;
}

static std::vector<EspVolumeInfo> enumerateBootStorePartitionsImpl(bool includeUefiEsp, bool includeMbrBios) {
    std::vector<EspVolumeInfo> stores;
    auto disks = enumerateDisks();
    core::ErrorModeGuard errGuard;

    for (const auto& d : disks) {
        for (const auto& p : d.partitions) {
            std::wstring probeBase = !p.volumeDevicePath.empty()
                ? p.volumeDevicePath
                : (p.currentDriveLetter != 0 ? (std::wstring(1, p.currentDriveLetter) + L":\\") : L"");
            std::wstring probeRoot = probeBase.empty() ? L"" : core::ensureTrailingBackslash(probeBase);

            if (p.isEsp) {
                if (!includeUefiEsp || d.isWinPeBootMedia) continue;
                EspVolumeInfo info;
                info.diskNumber = d.diskNumber;
                info.partitionNumber = p.partitionNumber;
                info.sizeBytes = p.partitionLength;
                info.currentDriveLetter = p.currentDriveLetter;
                info.volumeDevicePath = p.volumeDevicePath;
                info.diskModel = d.model;
                info.isSystemBootDisk = d.isSystemOrBoot;
                info.isMbrBootStore = false;
                if (!probeRoot.empty()) {
                    info.isActiveLockedBcd = isFileSharingLocked(probeRoot + L"EFI\\Microsoft\\Boot\\BCD");
                }
                stores.push_back(info);
            } else if (includeMbrBios && d.partStyle == PartitionStyle::MBR && !p.isLogical && !d.isWinPeBootMedia) {
                if (isLinuxOrForeignPartition(p)) continue;
                const bool isBootableFs =
                    (p.fsSig == core::FilesystemSignature::NTFS ||
                     p.fsSig == core::FilesystemSignature::FAT32 ||
                     core::equalsIgnoreCase(p.fsLabel, L"NTFS") ||
                     core::equalsIgnoreCase(p.fsLabel, L"FAT32") ||
                     core::equalsIgnoreCase(p.fsLabel, L"FAT"));
                if (!isBootableFs) continue;

                std::wstring mbrBcd = probeRoot.empty() ? L"" : (probeRoot + L"Boot\\BCD");
                bool hasBootBcd = !mbrBcd.empty() && (GetFileAttributesW(mbrBcd.c_str()) != INVALID_FILE_ATTRIBUTES);
                if (!p.isMbrActive && !hasBootBcd) continue;

                EspVolumeInfo info;
                info.diskNumber = d.diskNumber;
                info.partitionNumber = p.partitionNumber;
                info.sizeBytes = p.partitionLength;
                info.currentDriveLetter = p.currentDriveLetter;
                info.volumeDevicePath = p.volumeDevicePath;
                info.diskModel = d.model;
                info.isSystemBootDisk = d.isSystemOrBoot;
                info.isMbrBootStore = true;
                if (hasBootBcd) {
                    info.isActiveLockedBcd = isFileSharingLocked(mbrBcd);
                }
                stores.push_back(info);
            }
        }
    }
    return stores;
}

std::vector<EspVolumeInfo> enumerateEspPartitions() {
    return enumerateBootStorePartitionsImpl(true, false);
}

std::vector<EspVolumeInfo> enumerateMbrBootPartitions() {
    return enumerateBootStorePartitionsImpl(false, true);
}

std::vector<EspVolumeInfo> enumerateBootStorePartitions(bool includeMbrBios) {
    return enumerateBootStorePartitionsImpl(true, includeMbrBios);
}

wchar_t mountEspTemporarily(const std::wstring& volumeDevicePath, core::TempMountGuard& outGuard) {
    if (volumeDevicePath.empty()) return 0;
    core::acquirePrivileges();

    wchar_t freeLetter = core::findFreeDriveLetter();
    if (freeLetter == 0) {
        LOG_ERR(L"No free drive letters available to mount ESP");
        return 0;
    }

    std::wstring mountPoint = std::wstring(1, freeLetter) + L":\\";
    std::wstring volPath = volumeDevicePath;
    if (!volPath.empty() && volPath.back() != L'\\') {
        volPath += L'\\';
    }

    if (!SetVolumeMountPointW(mountPoint.c_str(), volPath.c_str())) {
        DWORD err = GetLastError();
        LOG_ERR(L"SetVolumeMountPoint failed with error: " + std::to_wstring(err));
        return 0;
    }

    outGuard = core::TempMountGuard(freeLetter);
    LOG_INFO(L"Mounted ESP (" + volPath + L") to " + mountPoint);
    return freeLetter;
}

wchar_t mountEspByDiskPart(uint32_t diskNumber, uint32_t partitionNumber, core::TempMountGuard& outGuard) {
    core::acquirePrivileges();
    wchar_t existingLetter = findCurrentDriveLetterForDiskPartition(diskNumber, partitionNumber);
    if (existingLetter != 0) {
        outGuard.release(false);
        return existingLetter;
    }
    wchar_t freeLetter = core::findFreeDriveLetter();
    if (freeLetter == 0) {
        LOG_ERR(L"No free drive letters available to mount ESP");
        return 0;
    }

    auto res = assignDriveLetterByDiskpart(diskNumber, partitionNumber, freeLetter, L"vhdbootmgr_mount_esp");
    if (res.exitCode != 0) {
        wchar_t afterLetter = findCurrentDriveLetterForDiskPartition(diskNumber, partitionNumber);
        if (afterLetter != 0) {
            outGuard.release(false);
            return afterLetter;
        }
        LOG_ERR(L"diskpart assign failed for disk " + std::to_wstring(diskNumber) + L" part " + std::to_wstring(partitionNumber));
        return 0;
    }

    updateDiskProperties(diskNumber);
    core::ErrorModeGuard errGuard;
    std::wstring root = std::wstring(1, freeLetter) + L":\\";
    bool accessible = false;
    for (int waitIdx = 0; waitIdx < 10; ++waitIdx) {
        if (GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES) {
            accessible = true;
            break;
        }
        Sleep(150);
    }
    if (!accessible) {
        LOG_WARN(L"diskpart assigned " + root + L" on Disk " + std::to_wstring(diskNumber) +
                 L" Part " + std::to_wstring(partitionNumber) + L", but filesystem remained inaccessible; falling back.");
        unmountEspLetter(freeLetter);
        return 0;
    }

    outGuard = core::TempMountGuard(freeLetter);
    LOG_INFO(L"Mounted ESP (Disk " + std::to_wstring(diskNumber) + L" Part " + std::to_wstring(partitionNumber) + L") to " + std::wstring(1, freeLetter) + L":");
    return freeLetter;
}

bool unmountEspLetter(wchar_t letter) {
    if (letter == 0) return true;
    wchar_t up = static_cast<wchar_t>(towupper(static_cast<wint_t>(letter)));
    if (up < L'A' || up > L'Z') return false;
    std::wstringstream script;
    script << L"select volume " << up << L"\n";
    script << L"remove letter=" << up << L"\n";
    script << L"exit\n";

    auto res = core::runDiskpartScript(script.str(), L"vhdbootmgr_unmount_esp");
    return res.exitCode == 0;
}

void EspMountGuard::adopt(wchar_t letter, bool owned) {
    unmount();
    wchar_t normLetter = (letter != 0 && core::isAsciiDriveLetter(letter))
        ? static_cast<wchar_t>(towupper(static_cast<wint_t>(letter)))
        : letter;
    letter_ = normLetter;
    owned_ = owned && (normLetter != 0);
    if (owned_) {
        win32Guard_ = core::TempMountGuard(normLetter);
    }
}

wchar_t EspMountGuard::mountOrReuse(uint32_t diskNumber, uint32_t partitionNumber,
                                    wchar_t existingLetter, const std::wstring& volumeDevicePath) {
    unmount();
    if (existingLetter != 0) {
        letter_ = existingLetter;
        owned_ = false;
        return letter_;
    }
    if (!volumeDevicePath.empty()) {
        std::wstring volNorm = core::ensureTrailingBackslash(volumeDevicePath);
        wchar_t pathsBuf[MAX_PATH] = {};
        DWORD retLen = 0;
        if (GetVolumePathNamesForVolumeNameW(volNorm.c_str(), pathsBuf, ARRAYSIZE(pathsBuf), &retLen)) {
            for (const wchar_t* p = pathsBuf; *p != L'\0'; p += wcslen(p) + 1) {
                if (core::isAsciiDriveLetter(p[0]) && p[1] == L':' &&
                    (p[2] == L'\0' || (p[2] == L'\\' && p[3] == L'\0'))) {
                    letter_ = static_cast<wchar_t>(towupper(static_cast<wint_t>(p[0])));
                    owned_ = false;
                    return letter_;
                }
            }
        }
    }
    wchar_t liveLetter = findCurrentDriveLetterForDiskPartition(diskNumber, partitionNumber);
    if (liveLetter != 0) {
        letter_ = liveLetter;
        owned_ = false;
        return letter_;
    }
    wchar_t mounted = mountEspByDiskPart(diskNumber, partitionNumber, win32Guard_);
    if (mounted != 0 && win32Guard_.letter() == 0) {
        letter_ = mounted;
        owned_ = false;
        return letter_;
    }
    if (mounted == 0 && !volumeDevicePath.empty()) {
        mounted = mountEspTemporarily(volumeDevicePath, win32Guard_);
    }
    letter_ = mounted;
    owned_ = (mounted != 0);
    return mounted;
}

wchar_t EspMountGuard::remountAfterFormat(uint32_t diskNumber, uint32_t partitionNumber,
                                          const std::wstring& volumeDevicePath) {
    if (letter_ != 0) {
        std::wstring root = std::wstring(1, letter_) + L":\\";
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES) {
                return letter_;
            }
            Sleep(200);
        }
    }
    unmount();
    return mountOrReuse(diskNumber, partitionNumber, 0, volumeDevicePath);
}

void EspMountGuard::unmount() noexcept {
    if (owned_ && letter_ != 0) {
        try {
            std::lock_guard<std::mutex> tlk(core::EmergencyRegistry::instance().teardownMutex());
            std::wstring recName = std::wstring(1, letter_) + L":";
            bool win32TracksThis = (win32Guard_.letter() == letter_);
            if (win32TracksThis && !core::EmergencyRegistry::instance().isTracked(recName)) {
                win32Guard_.release(true);
            } else {
                flushVolumeWriteCache(letter_);
                if (unmountEspLetter(letter_)) {
                    win32Guard_.release(true);
                } else {
                    win32Guard_.unmount(true);
                }
            }
        } catch (...) {
            win32Guard_.unmount();
        }
    }
    letter_ = 0;
    owned_ = false;
}

std::vector<std::wstring> extractOsLoaderIdentifiersFromBcdOutput(const std::wstring& enumOsLoaderOutput) {
    std::vector<std::wstring> ids;
    std::wregex strictGuid(L"\\{[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\}");
    std::wstringstream ss(enumOsLoaderOutput);
    std::wstring line;
    bool inBlock = false;
    bool capturedBlockId = false;

    auto isDashed = [](const std::wstring& s) -> bool {
        if (s.size() < 3) return false;
        for (wchar_t c : s) {
            if (c != L'-') return false;
        }
        return true;
    };

    while (std::getline(ss, line)) {
        std::wstring t = core::trim(line);
        if (t.empty()) continue;
        if (isDashed(t)) {
            inBlock = true;
            capturedBlockId = false;
            continue;
        }
        if (inBlock && !capturedBlockId) {
            std::wsmatch match;
            if (std::regex_search(t, match, strictGuid)) {
                std::wstring g = match[0].str();
                if (std::find_if(ids.begin(), ids.end(), [&](const std::wstring& x) {
                        return _wcsicmp(x.c_str(), g.c_str()) == 0;
                    }) == ids.end()) {
                    ids.push_back(g);
                }
                capturedBlockId = true;
            }
        }
    }
    return ids;
}

static std::wstring extractGuidFromBcdOutput(const std::wstring& output) {
    std::wregex strictGuid(L"\\{[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\}");
    std::wsmatch match;
    if (std::regex_search(output, match, strictGuid)) {
        return match[0].str();
    }
    return L"";
}

std::wstring buildBcdBootUefiArgs(const std::wstring& winDirSource,
                                  const std::wstring& espTarget,
                                  bool preserveDefault,
                                  bool addLast,
                                  bool syncFirmware,
                                  bool verbose)
{
    // Strip trailing backslashes so "\" cannot escape the closing quote on the command line
    std::wstring cleanWin = core::stripTrailingSlashes(core::stripQuotesAndTrim(winDirSource));
    if (cleanWin.empty()) cleanWin = winDirSource;
    std::wstring args = L"\"" + cleanWin + L"\" /s " + espTarget + L" /f UEFI";
    if (verbose) args += L" /v";
    if (preserveDefault) args += L" /d";
    // /addlast only applies to UEFI NVRAM firmware boot order; omit it when /nofirmwaresync is active
    if (addLast && syncFirmware) args += L" /addlast";
    if (!syncFirmware) args += L" /nofirmwaresync";
    return args;
}

static bool looksLikeUnsupportedBcdbootFlag(const core::ProcessResult& r,
                                          bool isSyncFlag,
                                          bool bcdbootSupportsNoFirmwareSync)
{
    if (isSyncFlag && bcdbootSupportsNoFirmwareSync) {
        return false; // Never drop /nofirmwaresync on Win10+ bcdboot.exe
    }
    std::wstring msg = core::toLower(r.stderrStr + L" " + r.stdoutStr);
    // Reject full /h usage blocks unless paired with an explicit parameter/option error
    bool hasExplicitParamErr =
        msg.find(L"invalid option") != std::wstring::npos ||
        msg.find(L"unknown option") != std::wstring::npos ||
        msg.find(L"unrecognized") != std::wstring::npos ||
        msg.find(L"incorrect parameter") != std::wstring::npos ||
        msg.find(L"parameter is incorrect") != std::wstring::npos ||
        msg.find(L"ung\x00FCltige option") != std::wstring::npos ||
        msg.find(L"unbekannte option") != std::wstring::npos ||
        msg.find(L"falscher parameter") != std::wstring::npos ||
        msg.find(L"option non valide") != std::wstring::npos ||
        msg.find(L"param\x00E8tre incorrect") != std::wstring::npos ||
        msg.find(L"opci\x00F3n no v\x00E1lida") != std::wstring::npos ||
        msg.find(L"opzione non valida") != std::wstring::npos ||
        msg.find(L"parametro non corretto") != std::wstring::npos ||
        msg.find(L"nieprawid\x0142owa opcja") != std::wstring::npos ||
        msg.find(L"nieprawid\x0142owy parametr") != std::wstring::npos ||
        msg.find(L"\x043D\x0435\x0434\x043E\x043F\x0443\x0441\x0442\x0438\x043C\x044B\x0439 \x043F\x0430\x0440\x0430\x043C\x0435\x0442\x0440") != std::wstring::npos ||
        msg.find(L"\x043F\x0430\x0440\x0430\x043C\x0435\x0442\x0440 \x0437\x0430\x0434\x0430\x043D \x043D\x0435\x0432\x0435\x0440\x043D\x043E") != std::wstring::npos ||
        msg.find(L"\x7121\x52B9\x306A\x30AA\x30D7\x30B7\x30E7\x30F3") != std::wstring::npos ||
        msg.find(L"\x30D1\x30E9\x30E1\x30FC\x30BF\x30FC\x304C\x9593\x9055\x3063\x3066") != std::wstring::npos ||
        msg.find(L"\x65E0\x6548\x9009\x9879") != std::wstring::npos ||
        msg.find(L"\x53C2\x6570\x9519\x8BEF") != std::wstring::npos ||
        msg.find(L"\x7121\x6548\x7684\x9078\x9805") != std::wstring::npos ||
        msg.find(L"\x53C3\x6578\x932F\x8AA4") != std::wstring::npos ||
        msg.find(L"\xC798\xBABB\xB41C \xC635\xC158") != std::wstring::npos ||
        msg.find(L"\xB9E4\xAC1C \xBCC0\xC218\xAC00 \xD2C0\xB9BD\xB2C8\xB2E4") != std::wstring::npos;
    if (hasExplicitParamErr) return true;
    if (r.exitCode == 87 && msg.find(L"bfsvc") == std::wstring::npos &&
        msg.find(L"boot files") == std::wstring::npos) {
        return !isSyncFlag || !bcdbootSupportsNoFirmwareSync;
    }
    return false;
}

static bool runBcdBootUefi(const std::wstring& winDirSource,
                           const std::wstring& espTarget,
                           bool preserveDefault,
                           bool addLast,
                           bool syncFirmware,
                           bool verbose,
                           core::ProcessResult& outRes,
                           bool* outFirmwareSynced = nullptr)
{
    std::wstring bcdbootExe = core::resolveSystemToolPath(L"bcdboot.exe");
    bool curPreserve = preserveDefault;
    bool curAddLast = addLast;
    bool curSync = syncFirmware;
    auto buildCmd = [&]() -> std::wstring {
        return bcdbootExe + L" " + buildBcdBootUefiArgs(winDirSource, espTarget, curPreserve,
                                                        curAddLast, curSync, verbose);
    };

    bool bcdbootSupportsNoFirmwareSync = true;
    {
        std::wstring rawExe = core::stripQuotesAndTrim(bcdbootExe);
        uint32_t maj = 0, min = 0, bld = 0;
        if (!rawExe.empty() && readPeFileVersion(rawExe, maj, min, bld) && maj < 10) {
            // Only Win7/8 (NT < 10) may lack /nofirmwaresync; Win10+ always supports it
            bcdbootSupportsNoFirmwareSync = !(maj < 6 || (maj == 6 && min <= 2));
        }
    }

    outRes = core::runProcess(buildCmd());

    if (outRes.exitCode != 0 && curSync) {
        std::wstring msg = core::toLower(outRes.stderrStr + L" " + outRes.stdoutStr);
        bool nvramError = !core::isUefiFirmware() ||
                          msg.find(L"bfsvc") != std::wstring::npos ||
                          msg.find(L"firmware") != std::wstring::npos ||
                          msg.find(L"nvram") != std::wstring::npos ||
                          msg.find(L"system store") != std::wstring::npos;
        if (nvramError) {
            LOG_WARN(L"bcdboot with UEFI NVRAM sync failed (" + std::to_wstring(outRes.exitCode) +
                     L"); retrying with /nofirmwaresync");
            curSync = false;
            outRes = core::runProcess(buildCmd());
        }
    }
    if (outRes.exitCode != 0 && !curSync && looksLikeUnsupportedBcdbootFlag(outRes, true, bcdbootSupportsNoFirmwareSync)) {
        // Pre-Windows 8.1 bcdboot.exe does not support /nofirmwaresync
        LOG_WARN(L"bcdboot with /nofirmwaresync failed (" + std::to_wstring(outRes.exitCode) + L"); retrying without /nofirmwaresync");
        curSync = true;
        curAddLast = false;
        outRes = core::runProcess(buildCmd());
    }
    if (outRes.exitCode != 0 && curAddLast && curSync && looksLikeUnsupportedBcdbootFlag(outRes, false, bcdbootSupportsNoFirmwareSync)) {
        // Windows 7 / 8 bcdboot.exe does not support /addlast
        LOG_WARN(L"bcdboot with /addlast failed (" + std::to_wstring(outRes.exitCode) + L"); retrying without /addlast");
        curAddLast = false;
        outRes = core::runProcess(buildCmd());
    }
    if (outRes.exitCode != 0 && curPreserve && looksLikeUnsupportedBcdbootFlag(outRes, false, bcdbootSupportsNoFirmwareSync)) {
        // Windows 7 / 8 bcdboot.exe does not support /d
        LOG_WARN(L"bcdboot with /d failed (" + std::to_wstring(outRes.exitCode) + L"); retrying without /d");
        curPreserve = false;
        outRes = core::runProcess(buildCmd());
    }
    if (outFirmwareSynced) *outFirmwareSynced = (outRes.exitCode == 0 && curSync);
    return outRes.exitCode == 0;
}

static bool runBcdBootBios(const std::wstring& winDirSource,
                           const std::wstring& bootTarget,
                           bool verbose,
                           core::ProcessResult& outRes)
{
    std::wstring bcdbootExe = core::resolveSystemToolPath(L"bcdboot.exe");
    std::wstring cmd = bcdbootExe + L" " + buildBcdBootBiosArgs(winDirSource, bootTarget, verbose);
    outRes = core::runProcess(cmd);
    if (outRes.exitCode != 0 && looksLikeUnsupportedBcdbootFlag(outRes, false, true)) {
        // Windows 7 bcdboot.exe lacks /f BIOS; retry with /s target only
        std::wstring cleanWin = core::stripTrailingSlashes(core::stripQuotesAndTrim(winDirSource));
        if (cleanWin.empty()) cleanWin = winDirSource;
        std::wstring fbCmd = bcdbootExe + L" \"" + cleanWin + L"\" /s " + bootTarget + (verbose ? L" /v" : L"");
        LOG_WARN(L"bcdboot /f BIOS unsupported (" + std::to_wstring(outRes.exitCode) + L"); retrying without /f BIOS");
        outRes = core::runProcess(fbCmd);
    }
    return outRes.exitCode == 0;
}

static bool writeMbrBootSector(const std::wstring& bootTarget,
                               const std::wstring& fallbackMediaPath,
                               std::wstring* outError)
{
    std::wstring bootsectCmd = resolveBootsectCommand(fallbackMediaPath, true);
    if (bootsectCmd.empty()) {
        if (outError) {
            *outError = L"bootsect.exe was not found in System32, X:\\sources, or installation media; "
                        L"cannot write MBR/PBR boot code for Legacy BIOS boot. "
                        L"Place bootsect.exe alongside vhdbootmgr.exe or use Windows Setup media with \\boot\\bootsect.exe.";
        }
        return false;
    }
    LOG_INFO(L"Writing MBR/PBR boot code: " + bootsectCmd + L" /nt60 " + bootTarget + L" /mbr");
    auto bsRes = core::runProcess(bootsectCmd + L" /nt60 " + bootTarget + L" /mbr");
    if (bsRes.exitCode != 0) {
        if (outError) {
            std::wstring bsDetail = extractProcessDetail(bsRes);
            *outError = L"bootsect /nt60 " + bootTarget + L" /mbr failed (exit " +
                        std::to_wstring(bsRes.exitCode) + L")" +
                        (bsDetail.empty() ? L"." : (L": " + bsDetail));
        }
        return false;
    }
    return true;
}

static bool looksLikeBcdOpenFailure(const core::ProcessResult& r) {
    std::wstring low = core::toLower(extractProcessDetail(r));
    return low.find(L"could not be opened") != std::wstring::npos ||
           low.find(L"cannot find the file") != std::wstring::npos ||
           low.find(L"system cannot find") != std::wstring::npos ||
           low.find(L"impossible d'ouvrir") != std::wstring::npos ||
           low.find(L"fichier sp\x00E9" L"cifi\x00E9 introuvable") != std::wstring::npos ||
           low.find(L"konnte nicht ge\x00F6" L"ffnet") != std::wstring::npos ||
           low.find(L"angegebene datei nicht finden") != std::wstring::npos ||
           low.find(L"no se pudo abrir") != std::wstring::npos ||
           low.find(L"no puede encontrar el archivo") != std::wstring::npos ||
           low.find(L"impossibile aprire") != std::wstring::npos ||
           low.find(L"impossibile trovare") != std::wstring::npos ||
           low.find(L"n\x00E3o foi poss\x00EDvel abrir") != std::wstring::npos ||
           low.find(L"n\x00E3o pode encontrar") != std::wstring::npos ||
           low.find(L"nie mo\x017Cna otworzy\x0107") != std::wstring::npos ||
           low.find(L"nie mo\x017Cna odnale\x017A\x0107") != std::wstring::npos ||
           low.find(L"kon niet worden geopend") != std::wstring::npos ||
           low.find(L"kan het bestand niet vinden") != std::wstring::npos ||
           low.find(L"nelze otev\x0159\x00EDt") != std::wstring::npos ||
           low.find(L"nenalezen") != std::wstring::npos ||
           low.find(L"a\x00E7\x0131lamad\x0131") != std::wstring::npos ||
           low.find(L"bulunam\x0131yor") != std::wstring::npos ||
           low.find(L"\x043D\x0435 \x0443\x0434\x0430\x043B\x043E\x0441\x044C \x043E\x0442\x043A\x0440\x044B\x0442\x044C") != std::wstring::npos ||
           low.find(L"\x043D\x0435 \x0443\x0434\x0430\x0435\x0442\x0441\x044F \x043D\x0430\x0439\x0442\x0438") != std::wstring::npos ||
           low.find(L"\x958B\x3051\x307E\x305B\x3093") != std::wstring::npos ||
           low.find(L"\x898B\x3064\x304B\x308A\x307E\x305B\x3093") != std::wstring::npos ||
           low.find(L"\x65E0\x6CD5\x6253\x5F00") != std::wstring::npos ||
           low.find(L"\x627E\x4E0D\x5230") != std::wstring::npos ||
           low.find(L"\x7121\x6CD5\x958B\x555F") != std::wstring::npos ||
           low.find(L"\xC5F4 \xC218 \xC5C6\xC2B5\xB2C8\xB2E4") != std::wstring::npos ||
           low.find(L"\xCC3E\xC744 \xC218 \xC5C6\xC2B5\xB2C8\xB2E4") != std::wstring::npos;
}

static bool stripOsLoaderEntriesFromStore(const std::wstring& bcdPath) {
    std::wstring storePrefix = core::resolveSystemToolPath(L"bcdedit.exe") + L" /store \"" + bcdPath + L"\" ";
    auto enumRes = core::runProcess(storePrefix + L"/enum OSLOADER /v");
    std::vector<std::wstring> guids;
    if (enumRes.exitCode == 0) {
        guids = extractOsLoaderIdentifiersFromBcdOutput(enumRes.stdoutStr);
    } else if (looksLikeBcdOpenFailure(enumRes)) {
        LOG_ERR(L"Clean EFI setup failed enumerating OSLOADER entries (exit=" +
                std::to_wstring(enumRes.exitCode) + L"): " + bcdPath);
        return false;
    }

    for (const auto& g : guids) {
        auto delRes = core::runProcess(storePrefix + L"/delete " + g + L" /f /cleanup");
        if (delRes.exitCode != 0) {
            LOG_WARN(L"Failed deleting OSLOADER entry " + g + L" during clean EFI setup");
        }
    }

    // Query BOOTMGR state before cleaning residual pointers so no spurious ExitCode=1 warnings are logged
    auto bmRes = core::runProcess(storePrefix + L"/enum BOOTMGR /v");
    bcd::BcdBootMgr bm;
    std::vector<bcd::BcdEntry> bmDummy;
    if (bmRes.exitCode == 0) {
        bcd::BcdManager::parseEnumOutput(bmRes.stdoutStr, L"", bm, bmDummy);
    }
    if (!bm.defaultGuid.empty()) {
        if (_wcsicmp(bm.defaultGuid.c_str(), L"{default}") == 0) {
            core::runProcess(storePrefix + L"/delete {default} /f /cleanup");
        }
        core::runProcess(storePrefix + L"/deletevalue {bootmgr} default");
    }
    if (!bm.displayOrder.empty()) {
        core::runProcess(storePrefix + L"/deletevalue {bootmgr} displayorder");
    }
    core::runProcess(storePrefix + L"/set {bootmgr} timeout 10");

    // Verify 0 OS loader entry identifiers remain (empty OSLOADER enum may return non-zero on some bcdedit builds)
    auto verifyRes = core::runProcess(storePrefix + L"/enum OSLOADER /v");
    if (verifyRes.exitCode != 0 && looksLikeBcdOpenFailure(verifyRes)) {
        LOG_ERR(L"Clean EFI verification failed opening store (exit=" + std::to_wstring(verifyRes.exitCode) +
                L") in " + bcdPath);
        return false;
    }
    if (verifyRes.exitCode == 0 && !extractOsLoaderIdentifiersFromBcdOutput(verifyRes.stdoutStr).empty()) {
        LOG_ERR(L"Clean EFI verification failed: OSLOADER entries still remain in " + bcdPath);
        return false;
    }
    return true;
}

static std::wstring buildGptLayoutScriptImpl(uint32_t diskNumber,
                                             wchar_t espLetter,
                                             wchar_t dataLetter,
                                             const std::wstring& sanitizedLabel,
                                             const wchar_t* defaultLabel,
                                             const std::vector<uint32_t>& deleteAutoPartitions,
                                             uint64_t dataPartitionSizeMb,
                                             bool addRecoveryPartition)
{
    std::wstring label = sanitizeVolumeLabel(sanitizedLabel, defaultLabel);
    std::wstringstream script;
    script << L"select disk " << diskNumber << L"\n";
    // Delete any implicit MSR auto-created by `convert gpt` so we end up with one clean
    // canonical layout without duplicate 16 MB Reserved partitions.
    auto sortedDel = deleteAutoPartitions;
    std::sort(sortedDel.rbegin(), sortedDel.rend());
    for (uint32_t pNum : sortedDel) {
        if (pNum == 0) continue;
        script << L"select partition " << pNum << L"\n";
        script << L"delete partition override\n";
    }
    script << L"create partition efi size=500\n";
    script << L"format quick fs=fat32 label=\"SYSTEM\" override\n";
    script << L"remove noerr\n";
    script << L"assign letter=" << espLetter << L"\n";
    script << L"create partition msr size=16\n";
    if (addRecoveryPartition && dataPartitionSizeMb > 0) {
        script << L"create partition primary size=" << dataPartitionSizeMb << L"\n";
    } else {
        script << L"create partition primary\n";
    }
    script << L"format quick fs=ntfs label=\"" << label << L"\" override\n";
    script << L"remove noerr\n";
    script << L"assign letter=" << dataLetter << L"\n";
    if (addRecoveryPartition && dataPartitionSizeMb > 0) {
        script << L"create partition primary\n";
        script << L"format quick fs=ntfs label=\"Recovery\" override\n";
        script << L"set id=\"de94bba4-06d1-4d40-a16a-bfd50179d6ac\"\n";
        script << L"gpt attributes=0x8000000000000001\n";
        script << L"remove noerr\n";
    }
    script << L"exit\n";
    return script.str();
}

bool updateDiskProperties(uint32_t diskNumber) {
    std::wstring diskPath = L"\\\\.\\PhysicalDrive" + std::to_wstring(diskNumber);
    core::ErrorModeGuard errGuard;
    HANDLE hDisk = CreateFileW(diskPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hDisk == INVALID_HANDLE_VALUE) {
        hDisk = CreateFileW(diskPath.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    if (hDisk == INVALID_HANDLE_VALUE) {
        return false;
    }
    core::HandleGuard diskGuard(hDisk);
    DWORD bytesRet = 0;
    BOOL ok = DeviceIoControl(hDisk, IOCTL_DISK_UPDATE_PROPERTIES,
                              nullptr, 0, nullptr, 0, &bytesRet, nullptr);
    return ok != FALSE;
}

bool onlinePhysicalDisk(uint32_t diskNumber, std::wstring* outError) {
    if (outError) outError->clear();
    std::wstringstream ss;
    ss << L"select disk " << diskNumber << L"\n";
    ss << L"online disk noerr\n";
    ss << L"attributes disk clear readonly noerr\n";
    ss << L"exit\n";
    auto res = core::runDiskpartScript(ss.str(), L"vhdbootmgr_online_disk");
    updateDiskProperties(diskNumber);
    Sleep(150);
    if (res.exitCode != 0) {
        if (outError) {
            *outError = L"diskpart online disk failed (exit " + std::to_wstring(res.exitCode) +
                        L"): " + extractProcessDetail(res);
        }
        return false;
    }
    return true;
}

std::wstring buildProvisionGptLayoutScript(uint32_t diskNumber,
                                           wchar_t espLetter,
                                           wchar_t dataLetter,
                                           const std::wstring& sanitizedLabel,
                                           const std::vector<uint32_t>& deleteAutoPartitions)
{
    return buildGptLayoutScriptImpl(diskNumber, espLetter, dataLetter, sanitizedLabel,
                                    L"VHD_OS", deleteAutoPartitions, 0, false);
}

static bool queryPartitionNumbersOnDisk(uint32_t diskNumber, std::vector<uint32_t>& outPartNums,
                                        std::wstring* outErrDetail = nullptr) {
    outPartNums.clear();
    if (outErrDetail) outErrDetail->clear();
    std::wstring diskPath = L"\\\\.\\PhysicalDrive" + std::to_wstring(diskNumber);
    HANDLE hDisk = INVALID_HANDLE_VALUE;
    DWORD lastOpenErr = ERROR_SUCCESS;
    for (int openTry = 0; openTry < 4; ++openTry) {
        hDisk = CreateFileW(diskPath.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
        if (hDisk != INVALID_HANDLE_VALUE) break;
        lastOpenErr = GetLastError();
        Sleep(200);
    }
    if (hDisk == INVALID_HANDLE_VALUE) {
        std::wstring msg = L"Failed opening PhysicalDrive" + std::to_wstring(diskNumber) +
                           L": " + core::formatWin32ErrorSummary(lastOpenErr);
        LOG_ERR(L"queryPartitionNumbersOnDisk: " + msg);
        if (outErrDetail) *outErrDetail = msg;
        return false;
    }
    core::HandleGuard diskGuard(hDisk);

    constexpr DWORD kMinLayoutHeaderBytes =
        static_cast<DWORD>(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry));
    std::vector<BYTE> layoutBuffer(8192, 0);
    DWORD bytesReturned = 0;
    DWORD lastIoctlErr = ERROR_SUCCESS;
    BOOL ok = FALSE;
    bool gotGpt = false;
    for (int retryReady = 0; retryReady < 6; ++retryReady) {
        for (int attempt = 0; attempt < 5; ++attempt) {
            bytesReturned = 0;
            ok = DeviceIoControl(hDisk, IOCTL_DISK_GET_DRIVE_LAYOUT_EX,
                                 nullptr, 0,
                                 layoutBuffer.data(), static_cast<DWORD>(layoutBuffer.size()),
                                 &bytesReturned, nullptr);
            if (ok) break;
            lastIoctlErr = GetLastError();
            if (lastIoctlErr != ERROR_INSUFFICIENT_BUFFER) break;
            layoutBuffer.resize(layoutBuffer.size() * 2, 0);
        }
        if (ok && bytesReturned >= kMinLayoutHeaderBytes) {
            const auto* layoutCheck = reinterpret_cast<const DRIVE_LAYOUT_INFORMATION_EX*>(layoutBuffer.data());
            if (layoutCheck->PartitionStyle == PARTITION_STYLE_GPT) {
                gotGpt = true;
                break;
            }
        }
        Sleep(200);
    }
    if (!ok || bytesReturned < kMinLayoutHeaderBytes) {
        std::wstring msg = L"IOCTL_DISK_GET_DRIVE_LAYOUT_EX failed on PhysicalDrive" +
                           std::to_wstring(diskNumber) + L" (bytes=" + std::to_wstring(bytesReturned) +
                           L", " + core::formatWin32ErrorSummary(ok ? ERROR_BAD_LENGTH : lastIoctlErr) + L")";
        LOG_ERR(msg);
        if (outErrDetail) *outErrDetail = msg;
        return false;
    }
    const auto* layout = reinterpret_cast<const DRIVE_LAYOUT_INFORMATION_EX*>(layoutBuffer.data());
    if (!gotGpt && layout->PartitionStyle != PARTITION_STYLE_GPT) {
        std::wstring msg = L"PhysicalDrive" + std::to_wstring(diskNumber) + L" is not GPT after convert gpt.";
        LOG_ERR(msg);
        if (outErrDetail) *outErrDetail = msg;
        return false;
    }
    size_t availEntries = (bytesReturned - kMinLayoutHeaderBytes) /
                          sizeof(PARTITION_INFORMATION_EX);
    DWORD safeCount = static_cast<DWORD>((std::min)(static_cast<size_t>(layout->PartitionCount), availEntries));
    for (DWORD p = 0; p < safeCount; ++p) {
        const auto& pe = layout->PartitionEntry[p];
        if (pe.PartitionNumber == 0 || (pe.StartingOffset.QuadPart <= 0 && pe.PartitionLength.QuadPart <= 0)) {
            continue;
        }
        outPartNums.push_back(pe.PartitionNumber);
    }
    return true;
}

static bool cleanConvertGptAndCollectAutoParts(uint32_t diskNumber,
                                               const wchar_t* scriptTag,
                                               bool detailedQueryErr,
                                               std::vector<uint32_t>& outAutoParts,
                                               std::wstring* outError) {
    std::wstringstream prepScript;
    prepScript << L"select disk " << diskNumber << L"\n";
    prepScript << L"online disk noerr\n";
    prepScript << L"attributes disk clear readonly noerr\n";
    prepScript << L"clean\n";
    prepScript << L"convert gpt\n";
    prepScript << L"exit\n";

    auto prepRes = core::runDiskpartScript(prepScript.str(), scriptTag);
    if (prepRes.exitCode != 0) {
        if (outError) {
            std::wstring prefix = detailedQueryErr
                ? L"diskpart GPT conversion failed ("
                : L"diskpart GPT initialization failed (exit ";
            *outError = prefix + std::to_wstring(prepRes.exitCode) + L"): " + extractProcessDetail(prepRes);
        }
        return false;
    }

    std::wstring queryErr;
    if (!queryPartitionNumbersOnDisk(diskNumber, outAutoParts, detailedQueryErr ? &queryErr : nullptr)) {
        if (outError) {
            *outError = detailedQueryErr
                ? queryErr
                : (L"Could not inspect partition layout after convert gpt on Disk " + std::to_wstring(diskNumber) + L".");
        }
        return false;
    }
    return true;
}

bool provisionGptUefiDisk(uint32_t diskNumber, const std::wstring& ntfsLabel,
                          std::wstring& outEspDrive, std::wstring& outDataDrive,
                          std::wstring* outError,
                          const BareMetalTargetIdentity* expectedIdentity)
{
    if (outError) outError->clear();
    auto setErr = [&](const std::wstring& msg) {
        LOG_ERR(msg);
        if (outError) *outError = msg;
    };

    LOG_INFO(L"Starting automated GPT UEFI provisioning for Disk " + std::to_wstring(diskNumber));
    core::acquirePrivileges();
    outEspDrive.clear();
    outDataDrive.clear();

    // Pre-validate volume label encoding BEFORE wiping the disk so an unrepresentable label never
    // leaves the disk cleaned and unpartitioned at Step 2.
    std::wstring safeLabel = sanitizeVolumeLabel(ntfsLabel, L"VHD_DISK");
    unsigned int labelCp = CP_ACP;
    if (!core::isAnsiCodepageRepresentable(safeLabel, &labelCp)) {
        setErr(L"provisionGptUefiDisk aborted before disk wipe: volume label '" + safeLabel +
               L"' is not representable in system ANSI codepage " + std::to_wstring(labelCp));
        return false;
    }

    // Backend defense-in-depth: verify disk exists, matches expected hardware identity,
    // meets minimum GPT size (>= 560 MiB), and passes all 5 safety layers.
    auto disks = enumerateDisks();
    const PhysicalDiskInfo* diskPtr = findDiskByNumber(disks, diskNumber);
    if (!diskPtr) {
        setErr(L"provisionGptUefiDisk aborted: Physical Disk " + std::to_wstring(diskNumber) + L" not found.");
        return false;
    }
    if (expectedIdentity != nullptr) {
        const bool sameNum = (diskPtr->diskNumber == expectedIdentity->diskNumber);
        const bool sameSize = (diskPtr->sizeBytes == expectedIdentity->expectedSizeBytes);
        const bool sameModel = core::equalsIgnoreCase(core::trim(diskPtr->model), core::trim(expectedIdentity->expectedModel));
        const bool sameSerial = expectedIdentity->expectedSerial.empty() ||
                                core::equalsIgnoreCase(core::trim(diskPtr->serialNumber),
                                                       core::trim(expectedIdentity->expectedSerial));
        if (!sameNum || !sameSize || !sameModel || !sameSerial) {
            setErr(L"SAFETY BLOCK before disk wipe: Physical Disk " + std::to_wstring(diskNumber) +
                   L" changed hardware identity (model/serial/capacity mismatch). Aborted.");
            return false;
        }
    }
    constexpr uint64_t kMinProvisionGptBytes = 560ULL * 1024 * 1024;
    if (diskPtr->sizeBytes < kMinProvisionGptBytes) {
        setErr(L"provisionGptUefiDisk aborted before wipe: Physical Disk " + std::to_wstring(diskNumber) +
               L" is smaller than 560 MB (" + core::formatBytes(diskPtr->sizeBytes) +
               L"; 500 MB EFI + 16 MB MSR + NTFS volume cannot fit).");
        return false;
    }
    std::vector<uint32_t> exeBlockedDisks;
    {
        std::wstring exeDir = core::getExecutableDirectory();
        if (!exeDir.empty()) {
            exeBlockedDisks = getPhysicalDiskNumbersForPath(exeDir);
        }
    }
    auto targetVal = inspectBareMetalTargetDisk(*diskPtr, exeBlockedDisks);
    if (!targetVal.allowed) {
        setErr(L"SAFETY BLOCK: " + targetVal.blockReason);
        return false;
    }

    wchar_t espLetter = core::findFreeDriveLetter();
    if (espLetter == 0) {
        setErr(L"Cannot provision disk: No free drive letters for ESP.");
        return false;
    }

    // Allocate second drive letter for NTFS using verified free-letter lookup
    wchar_t dataLetter = core::findFreeDriveLetter(espLetter);
    if (dataLetter == 0) {
        setErr(L"Cannot provision disk: No second free drive letter for Data partition.");
        return false;
    }

    bcd::BcdManager::instance().notifyEspDiskModified(diskNumber);

    // Step 1: Wipe and convert to GPT, then inspect whether Windows auto-created an implicit MSR
    // so we never end up with duplicate 16 MB Reserved partitions.
    LOG_INFO(L"Step 1/2: Clearing Disk " + std::to_wstring(diskNumber) + L" and converting to GPT...");
    std::vector<uint32_t> autoParts;
    std::wstring step1Err;
    if (!cleanConvertGptAndCollectAutoParts(diskNumber, L"vhdbootmgr_prov_gpt", true, autoParts, &step1Err)) {
        if (!step1Err.empty()) {
            setErr(step1Err);
        }
        return false;
    }
    if (!autoParts.empty()) {
        LOG_INFO(L"Detected " + std::to_wstring(autoParts.size()) +
                 L" auto-created GPT partition(s) after convert gpt; replacing with clean 3-partition UEFI layout.");
    }

    std::wstring scriptStr = buildProvisionGptLayoutScript(diskNumber, espLetter, dataLetter, safeLabel, autoParts);

    LOG_INFO(L"Step 2/2: Creating EFI Boot (500 MB) + Reserved (16 MB) + NTFS Data partitions...");
    auto res = core::runDiskpartScript(scriptStr, L"vhdbootmgr_prov");

    if (res.exitCode != 0) {
        setErr(L"diskpart failed with exit code " + std::to_wstring(res.exitCode) + L": " + extractProcessDetail(res));
        // Clean up ESP letter if diskpart failed after assigning ESP
        unmountEspLetter(espLetter);
        return false;
    }

    outEspDrive = std::wstring(1, espLetter) + L":";
    outDataDrive = std::wstring(1, dataLetter) + L":";

    updateDiskProperties(diskNumber);

    // Wait briefly for newly formatted PnP volumes to expose in WinPE/VM storage stacks
    std::wstring espRoot = outEspDrive + L"\\";
    std::wstring dataRoot = outDataDrive + L"\\";
    for (int waitIdx = 0; waitIdx < 5; ++waitIdx) {
        if (GetFileAttributesW(espRoot.c_str()) != INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW(dataRoot.c_str()) != INVALID_FILE_ATTRIBUTES) {
            break;
        }
        Sleep(200);
    }

    // Create root \vhd directory on newly formatted NTFS partition (if volume mounted on host OS)
    if (GetFileAttributesW(dataRoot.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring vhdDir = outDataDrive + L"\\vhd";
        if (CreateDirectoryW(vhdDir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) {
            LOG_INFO(L"Created root VHD directory: " + vhdDir);
        } else {
            LOG_WARN(L"Failed to create directory " + vhdDir + L", error=" + std::to_wstring(GetLastError()));
        }
    } else {
        LOG_WARN(L"Data partition " + outDataDrive + L" is not exposed (common for multi-partition removable USB sticks on Win7/8).");
    }

    LOG_INFO(L"Provisioning completed successfully. ESP: " + outEspDrive + L", Data: " + outDataDrive);
    return true;
}

static std::wstring findFallbackBootmgfwFile(uint32_t excludeDiskNumber = UINT32_MAX) {
    core::ErrorModeGuard errGuard;
    std::error_code ec;
    auto probeFile = [&](const std::wstring& p) -> bool {
        if (p.empty() || !std::filesystem::is_regular_file(p, ec) || ec) return false;
        if (excludeDiskNumber != UINT32_MAX) {
            for (uint32_t dn : getPhysicalDiskNumbersForPath(p)) {
                if (dn == excludeDiskNumber) return false;
            }
        }
        return true;
    };

    wchar_t winDirBuf[MAX_PATH] = {};
    if (GetWindowsDirectoryW(winDirBuf, MAX_PATH) > 0) {
        std::wstring winBoot = std::wstring(winDirBuf) + L"\\Boot\\EFI\\bootmgfw.efi";
        if (probeFile(winBoot)) return winBoot;
    }

    std::wstring exeDir = core::getExecutableDirectory();
    if (!exeDir.empty()) {
        std::wstring exeBase = core::ensureTrailingBackslash(exeDir);
        if (probeFile(exeBase + L"bootmgfw.efi")) return exeBase + L"bootmgfw.efi";
        if (probeFile(exeBase + L"EFI\\Microsoft\\Boot\\bootmgfw.efi")) return exeBase + L"EFI\\Microsoft\\Boot\\bootmgfw.efi";
    }

    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        wchar_t root[4] = { static_cast<wchar_t>(L'A' + i), L':', L'\\', 0 };
        UINT dt = GetDriveTypeW(root);
        if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE && dt != DRIVE_CDROM) continue;
        std::wstring p1 = std::wstring(root) + L"EFI\\Microsoft\\Boot\\bootmgfw.efi";
        if (probeFile(p1)) return p1;
        std::wstring p2 = std::wstring(root) + L"Windows\\Boot\\EFI\\bootmgfw.efi";
        if (probeFile(p2)) return p2;
    }

    wchar_t volBuf[MAX_PATH] = {};
    HANDLE hVol = FindFirstVolumeW(volBuf, ARRAYSIZE(volBuf));
    if (hVol != INVALID_HANDLE_VALUE) {
        std::wstring foundVolFile;
        do {
            std::wstring volRoot = core::ensureTrailingBackslash(volBuf);
            UINT dt = GetDriveTypeW(volRoot.c_str());
            if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE && dt != DRIVE_CDROM) continue;
            std::wstring p1 = volRoot + L"EFI\\Microsoft\\Boot\\bootmgfw.efi";
            if (probeFile(p1)) { foundVolFile = p1; break; }
            std::wstring p2 = volRoot + L"Windows\\Boot\\EFI\\bootmgfw.efi";
            if (probeFile(p2)) { foundVolFile = p2; break; }
        } while (FindNextVolumeW(hVol, volBuf, ARRAYSIZE(volBuf)));
        FindVolumeClose(hVol);
        if (!foundVolFile.empty()) return foundVolFile;
    }
    return L"";
}

static std::wstring findBootSourceDirImpl(const wchar_t* relTemplatePath,
                                          uint32_t excludeDiskNumber = UINT32_MAX) {
    auto hasBootTemplates = [relTemplatePath, excludeDiskNumber](const std::wstring& winDir) -> bool {
        if (winDir.empty() || !core::isAsciiDriveLetter(winDir[0])) return false;
        if (excludeDiskNumber != UINT32_MAX) {
            for (uint32_t dn : getPhysicalDiskNumbersForPath(winDir)) {
                if (dn == excludeDiskNumber) return false;
            }
        }
        std::error_code ec;
        return std::filesystem::exists(winDir + relTemplatePath, ec) && !ec;
    };

    wchar_t winDirBuf[MAX_PATH] = {};
    if (GetWindowsDirectoryW(winDirBuf, MAX_PATH) > 0) {
        std::wstring curWin(winDirBuf);
        bool inWinPE = core::isWinPeEnvironment();
        if (!inWinPE && hasBootTemplates(curWin)) {
            return curWin;
        }
    }

    auto installs = scanForWindowsInstallations();
    // Prefer full mounted Windows installations over WinPE when both exist
    for (const auto& inst : installs) {
        if (!inst.isWinPE && (excludeDiskNumber == UINT32_MAX || inst.diskNumber != excludeDiskNumber) &&
            hasBootTemplates(inst.systemRoot)) {
            return inst.systemRoot;
        }
    }
    for (const auto& inst : installs) {
        if ((excludeDiskNumber == UINT32_MAX || inst.diskNumber != excludeDiskNumber) &&
            hasBootTemplates(inst.systemRoot)) {
            return inst.systemRoot;
        }
    }
    if (winDirBuf[0] != L'\0' && hasBootTemplates(winDirBuf)) {
        return winDirBuf;
    }
    return L"";
}

static std::wstring findFallbackBootmgrFile(const std::wstring& winDirSource,
                                            uint32_t excludeDiskNumber = UINT32_MAX) {
    core::ErrorModeGuard errGuard;
    std::error_code ec;
    auto probeFile = [&](const std::wstring& p) -> bool {
        if (p.empty() || !std::filesystem::is_regular_file(p, ec) || ec) return false;
        if (excludeDiskNumber != UINT32_MAX) {
            for (uint32_t dn : getPhysicalDiskNumbersForPath(p)) {
                if (dn == excludeDiskNumber) return false;
            }
        }
        return true;
    };
    if (!winDirSource.empty() && probeFile(winDirSource + L"\\Boot\\PCAT\\bootmgr")) {
        return winDirSource + L"\\Boot\\PCAT\\bootmgr";
    }
    wchar_t winDirBuf[MAX_PATH] = {};
    if (GetWindowsDirectoryW(winDirBuf, MAX_PATH) > 0) {
        if (probeFile(std::wstring(winDirBuf) + L"\\Boot\\PCAT\\bootmgr")) {
            return std::wstring(winDirBuf) + L"\\Boot\\PCAT\\bootmgr";
        }
    }
    std::wstring exeDir = core::getExecutableDirectory();
    if (!exeDir.empty()) {
        std::wstring exeBase = core::ensureTrailingBackslash(exeDir);
        if (probeFile(exeBase + L"bootmgr")) return exeBase + L"bootmgr";
    }
    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        wchar_t root[4] = { static_cast<wchar_t>(L'A' + i), L':', L'\\', 0 };
        UINT dt = GetDriveTypeW(root);
        if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE && dt != DRIVE_CDROM) continue;
        if (probeFile(std::wstring(root) + L"bootmgr")) return std::wstring(root) + L"bootmgr";
        if (probeFile(std::wstring(root) + L"Windows\\Boot\\PCAT\\bootmgr")) return std::wstring(root) + L"Windows\\Boot\\PCAT\\bootmgr";
    }
    wchar_t volBuf[MAX_PATH] = {};
    HANDLE hVol = FindFirstVolumeW(volBuf, ARRAYSIZE(volBuf));
    if (hVol != INVALID_HANDLE_VALUE) {
        std::wstring foundVolMgr;
        do {
            std::wstring volRoot = core::ensureTrailingBackslash(volBuf);
            UINT dt = GetDriveTypeW(volRoot.c_str());
            if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE && dt != DRIVE_CDROM) continue;
            if (probeFile(volRoot + L"bootmgr")) { foundVolMgr = volRoot + L"bootmgr"; break; }
            if (probeFile(volRoot + L"Windows\\Boot\\PCAT\\bootmgr")) { foundVolMgr = volRoot + L"Windows\\Boot\\PCAT\\bootmgr"; break; }
        } while (FindNextVolumeW(hVol, volBuf, ARRAYSIZE(volBuf)));
        FindVolumeClose(hVol);
        if (!foundVolMgr.empty()) return foundVolMgr;
    }
    return L"";
}

static bool acquireBootSourceDirImpl(UefiBootSource& outSource,
                                     const wchar_t* relTemplatePath,
                                     bool uefiMode,
                                     uint32_t excludeDiskNumber = UINT32_MAX) {
    outSource.winDir.clear();
    outSource.mountGuard.unmount();

    std::wstring mounted = findBootSourceDirImpl(relTemplatePath, excludeDiskNumber);
    if (!mounted.empty()) {
        outSource.winDir = mounted;
        return true;
    }

    // Check unmounted full Windows partitions in WinPE/multi-boot environments
    auto installs = scanForWindowsInstallations();
    std::error_code ec;
    for (const auto& inst : installs) {
        if (inst.isWinPE || inst.driveLetter != 0 || inst.diskNumber == UINT32_MAX || inst.partitionNumber == 0 ||
            (excludeDiskNumber != UINT32_MAX && inst.diskNumber == excludeDiskNumber)) {
            continue;
        }
        EspMountGuard probeGuard;
        wchar_t ltr = probeGuard.mountOrReuse(inst.diskNumber, inst.partitionNumber, 0, inst.volumeDevicePath);
        if (ltr == 0) continue;
        std::wstring candidateWin = std::wstring(1, ltr) + L":\\Windows";
        if (std::filesystem::exists(candidateWin + relTemplatePath, ec) && !ec) {
            outSource.winDir = candidateWin;
            outSource.mountGuard = std::move(probeGuard);
            return true;
        }
    }

    // Last resort for stripped WinPE/WinRE where \Boot\EFI or \Boot\PCAT is absent inside X:\Windows
    // yet bootmgfw.efi or bootmgr exists on non-excluded media or next to vhdbootmgr.exe
    const bool hasFallback = uefiMode
        ? !findFallbackBootmgfwFile(excludeDiskNumber).empty()
        : !findFallbackBootmgrFile(L"", excludeDiskNumber).empty();
    if (hasFallback) {
        wchar_t winDirBuf[MAX_PATH] = {};
        if (GetWindowsDirectoryW(winDirBuf, MAX_PATH) > 0) {
            outSource.winDir = winDirBuf;
            return true;
        }
    }
    return false;
}

bool acquireUefiBootSourceDir(UefiBootSource& outSource, uint32_t excludeDiskNumber) {
    return acquireBootSourceDirImpl(outSource, L"\\Boot\\EFI\\bootmgfw.efi", true, excludeDiskNumber);
}

bool acquireBiosBootSourceDir(UefiBootSource& outSource, uint32_t excludeDiskNumber) {
    return acquireBootSourceDirImpl(outSource, L"\\Boot\\PCAT\\bootmgr", false, excludeDiskNumber);
}

static bool createEmptyBcdStore(const std::wstring& bcdPath,
                                const wchar_t* bootmgrPathVal,
                                std::wstring* outError) {
    std::error_code ec;
    if (std::filesystem::exists(bcdPath, ec)) {
        SetFileAttributesW(bcdPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(bcdPath.c_str());
    }

    std::wstring bcdExe = core::resolveSystemToolPath(L"bcdedit.exe");
    auto r1 = core::runProcess(bcdExe + L" /createstore \"" + bcdPath + L"\"");
    if (r1.exitCode != 0) {
        if (outError) *outError = L"bcdedit /createstore failed: " + extractProcessDetail(r1);
        return false;
    }
    std::wstring storeArg = bcdExe + L" /store \"" + bcdPath + L"\" ";
    auto r2 = core::runProcess(storeArg + L"/create {bootmgr} /d \"Windows Boot Manager\"");
    if (r2.exitCode != 0) {
        if (outError) *outError = L"bcdedit /create {bootmgr} failed: " + extractProcessDetail(r2);
        return false;
    }
    auto rDev = core::runProcess(storeArg + L"/set {bootmgr} device boot");
    auto rPath = core::runProcess(storeArg + L"/set {bootmgr} path " + bootmgrPathVal);
    if (rDev.exitCode != 0 || rPath.exitCode != 0) {
        if (outError) {
            *outError = L"Failed configuring {bootmgr} device/path: " +
                        extractProcessDetail(rDev.exitCode != 0 ? rDev : rPath);
        }
        return false;
    }

    if (core::runProcess(storeArg + L"/create {globalsettings}").exitCode == 0) {
        core::runProcess(storeArg + L"/set {bootmgr} inherit {globalsettings}");
    }
    if (core::runProcess(storeArg + L"/create {bootloadersettings}").exitCode == 0) {
        core::runProcess(storeArg + L"/set {bootloadersettings} inherit {globalsettings}");
    }
    core::runProcess(storeArg + L"/set {bootmgr} locale en-US");
    core::runProcess(storeArg + L"/set {bootmgr} timeout 10");
    return std::filesystem::is_regular_file(bcdPath, ec) && !ec;
}

static bool fallbackCreateEmptyBcdFromBootmgfw(const std::wstring& winDirSource,
                                               wchar_t espDriveLetter,
                                               std::wstring* outError,
                                               uint32_t excludeDiskNumber = UINT32_MAX) {
    std::error_code ec;
    wchar_t upEsp = static_cast<wchar_t>(towupper(static_cast<wint_t>(espDriveLetter)));
    std::wstring espRoot = std::wstring(1, upEsp) + L":";
    uint32_t effExclude = excludeDiskNumber;
    if (effExclude == UINT32_MAX) {
        auto dks = getPhysicalDiskNumbersForPath(espRoot);
        if (!dks.empty()) effExclude = dks[0];
    }
    std::wstring msBootDir = espRoot + L"\\EFI\\Microsoft\\Boot";
    std::wstring dstBootmgfw = msBootDir + L"\\bootmgfw.efi";

    std::wstring srcBootmgfw = winDirSource + L"\\Boot\\EFI\\bootmgfw.efi";
    if (!std::filesystem::is_regular_file(srcBootmgfw, ec) || ec ||
        core::equalsIgnoreCase(srcBootmgfw, dstBootmgfw)) {
        srcBootmgfw = findFallbackBootmgfwFile(effExclude);
    }
    if (srcBootmgfw.empty() || !std::filesystem::is_regular_file(srcBootmgfw, ec) || ec ||
        core::equalsIgnoreCase(srcBootmgfw, dstBootmgfw)) {
        if (outError) *outError = L"bootmgfw.efi template file could not be found off-target in Windows\\Boot\\EFI or WinPE media.";
        return false;
    }

    std::wstring fallbackBootDir = espRoot + L"\\EFI\\Boot";
    std::filesystem::create_directories(msBootDir, ec);
    std::filesystem::create_directories(fallbackBootDir, ec);

    if (!CopyFileW(srcBootmgfw.c_str(), dstBootmgfw.c_str(), FALSE)) {
        if (outError) *outError = L"Fallback copy of bootmgfw.efi failed: " + core::formatWin32ErrorSummary(GetLastError());
        return false;
    }

    std::wstring arch = core::getHostArchitecture();
    const wchar_t* archFallbackEfi = (arch == L"arm64") ? L"bootaa64.efi"
                                   : ((arch == L"x86") ? L"bootia32.efi" : L"bootx64.efi");
    std::wstring dstFallback = fallbackBootDir + L"\\" + archFallbackEfi;
    if (!std::filesystem::exists(dstFallback, ec)) {
        CopyFileW(srcBootmgfw.c_str(), dstFallback.c_str(), TRUE);
    }

    // Best-effort copy Fonts, Resources, memtest.efi, and *.mui so bootmgr renders cleanly on UEFI GOP
    std::filesystem::path srcEfiDir = std::filesystem::path(srcBootmgfw).parent_path();
    std::filesystem::path bootBaseDir = winDirSource.empty() ? srcEfiDir : (std::filesystem::path(winDirSource) / L"Boot");
    auto copyTreeBestEffort = [](const std::filesystem::path& fromDir, const std::filesystem::path& toDir) {
        std::error_code cec;
        if (!std::filesystem::is_directory(fromDir, cec) || cec) return;
        std::filesystem::create_directories(toDir, cec);
        std::filesystem::copy(fromDir, toDir,
                              std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing,
                              cec);
    };
    copyTreeBestEffort(srcEfiDir / L"Fonts", std::filesystem::path(msBootDir) / L"Fonts");
    copyTreeBestEffort(bootBaseDir / L"Fonts", std::filesystem::path(msBootDir) / L"Fonts");
    copyTreeBestEffort(srcEfiDir / L"Resources", std::filesystem::path(msBootDir) / L"Resources");
    copyTreeBestEffort(bootBaseDir / L"Resources", std::filesystem::path(msBootDir) / L"Resources");

    if (std::filesystem::is_regular_file(srcEfiDir / L"memtest.efi", ec) && !ec) {
        CopyFileW((srcEfiDir / L"memtest.efi").c_str(), (msBootDir + L"\\memtest.efi").c_str(), TRUE);
    }
    try {
        for (const auto& entry : std::filesystem::directory_iterator(srcEfiDir, std::filesystem::directory_options::skip_permission_denied, ec)) {
            std::error_code dec;
            if (!entry.is_directory(dec) || dec) continue;
            std::wstring dname = entry.path().filename().wstring();
            if (dname.size() >= 2 && dname.size() <= 10 && dname.find(L'-') != std::wstring::npos) {
                copyTreeBestEffort(entry.path(), std::filesystem::path(msBootDir) / dname);
            }
        }
    } catch (...) {}

    return createEmptyBcdStore(msBootDir + L"\\BCD", L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi", outError);
}

bool initializeCleanWindowsEfi(const std::wstring& winDirSource,
                               wchar_t espDriveLetter,
                               std::wstring* outError,
                               bool syncFirmware,
                               uint32_t excludeDiskNumber)
{
    if (outError) outError->clear();
    if (espDriveLetter == 0) {
        if (outError) *outError = L"Invalid ESP drive letter.";
        LOG_ERR(L"initializeCleanWindowsEfi: Invalid ESP drive letter 0");
        return false;
    }

    std::error_code ec;
    if (winDirSource.empty() || !std::filesystem::exists(winDirSource, ec) || ec) {
        if (outError) *outError = L"No Windows source folder found to copy UEFI boot files.";
        LOG_ERR(L"initializeCleanWindowsEfi: Missing source Windows folder: " + winDirSource);
        return false;
    }

    std::wstring espTarget = std::wstring(1, espDriveLetter) + L":";
    uint32_t effExclude = excludeDiskNumber;
    if (effExclude == UINT32_MAX) {
        auto dks = getPhysicalDiskNumbersForPath(espTarget);
        if (!dks.empty()) effExclude = dks[0];
    }
    std::wstring bcdPath = espTarget + L"\\EFI\\Microsoft\\Boot\\BCD";

    LOG_INFO(L"Initializing clean Windows EFI (no boot entries) from '" + winDirSource + L"' onto " + espTarget +
             (syncFirmware ? L" [firmware sync]" : L" [/nofirmwaresync]"));
    core::ProcessResult bcdbootRes;
    if (!runBcdBootUefi(winDirSource, espTarget, false, false, syncFirmware, false, bcdbootRes)) {
        std::wstring detail = extractProcessDetail(bcdbootRes);
        if (core::isWinPeRamdiskPath(winDirSource) || !findFallbackBootmgfwFile(effExclude).empty()) {
            LOG_WARN(L"bcdboot failed (" + detail + L"); attempting direct bootmgfw + bcdedit /createstore fallback.");
            std::wstring fbErr;
            if (fallbackCreateEmptyBcdFromBootmgfw(winDirSource, espDriveLetter, &fbErr, effExclude)) {
                LOG_INFO(L"Clean Windows EFI initialized via bootmgfw fallback at " + espTarget);
                return true;
            }
            if (!fbErr.empty()) detail += L" | Fallback: " + fbErr;
        }
        if (outError) *outError = L"bcdboot failed (exit " + std::to_wstring(bcdbootRes.exitCode) + L"): " + detail;
        LOG_ERR(L"initializeCleanWindowsEfi: bcdboot failed: " + detail);
        return false;
    }

    if (!std::filesystem::exists(bcdPath, ec) || ec) {
        if (outError) *outError = L"BCD store was not created at " + bcdPath;
        LOG_ERR(L"initializeCleanWindowsEfi: BCD store missing at " + bcdPath);
        return false;
    }

    if (!stripOsLoaderEntriesFromStore(bcdPath)) {
        if (outError) *outError = L"EFI boot files installed, but clearing auto-created OS entries from BCD failed.";
        return false;
    }

    LOG_INFO(L"Clean Windows EFI initialized with 0 OS boot entries at " + espTarget);
    return true;
}

static bool fallbackCreateEmptyMbrFromBootmgr(const std::wstring& winDirSource,
                                              wchar_t bootDriveLetter,
                                              bool createBcdStore,
                                              std::wstring* outError,
                                              uint32_t excludeDiskNumber = UINT32_MAX) {
    std::wstring bootTarget = std::wstring(1, bootDriveLetter) + L":";
    uint32_t effExclude = excludeDiskNumber;
    if (effExclude == UINT32_MAX) {
        auto dks = getPhysicalDiskNumbersForPath(bootTarget);
        if (!dks.empty()) effExclude = dks[0];
    }
    std::wstring srcBootmgr = findFallbackBootmgrFile(winDirSource, effExclude);
    if (srcBootmgr.empty()) {
        if (outError) *outError = L"bootmgr template file could not be found off-target in Windows\\Boot\\PCAT or boot media.";
        return false;
    }

    std::wstring dstBootmgr = bootTarget + L"\\bootmgr";
    if (!core::equalsIgnoreCase(srcBootmgr, dstBootmgr)) {
        SetFileAttributesW(dstBootmgr.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!CopyFileW(srcBootmgr.c_str(), dstBootmgr.c_str(), FALSE)) {
            if (outError) *outError = L"Fallback copy of bootmgr failed: " + core::formatWin32ErrorSummary(GetLastError());
            return false;
        }
        SetFileAttributesW(dstBootmgr.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_READONLY);
    }

    if (!createBcdStore) {
        return true;
    }

    std::error_code ec;
    std::wstring bootDir = bootTarget + L"\\Boot";
    std::filesystem::create_directories(bootDir, ec);
    SetFileAttributesW(bootDir.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    return createEmptyBcdStore(bootDir + L"\\BCD", L"\\bootmgr", outError);
}

bool initializeCleanWindowsMbr(const std::wstring& winDirSource,
                               wchar_t bootDriveLetter,
                               std::wstring* outError,
                               const std::wstring& fallbackMediaPath)
{
    if (outError) outError->clear();
    if (bootDriveLetter == 0 || !core::isAsciiDriveLetter(bootDriveLetter)) {
        if (outError) *outError = L"Invalid Legacy BIOS boot partition drive letter.";
        LOG_ERR(L"initializeCleanWindowsMbr: Invalid boot drive letter");
        return false;
    }

    std::error_code ec;
    if (winDirSource.empty() || !std::filesystem::exists(winDirSource, ec) || ec) {
        if (outError) *outError = L"No Windows source folder found to copy Legacy BIOS boot files.";
        LOG_ERR(L"initializeCleanWindowsMbr: Missing source Windows folder: " + winDirSource);
        return false;
    }

    if (resolveBootsectCommand(fallbackMediaPath, true).empty()) {
        if (outError) {
            *outError = L"Compatible bootsect.exe was not found in System32, X:\\sources, or installation media; "
                        L"cannot configure Legacy BIOS MBR boot code.";
        }
        return false;
    }

    wchar_t upLtr = static_cast<wchar_t>(towupper(static_cast<wint_t>(bootDriveLetter)));
    std::wstring bootTarget = std::wstring(1, upLtr) + L":";
    auto bootDks = getPhysicalDiskNumbersForPath(bootTarget);
    uint32_t excludeDisk = !bootDks.empty() ? bootDks[0] : UINT32_MAX;
    std::wstring bcdPath = bootTarget + L"\\Boot\\BCD";

    LOG_INFO(L"Initializing clean Legacy BIOS MBR boot store (0 entries) from '" + winDirSource + L"' onto " + bootTarget);
    core::ProcessResult bcdbootRes;
    bool bcdbootOk = runBcdBootBios(winDirSource, bootTarget, false, bcdbootRes);
    bool usedFallback = false;
    if (!bcdbootOk) {
        std::wstring fbErr;
        if (fallbackCreateEmptyMbrFromBootmgr(winDirSource, upLtr, true, &fbErr, excludeDisk)) {
            LOG_WARN(L"bcdboot /f BIOS failed; initialized MBR store via bootmgr + bcdedit /createstore fallback.");
            bcdbootOk = true;
            usedFallback = true;
        } else {
            std::wstring detail = extractProcessDetail(bcdbootRes);
            if (!fbErr.empty()) detail += L" | Fallback: " + fbErr;
            if (outError) *outError = L"bcdboot /f BIOS failed (exit " + std::to_wstring(bcdbootRes.exitCode) + L"): " + detail;
            LOG_ERR(L"initializeCleanWindowsMbr: bcdboot failed: " + detail);
            return false;
        }
    }

    if (!writeMbrBootSector(bootTarget, fallbackMediaPath, outError)) {
        return false;
    }

    if (!std::filesystem::exists(bcdPath, ec) || ec) {
        if (outError) *outError = L"BCD store was not created at " + bcdPath;
        LOG_ERR(L"initializeCleanWindowsMbr: BCD store missing at " + bcdPath);
        return false;
    }

    if (!usedFallback && !stripOsLoaderEntriesFromStore(bcdPath)) {
        if (outError) *outError = L"BIOS boot files installed, but clearing auto-created OS entries from BCD failed.";
        return false;
    }

    LOG_INFO(L"Clean Legacy BIOS MBR boot store initialized with 0 OS boot entries at " + bootTarget);
    return true;
}

bool refreshMbrBootFiles(const std::wstring& winDirSource,
                         wchar_t bootDriveLetter,
                         std::wstring* outError,
                         const std::wstring& fallbackMediaPath)
{
    if (outError) outError->clear();
    if (!core::isAsciiDriveLetter(bootDriveLetter)) {
        if (outError) *outError = L"Invalid Legacy BIOS boot partition drive letter.";
        return false;
    }
    if (resolveBootsectCommand(fallbackMediaPath, true).empty()) {
        if (outError) {
            *outError = L"Compatible bootsect.exe was not found in System32, X:\\sources, or installation media.";
        }
        return false;
    }
    wchar_t upLtr = static_cast<wchar_t>(towupper(static_cast<wint_t>(bootDriveLetter)));
    std::wstring bootTarget = std::wstring(1, upLtr) + L":";
    auto bootDks = getPhysicalDiskNumbersForPath(bootTarget);
    uint32_t excludeDisk = !bootDks.empty() ? bootDks[0] : UINT32_MAX;
    std::wstring bcdPath = bootTarget + L"\\Boot\\BCD";
    std::error_code ec;

    // Back up existing valid MBR BCD so bcdboot does not inject unrelated entries; reject live locked stores safely
    std::wstring keepTmp;
    if (std::filesystem::is_regular_file(bcdPath, ec) && !ec) {
        if (isFileSharingLocked(bcdPath)) {
            if (outError) {
                *outError = L"Target MBR BIOS BCD store is currently locked by the running Windows OS; cannot refresh boot files safely.";
            }
            return false;
        }
        keepTmp = core::ensureTrailingBackslash(core::getTempDirectory()) +
                  L"vhdbootmgr_keep_mbr_bcd_" + std::to_wstring(GetCurrentProcessId()) + L".bcd";
        core::forceDeleteFile(keepTmp);
        if (CopyFileW(bcdPath.c_str(), keepTmp.c_str(), FALSE)) {
            std::wstring bcdExe = core::resolveSystemToolPath(L"bcdedit.exe");
            auto valRes = core::runProcess(bcdExe + L" /store \"" + keepTmp + L"\" /enum BOOTMGR /v");
            core::cleanupHiveTransactionLogs(keepTmp);
            if (valRes.exitCode != 0) {
                LOG_WARN(L"Existing MBR BCD failed integrity check; rebuilding clean MBR \\Boot\\BCD: " + bcdPath);
                core::forceDeleteFile(keepTmp);
                keepTmp.clear();
            }
        } else {
            keepTmp.clear();
        }
    }

    core::ProcessResult bcdbootRes;
    if (!runBcdBootBios(winDirSource, bootTarget, false, bcdbootRes)) {
        std::wstring fbErr;
        if (!fallbackCreateEmptyMbrFromBootmgr(winDirSource, upLtr, keepTmp.empty(), &fbErr, excludeDisk)) {
            if (!keepTmp.empty()) {
                core::forceDeleteFile(keepTmp);
            }
            if (outError) {
                *outError = L"bcdboot /f BIOS failed (exit " + std::to_wstring(bcdbootRes.exitCode) + L")" +
                            (fbErr.empty() ? L"." : (L": " + fbErr));
            }
            return false;
        }
    }
    if (!keepTmp.empty()) {
        DWORD attrs = GetFileAttributesW(bcdPath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            SetFileAttributesW(bcdPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        }
        CopyFileW(keepTmp.c_str(), bcdPath.c_str(), FALSE);
        core::forceDeleteFile(keepTmp);
    }
    return writeMbrBootSector(bootTarget, fallbackMediaPath, outError);
}

static std::wstring allocateUniquePreBackupPath(const std::wstring& bakDir, const std::wstring& stemPrefix) {
    std::wstring stamp = formatCurrentTimestampCompact();
    std::wstring base = core::ensureTrailingBackslash(bakDir) + stemPrefix + stamp;
    std::error_code ec;
    std::wstring first = base + L".bcd.bak";
    if (!std::filesystem::exists(first, ec) && !ec) {
        return first;
    }
    for (int seq = 1; seq <= 999; ++seq) {
        std::wstringstream ss;
        ss << base << L"_" << std::setfill(L'0') << std::setw(2) << seq << L".bcd.bak";
        std::wstring cand = ss.str();
        if (!std::filesystem::exists(cand, ec) && !ec) {
            return cand;
        }
    }
    return first;
}

static void prunePreMutationEspBackups(const std::wstring& bakDir, size_t maxKeep = 20) {
    if (bakDir.empty() || maxKeep == 0) return;
    std::error_code ec;
    if (!std::filesystem::is_directory(bakDir, ec) || ec) return;
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    try {
        std::filesystem::directory_iterator it(bakDir, std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::directory_iterator end;
        while (!ec && it != end) {
            std::error_code fec;
            if (it->is_regular_file(fec) && !fec) {
                std::wstring fn = it->path().filename().wstring();
                if (core::startsWithIgnoreCase(fn, L"vhdbootmgr_pre_") &&
                    core::hasExtensionIgnoreCase(fn, L".bcd.bak")) {
                    auto lwt = std::filesystem::last_write_time(it->path(), fec);
                    files.emplace_back(fec ? std::filesystem::file_time_type::min() : lwt, it->path());
                }
            }
            it.increment(ec);
        }
    } catch (...) {}
    if (files.size() <= maxKeep) return;
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return core::toLower(a.second.filename().wstring()) > core::toLower(b.second.filename().wstring());
    });
    for (size_t i = maxKeep; i < files.size(); ++i) {
        SetFileAttributesW(files[i].second.c_str(), FILE_ATTRIBUTE_NORMAL);
        std::filesystem::remove(files[i].second, ec);
    }
}

static bool initializeEmptyBootStorePreserveOthers(bool uefi,
                                                   uint32_t diskNumber,
                                                   uint32_t partNumber,
                                                   const std::wstring& winDirSource,
                                                   wchar_t bootDriveLetter,
                                                   bool syncFirmware,
                                                   const std::wstring& fallbackMediaPath,
                                                   std::wstring* outBackupPath,
                                                   std::wstring* outError,
                                                   uint32_t excludeDiskNumber = UINT32_MAX)
{
    if (outBackupPath) outBackupPath->clear();
    if (outError) outError->clear();

    if (!core::isAsciiDriveLetter(bootDriveLetter)) {
        if (outError) *outError = uefi ? L"Invalid ESP drive letter." : L"Invalid Legacy BIOS boot partition drive letter.";
        return false;
    }

    wchar_t upLtr = static_cast<wchar_t>(towupper(static_cast<wint_t>(bootDriveLetter)));
    std::wstring bcdPath = std::wstring(1, upLtr) + (uefi ? L":\\EFI\\Microsoft\\Boot\\BCD" : L":\\Boot\\BCD");
    std::error_code ec;
    if (std::filesystem::is_regular_file(bcdPath, ec) && !ec) {
        if (isFileSharingLocked(bcdPath)) {
            if (outError) {
                *outError = std::wstring(uefi ? L"Target EFI" : L"Target MBR BIOS") +
                            L" BCD hive on Disk " + std::to_wstring(diskNumber) +
                            L" Part " + std::to_wstring(partNumber) +
                            L" is locked by the running Windows OS.\nRun from WinPE or use [4] Boot Menu instead.";
            }
            return false;
        }

        std::wstring bakDir = bcd::BcdManager::getBackupsDirectory();
        std::error_code ecDir;
        std::filesystem::create_directories(bakDir, ecDir);
        std::wstring stemPrefix = std::wstring(uefi ? L"vhdbootmgr_pre_empty_efi_d" : L"vhdbootmgr_pre_empty_mbr_d") +
                                  std::to_wstring(diskNumber) + L"_p" + std::to_wstring(partNumber) + L"_";
        std::wstring bakPath = allocateUniquePreBackupPath(bakDir, stemPrefix);
        SetFileAttributesW(bakPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!CopyFileW(bcdPath.c_str(), bakPath.c_str(), FALSE)) {
            DWORD err = GetLastError();
            if (outError) {
                *outError = L"Failed to back up existing " + std::wstring(uefi ? L"ESP" : L"MBR") +
                            L" BCD to " + bakPath +
                            L" (" + core::formatWin32ErrorSummary(err) + L"). Aborted safely.";
            }
            return false;
        }
        SetFileAttributesW(bakPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        prunePreMutationEspBackups(bakDir);
        if (outBackupPath) *outBackupPath = bakPath;
        LOG_INFO(std::wstring(L"Backed up pre-empty-init ") + (uefi ? L"ESP" : L"MBR") + L" BCD to: " + bakPath);
    }

    bool ok = uefi
        ? initializeCleanWindowsEfi(winDirSource, upLtr, outError, syncFirmware,
                                    excludeDiskNumber != UINT32_MAX ? excludeDiskNumber : diskNumber)
        : initializeCleanWindowsMbr(winDirSource, upLtr, outError, fallbackMediaPath);
    if (!ok) {
        return false;
    }
    flushVolumeWriteCache(upLtr);
    return true;
}

bool initializeEmptyEspPreserveOthers(uint32_t diskNumber,
                                      uint32_t espPartNumber,
                                      const std::wstring& winDirSource,
                                      wchar_t espDriveLetter,
                                      bool syncFirmware,
                                      std::wstring* outBackupPath,
                                      std::wstring* outError,
                                      uint32_t excludeDiskNumber)
{
    return initializeEmptyBootStorePreserveOthers(
        true, diskNumber, espPartNumber, winDirSource, espDriveLetter,
        syncFirmware, L"", outBackupPath, outError, excludeDiskNumber);
}

bool initializeEmptyMbrPreserveOthers(uint32_t diskNumber,
                                      uint32_t partNumber,
                                      const std::wstring& winDirSource,
                                      wchar_t bootDriveLetter,
                                      std::wstring* outBackupPath,
                                      std::wstring* outError,
                                      const std::wstring& fallbackMediaPath)
{
    return initializeEmptyBootStorePreserveOthers(
        false, diskNumber, partNumber, winDirSource, bootDriveLetter,
        false, fallbackMediaPath, outBackupPath, outError);
}

bool setMbrPartitionActive(uint32_t diskNumber,
                           uint32_t partNumber,
                           std::wstring* outError)
{
    if (outError) outError->clear();
    auto disks = enumerateDisks();
    const PhysicalDiskInfo* dPtr = findDiskByNumber(disks, diskNumber);
    const PartitionInfo* pPtr = dPtr ? findPartitionByNumber(*dPtr, partNumber) : nullptr;
    if (!dPtr || !pPtr) {
        if (outError) *outError = L"Target partition not found on Disk " + std::to_wstring(diskNumber) + L".";
        return false;
    }
    if (dPtr->isWinPeBootMedia) {
        if (outError) *outError = L"SAFETY BLOCK: Refusing to alter Active flag on live WinPE boot media.";
        return false;
    }
    if (dPtr->partStyle != PartitionStyle::MBR) {
        if (outError) *outError = L"Only MBR disks support setting an Active partition.";
        return false;
    }
    if (pPtr->isLogical) {
        if (outError) *outError = L"MBR logical partitions cannot be marked Active; select a primary MBR partition.";
        return false;
    }
    if (isLinuxOrForeignPartition(*pPtr)) {
        if (outError) *outError = L"Refusing to mark a foreign/Linux or locked BitLocker partition Active.";
        return false;
    }
    if (pPtr->isMbrActive) {
        return true;
    }

    bcd::BcdManager::instance().notifyEspDiskModified(diskNumber);
    std::wstringstream ss;
    ss << L"select disk " << diskNumber << L"\n";
    ss << L"online disk noerr\n";
    ss << L"select partition " << partNumber << L"\n";
    ss << L"active\n";
    ss << L"exit\n";
    auto res = core::runDiskpartScript(ss.str(), L"vhdbootmgr_mbr_active");
    if (res.exitCode != 0) {
        if (outError) {
            *outError = L"diskpart active failed (exit " + std::to_wstring(res.exitCode) + L"): " +
                        extractProcessDetail(res);
        }
        return false;
    }
    updateDiskProperties(diskNumber);
    LOG_INFO(L"Marked Disk " + std::to_wstring(diskNumber) + L" Part " + std::to_wstring(partNumber) + L" Active (MBR).");
    return true;
}

std::wstring normalizeLocateVhdPath(const std::wstring& rawPath) {
    return L"\\" + core::extractVhdRelativePath(rawPath, nullptr, true);
}

static bool inspectAndBackupExistingEspBcd(const std::wstring& bcdPath,
                                           const std::wstring& bcdExePrefix,
                                           const std::wstring& bcdStorePrefix,
                                           const wchar_t* backupPrefix,
                                           const wchar_t* contextLabel,
                                           bool& outIsActiveLocked,
                                           bool& outHadExistingOsEntries)
{
    outIsActiveLocked = false;
    outHadExistingOsEntries = false;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(bcdPath, ec) || ec) {
        return true;
    }

    if (isFileSharingLocked(bcdPath)) {
        outIsActiveLocked = true;
        outHadExistingOsEntries = true;
        LOG_INFO(std::wstring(contextLabel) + L" target ESP hosts the active kernel-locked BCD; preserving existing entries with /d.");
    }

    std::wstring bakDir = core::ensureTrailingBackslash(bcd::BcdManager::getBackupsDirectory());
    std::error_code ecDir;
    std::filesystem::create_directories(bakDir, ecDir);
    std::wstring bakPath = allocateUniquePreBackupPath(bakDir, backupPrefix);
    bool backupOk = false;
    if (CopyFileW(bcdPath.c_str(), bakPath.c_str(), FALSE)) {
        SetFileAttributesW(bakPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        prunePreMutationEspBackups(bakDir);
        backupOk = true;
        LOG_INFO(std::wstring(L"Backed up existing ESP BCD before ") + contextLabel + L" to: " + bakPath);
    } else if (outIsActiveLocked) {
        DeleteFileW(bakPath.c_str());
        if (core::runProcess(bcdExePrefix + L"/export \"" + bakPath + L"\"").exitCode == 0) {
            SetFileAttributesW(bakPath.c_str(), FILE_ATTRIBUTE_NORMAL);
            prunePreMutationEspBackups(bakDir);
            backupOk = true;
            LOG_INFO(std::wstring(L"Exported active ESP BCD backup before ") + contextLabel + L" to: " + bakPath);
        } else {
            LOG_ERR(std::wstring(L"Could not back up pre-") + contextLabel + L" active ESP BCD: " + bakPath);
        }
    } else {
        LOG_ERR(std::wstring(L"Could not copy pre-") + contextLabel + L" ESP BCD backup: error=" + std::to_wstring(GetLastError()));
    }

    // Distinguish a clean 0-entry BCD (even with stale {bootmgr} default/displayorder)
    // from a populated BCD containing real OSLOADER entries
    if (!outHadExistingOsEntries) {
        std::wstring effectivePrefix = outIsActiveLocked ? bcdExePrefix : bcdStorePrefix;
        auto osEnumRes = core::runProcess(effectivePrefix + L"/enum OSLOADER /v");
        if (osEnumRes.exitCode == 0 && !extractOsLoaderIdentifiersFromBcdOutput(osEnumRes.stdoutStr).empty()) {
            outHadExistingOsEntries = true;
        }
    }
    return backupOk;
}

bool scaffoldUefiBootloader(const std::wstring& winDirSource, wchar_t espDriveLetter,
                            const std::wstring& relativeVhdPath,
                            const std::wstring& entryDescription,
                            bool syncFirmware,
                            uint32_t excludeDiskNumber)
{
    LOG_INFO(L"Scaffolding UEFI bootloader from Windows source '" + winDirSource +
             L"' to ESP " + std::wstring(1, espDriveLetter) + L": (Target VHD: " + relativeVhdPath + L")");

    if (espDriveLetter == 0) {
        LOG_ERR(L"Invalid ESP drive letter: 0");
        return false;
    }

    std::wstring cleanRelPath = normalizeLocateVhdPath(relativeVhdPath);
    if (cleanRelPath.size() <= 1 || cleanRelPath == L"\\") {
        LOG_ERR(L"Invalid empty target VHD relative path: '" + relativeVhdPath + L"'");
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::exists(winDirSource, ec) || ec) {
        LOG_ERR(L"Source Windows folder not found: " + winDirSource);
        return false;
    }

    std::wstring espTarget = std::wstring(1, espDriveLetter) + L":";
    std::wstring bcdPath = espTarget + L"\\EFI\\Microsoft\\Boot\\BCD";
    std::wstring bcdExePrefix = core::resolveSystemToolPath(L"bcdedit.exe") + L" ";
    std::wstring bcdStorePrefix = bcdExePrefix + L"/store \"" + bcdPath + L"\" ";
    bool isActiveLockedBcd = false;
    bool hadExistingOsEntries = false;
    if (!inspectAndBackupExistingEspBcd(
            bcdPath, bcdExePrefix, bcdStorePrefix,
            L"vhdbootmgr_pre_scaffold_", L"scaffold",
            isActiveLockedBcd, hadExistingOsEntries)) {
        LOG_ERR(L"Aborting UEFI scaffold because pre-mutation backup of existing ESP BCD failed: " + bcdPath);
        return false;
    }

    std::wstring effectiveBcdPrefix = isActiveLockedBcd ? bcdExePrefix : bcdStorePrefix;

    std::vector<std::wstring> preScaffoldOsIds;
    std::wstring preScaffoldDefault;
    if (hadExistingOsEntries && isActiveLockedBcd) {
        auto preOsRes = core::runProcess(effectiveBcdPrefix + L"/enum OSLOADER /v");
        if (preOsRes.exitCode == 0) {
            preScaffoldOsIds = extractOsLoaderIdentifiersFromBcdOutput(preOsRes.stdoutStr);
        }
        auto preBmRes = core::runProcess(effectiveBcdPrefix + L"/enum {bootmgr} /v");
        if (preBmRes.exitCode == 0) {
            bcd::BcdBootMgr bm;
            std::vector<bcd::BcdEntry> bmDummy;
            bcd::BcdManager::parseEnumOutput(preBmRes.stdoutStr, L"", bm, bmDummy);
            preScaffoldDefault = bm.defaultGuid;
        }
    }

    // Preserve an existing populated external ESP BCD store intact (no spurious host C:/G: entries added by bcdboot).
    // Never run host `bcdedit /export` when !isActiveLockedBcd because `bcdedit /export` only exports the host active store.
    std::wstring preservedBcdTmp;
    if (hadExistingOsEntries && !isActiveLockedBcd) {
        std::wstring tempDir = core::ensureTrailingBackslash(core::getTempDirectory());
        preservedBcdTmp = tempDir + L"vhdbootmgr_keep_bcd_" + std::to_wstring(GetCurrentProcessId()) + L".bcd";
        core::forceDeleteFile(preservedBcdTmp);
        if (!CopyFileW(bcdPath.c_str(), preservedBcdTmp.c_str(), FALSE)) {
            preservedBcdTmp.clear();
        }
    }
    struct TempBcdKeepCleanup {
        std::wstring path;
        ~TempBcdKeepCleanup() {
            if (!path.empty()) {
                core::forceDeleteFile(path);
            }
        }
    } keepCleanup{ preservedBcdTmp };

    auto restorePreservedBcd = [&]() {
        if (preservedBcdTmp.empty()) return;
        DWORD bcdAttrs = GetFileAttributesW(bcdPath.c_str());
        if (bcdAttrs != INVALID_FILE_ATTRIBUTES &&
            (bcdAttrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) {
            SetFileAttributesW(bcdPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        }
        bool restoredBcd = (CopyFileW(preservedBcdTmp.c_str(), bcdPath.c_str(), FALSE) != FALSE);
        core::cleanupHiveTransactionLogs(bcdPath);
        if (bcdAttrs != INVALID_FILE_ATTRIBUTES && (bcdAttrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) {
            SetFileAttributesW(bcdPath.c_str(), bcdAttrs & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
        }
        if (!restoredBcd) {
            LOG_WARN(L"Could not restore pre-bcdboot ESP BCD snapshot; existing BCD may include a refreshed OS loader entry.");
        }
    };

    uint32_t effExclude = excludeDiskNumber;
    if (effExclude == UINT32_MAX) {
        auto dks = getPhysicalDiskNumbersForPath(espTarget);
        if (!dks.empty()) effExclude = dks[0];
    }

    // 1. Run bcdboot to copy EFI files (preserving {default} ONLY when OS entries already exist)
    core::ProcessResult bcdbootRes;
    bool bcdbootOk = runBcdBootUefi(winDirSource, espTarget, hadExistingOsEntries, false, syncFirmware, false, bcdbootRes);
    if (!bcdbootOk && core::isWinPeEnvironment()) {
        std::wstring winPeWin = core::stripTrailingSlashes(core::getWindowsDriveRoot() + L"Windows");
        if (!winPeWin.empty() && !core::equalsIgnoreCase(winPeWin, core::stripTrailingSlashes(winDirSource)) &&
            std::filesystem::exists(winPeWin + L"\\Boot\\EFI\\bootmgfw.efi", ec)) {
            LOG_WARN(L"bcdboot failed from primary source; retrying with WinPE Windows fallback: " + winPeWin);
            bcdbootOk = runBcdBootUefi(winPeWin, espTarget, hadExistingOsEntries, false, syncFirmware, false, bcdbootRes);
        }
    }
    if (!bcdbootOk && (!hadExistingOsEntries || !preservedBcdTmp.empty())) {
        std::wstring fbErr;
        if (fallbackCreateEmptyBcdFromBootmgfw(winDirSource, espDriveLetter, &fbErr, effExclude)) {
            LOG_WARN(L"bcdboot failed; initialized base ESP store via direct bootmgfw fallback: " + espTarget);
            bcdbootOk = true;
        }
    }
    if (!bcdbootOk) {
        restorePreservedBcd();
        LOG_ERR(L"bcdboot failed: " + bcdbootRes.stderrStr + L" " + bcdbootRes.stdoutStr);
        return false;
    }
    if (hadExistingOsEntries && isActiveLockedBcd && !preScaffoldOsIds.empty()) {
        // Active locked BCD cannot be overwritten via CopyFileW; prune any temporary OSLOADER entry added by bcdboot
        auto postOsRes = core::runProcess(effectiveBcdPrefix + L"/enum OSLOADER /v");
        if (postOsRes.exitCode == 0) {
            auto postOsIds = extractOsLoaderIdentifiersFromBcdOutput(postOsRes.stdoutStr);
            for (const auto& gid : postOsIds) {
                bool existed = std::any_of(preScaffoldOsIds.begin(), preScaffoldOsIds.end(),
                                           [&](const std::wstring& prev) {
                                               return core::equalsIgnoreCase(prev, gid);
                                           });
                if (!existed) {
                    core::runProcess(effectiveBcdPrefix + L"/delete " + gid);
                }
            }
        }
        if (!preScaffoldDefault.empty()) {
            core::runProcess(effectiveBcdPrefix + L"/default " + preScaffoldDefault);
        }
    }
    restorePreservedBcd();
    LOG_INFO(L"bcdboot populated EFI files successfully.");

    // 2. Validate that the BCD store exists on the ESP
    if (!std::filesystem::exists(bcdPath, ec) || ec) {
        LOG_ERR(L"BCD store file not found after bcdboot: " + bcdPath);
        return false;
    }

    // 3. Configure [locate] UEFI VHD/VHDX entry: add a new OS loader if OS entries already existed
    //    (preserving {default}), or configure {default} (clearing broken dangling {default} if none exists).
    std::wstring locateTarget = L"[locate]" + cleanRelPath;
    core::runProcess(effectiveBcdPrefix + L"/set {bootmgr} timeout 10");

    bool isLegacyVhd = core::hasExtensionIgnoreCase(cleanRelPath, L".vhd");
    std::wstring effectiveDesc = core::trim(entryDescription);
    if (effectiveDesc.empty()) {
        std::wstring stem = std::filesystem::path(cleanRelPath).stem().wstring();
        if (!stem.empty()) {
            effectiveDesc = stem + (isLegacyVhd ? L" (VHD UEFI)" : L" (VHDX UEFI)");
        }
    }
    std::wstring safeDesc = core::sanitizeCliArgText(effectiveDesc, L"Windows VHD (Native UEFI Boot)");

    std::wstring targetEntryGuid = L"{default}";
    bool createFreshEntry = hadExistingOsEntries;
    if (!hadExistingOsEntries) {
        if (!isActiveLockedBcd) {
            auto bmChk = core::runProcess(effectiveBcdPrefix + L"/enum BOOTMGR /v");
            if (bmChk.exitCode == 0) {
                bcd::BcdBootMgr bm;
                std::vector<bcd::BcdEntry> bmDummy;
                bcd::BcdManager::parseEnumOutput(bmChk.stdoutStr, L"", bm, bmDummy);
                if (!bm.defaultGuid.empty() && core::runProcess(effectiveBcdPrefix + L"/enum {default} /v").exitCode != 0) {
                    core::runProcess(effectiveBcdPrefix + L"/deletevalue {bootmgr} default");
                }
            }
        }
        if (core::runProcess(effectiveBcdPrefix + L"/enum {default} /v").exitCode != 0) {
            createFreshEntry = true;
        }
    }

    bool createdNewForEmptyStore = false;
    if (createFreshEntry) {
        auto createRes = core::runProcess(effectiveBcdPrefix + L"/create /d \"" + safeDesc + L"\" /application osloader");
        std::wstring createdGuid = (createRes.exitCode == 0) ? extractGuidFromBcdOutput(createRes.stdoutStr) : L"";
        if (createdGuid.empty()) {
            LOG_ERR(L"Failed creating new OS loader entry in ESP BCD " + bcdPath + L": " + createRes.stderrStr);
            return false;
        }
        targetEntryGuid = createdGuid;
        createdNewForEmptyStore = !hadExistingOsEntries;
        LOG_INFO(L"Created new VHD entry " + targetEntryGuid + L" in ESP BCD");
    }

    bcd::VhdOsLoaderConfig cfg;
    cfg.guid = targetEntryGuid;
    cfg.deviceTarget = L"vhd=" + locateTarget;
    cfg.loaderPath = L"\\Windows\\System32\\winload.efi";
    cfg.description = safeDesc;
    cfg.applyWin8PlusSettings = !isLegacyVhd;
    cfg.rollbackDeleteOnFailure = createFreshEntry;
    cfg.fallbackLocaleOnMissingInherit = true;
    cfg.requireDisplayOrderSuccess = true;
    if (!bcd::BcdManager::configureVhdOsLoaderEntry(effectiveBcdPrefix, cfg)) {
        LOG_ERR(L"bcdedit failed configuring " + targetEntryGuid + L" entry in target BCD: " + bcdPath);
        return false;
    }
    if (createdNewForEmptyStore) {
        core::runProcess(effectiveBcdPrefix + L"/default " + targetEntryGuid);
    }

    LOG_INFO(L"Applied UEFI portability patches to target BCD: " + bcdPath);
    return true;
}

static bool repairStandardWindowsBootStore(bool uefi,
                                           const std::wstring& winDirSource,
                                           wchar_t bootDriveLetter,
                                           const std::wstring& entryDescription,
                                           bool syncFirmware,
                                           const std::wstring& fallbackMediaPath,
                                           std::wstring* outError)
{
    if (outError) outError->clear();
    LOG_INFO(std::wstring(L"Repairing/installing standard Windows ") +
             (uefi ? L"UEFI" : L"Legacy BIOS MBR") + L" boot files from '" + winDirSource +
             L"' onto " + std::wstring(1, bootDriveLetter) + L":");

    if (bootDriveLetter == 0 || !core::isAsciiDriveLetter(bootDriveLetter)) {
        if (outError) *outError = uefi ? L"Invalid EFI System Partition drive letter."
                                       : L"Invalid Legacy BIOS boot partition drive letter.";
        return false;
    }

    std::error_code ec;
    if (winDirSource.empty() || !std::filesystem::exists(winDirSource, ec) || ec) {
        if (outError) *outError = L"Source Windows folder was not found: " + winDirSource;
        LOG_ERR(std::wstring(uefi ? L"repairStandardWindowsEfi" : L"repairStandardWindowsMbr") +
                L": missing source folder " + winDirSource);
        return false;
    }

    std::wstring bootTarget = std::wstring(1, static_cast<wchar_t>(towupper(static_cast<wint_t>(bootDriveLetter)))) + L":";
    std::wstring bcdPath = bootTarget + (uefi ? L"\\EFI\\Microsoft\\Boot\\BCD" : L"\\Boot\\BCD");
    std::wstring bcdExePrefix = core::resolveSystemToolPath(L"bcdedit.exe") + L" ";
    std::wstring bcdStorePrefix = bcdExePrefix + L"/store \"" + bcdPath + L"\" ";

    bool isActiveLockedBcd = false;
    bool hadExistingOsEntries = false;
    if (!inspectAndBackupExistingEspBcd(
            bcdPath, bcdExePrefix, bcdStorePrefix,
            uefi ? L"vhdbootmgr_pre_repair_" : L"vhdbootmgr_pre_mbr_repair_",
            uefi ? L"standard EFI repair" : L"standard MBR BIOS repair",
            isActiveLockedBcd, hadExistingOsEntries)) {
        if (outError) *outError = L"Failed to back up existing boot BCD before repair; aborted safely.";
        return false;
    }

    if (!hadExistingOsEntries && !isActiveLockedBcd && std::filesystem::is_regular_file(bcdPath, ec)) {
        auto bmChk = core::runProcess(bcdStorePrefix + L"/enum BOOTMGR /v");
        if (bmChk.exitCode == 0) {
            bcd::BcdBootMgr bm;
            std::vector<bcd::BcdEntry> bmDummy;
            bcd::BcdManager::parseEnumOutput(bmChk.stdoutStr, L"", bm, bmDummy);
            if (!bm.defaultGuid.empty() && core::runProcess(bcdStorePrefix + L"/enum {default} /v").exitCode != 0) {
                core::runProcess(bcdStorePrefix + L"/deletevalue {bootmgr} default");
            }
        }
    }

    core::ProcessResult bcdbootRes;
    bool bbOk = uefi
        ? runBcdBootUefi(winDirSource, bootTarget, hadExistingOsEntries, syncFirmware, syncFirmware, true, bcdbootRes)
        : runBcdBootBios(winDirSource, bootTarget, true, bcdbootRes);
    if (!bbOk) {
        std::wstring detail = extractProcessDetail(bcdbootRes);
        if (outError) {
            *outError = L"bcdboot failed (exit " + std::to_wstring(bcdbootRes.exitCode) + L")" +
                        (detail.empty() ? L"." : (L": " + detail));
        }
        LOG_ERR(std::wstring(uefi ? L"repairStandardWindowsEfi" : L"repairStandardWindowsMbr") +
                L" bcdboot failed: " + detail);
        return false;
    }

    if (!uefi && !writeMbrBootSector(bootTarget, fallbackMediaPath, outError)) {
        return false;
    }

    if (!std::filesystem::exists(bcdPath, ec) || ec) {
        if (outError) *outError = L"BCD store was not found after running bcdboot at " + bcdPath;
        LOG_ERR(std::wstring(uefi ? L"repairStandardWindowsEfi" : L"repairStandardWindowsMbr") +
                L": BCD missing at " + bcdPath);
        return false;
    }

    std::wstring effectiveBcdPrefix = isActiveLockedBcd ? bcdExePrefix : bcdStorePrefix;
    // Preserve active host BCD store safely; update timeout/label non-destructively when appropriate
    core::runProcess(effectiveBcdPrefix + L"/set {bootmgr} timeout 10");
    if (!hadExistingOsEntries) {
        if (!isTargetWindows7OrOlder(winDirSource)) {
            core::runProcess(effectiveBcdPrefix + L"/set {default} bootmenupolicy legacy");
        }
        if (!core::trim(entryDescription).empty()) {
            std::wstring safeDesc = core::sanitizeCliArgText(entryDescription, L"Windows");
            core::runProcess(effectiveBcdPrefix + L"/set {default} description \"" + safeDesc + L"\"");
        }
    }

    LOG_INFO(std::wstring(L"Standard Windows ") + (uefi ? L"UEFI" : L"Legacy BIOS MBR") +
             L" boot files repaired/installed successfully onto " + bootTarget);
    return true;
}

bool repairStandardWindowsEfi(const std::wstring& winDirSource, wchar_t espDriveLetter,
                              const std::wstring& entryDescription,
                              bool syncFirmware,
                              std::wstring* outError)
{
    return repairStandardWindowsBootStore(true, winDirSource, espDriveLetter, entryDescription,
                                          syncFirmware, L"", outError);
}

bool repairStandardWindowsMbr(const std::wstring& winDirSource, wchar_t bootDriveLetter,
                              const std::wstring& entryDescription,
                              std::wstring* outError,
                              const std::wstring& fallbackMediaPath)
{
    return repairStandardWindowsBootStore(false, winDirSource, bootDriveLetter, entryDescription,
                                          false, fallbackMediaPath, outError);
}

std::wstring DiscoveredWindowsInstall::formatRichDisplay() const {
    std::wstring out;
    if (!productName.empty()) {
        out = productName;
        if (!displayVersion.empty()) {
            out += L" " + displayVersion;
        }
        if (buildNumberInt > 0) {
            out += L" (Build " + std::to_wstring(buildNumberInt) + L")";
        }
    } else {
        out = osName.empty() ? L"Windows OS" : osName;
    }
    if (!computerName.empty()) {
        out += L" — " + computerName;
    }
    if (diskNumber != UINT32_MAX && partitionNumber > 0) {
        out += L" [Disk " + std::to_wstring(diskNumber) + L", Part " + std::to_wstring(partitionNumber) + L"]";
    }
    return out;
}

static std::wstring normalizeWindows11ProductName(const std::wstring& rawProduct, uint32_t build) {
    if (rawProduct.empty() || build < 22000) return rawProduct;
    std::wstring low = core::toLower(rawProduct);
    size_t pos = low.find(L"windows 10");
    if (pos == std::wstring::npos) return rawProduct;
    std::wstring fixed = rawProduct;
    fixed.replace(pos, 10, L"Windows 11");
    return fixed;
}

static void populateMountedWindowsMetadata(DiscoveredWindowsInstall& install,
                                           regoff::OfflineRegistryPatcher& regPatcher) {
    if (install.isCurrentRunning && !install.isWinPE) {
        HKEY hCur = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                          0, KEY_READ, &hCur) == ERROR_SUCCESS) {
            wchar_t buf[256] = {};
            DWORD cb = sizeof(buf);
            if (RegGetValueW(hCur, nullptr, L"ProductName", RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS) {
                install.productName = normalizeWindows11ProductName(buf, install.buildNumberInt);
            }
            cb = sizeof(buf);
            if (RegGetValueW(hCur, nullptr, L"DisplayVersion", RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS) {
                install.displayVersion = buf;
            }
            RegCloseKey(hCur);
        }
        wchar_t compBuf[MAX_COMPUTERNAME_LENGTH + 1] = {};
        DWORD compLen = ARRAYSIZE(compBuf);
        if (GetComputerNameW(compBuf, &compLen)) {
            install.computerName = compBuf;
        }
    } else if (!install.isWinPE) {
        auto offStatus = regPatcher.inspectSystem(install.driveLetter);
        if (offStatus.hiveLoaded) {
            if (offStatus.osBuildNumber > 0 && install.buildNumberInt == 0) {
                install.buildNumberInt = offStatus.osBuildNumber;
                install.buildNumber = std::to_wstring(offStatus.osBuildNumber);
            }
            if (offStatus.osMajorVersion > 0 && install.majorVersion == 0) {
                install.majorVersion = offStatus.osMajorVersion;
                install.minorVersion = offStatus.osMinorVersion;
            }
            install.productName = normalizeWindows11ProductName(offStatus.productName, install.buildNumberInt);
            install.displayVersion = offStatus.displayVersion;
            install.computerName = offStatus.computerName;
        }
    }

    if (!install.productName.empty() && !install.isWinPE) {
        install.osName = install.productName;
        if (!install.displayVersion.empty()) install.osName += L" " + install.displayVersion;
        if (install.buildNumberInt > 0) install.osName += L" (Build " + std::to_wstring(install.buildNumberInt) + L")";
    } else if (install.buildNumberInt > 0) {
        if (install.isWinPE) {
            install.osName = L"Windows PE (Build " + std::to_wstring(install.buildNumberInt) + L")";
        } else if (install.majorVersion >= 11) {
            install.osName = L"Newer Windows (NT " + std::to_wstring(install.majorVersion) + L"." +
                             std::to_wstring(install.minorVersion) + L" Build " + std::to_wstring(install.buildNumberInt) + L")";
        } else if (install.buildNumberInt >= 22000) {
            install.osName = L"Windows 11 (Build " + std::to_wstring(install.buildNumberInt) + L")";
        } else if (install.buildNumberInt >= 10240) {
            install.osName = L"Windows 10 (Build " + std::to_wstring(install.buildNumberInt) + L")";
        } else if (install.buildNumberInt >= 9600) {
            install.osName = L"Windows 8.1 (Build " + std::to_wstring(install.buildNumberInt) + L")";
        } else if (install.buildNumberInt >= 9200) {
            install.osName = L"Windows 8 (Build " + std::to_wstring(install.buildNumberInt) + L")";
        } else if (install.buildNumberInt >= 7600) {
            install.osName = L"Windows 7 (Build " + std::to_wstring(install.buildNumberInt) + L")";
        } else {
            install.osName = L"Windows (NT " + std::to_wstring(install.majorVersion) + L"." +
                             std::to_wstring(install.minorVersion) + L"." + std::to_wstring(install.buildNumberInt) + L")";
        }
    }

    if (install.osName.empty()) {
        install.osName = install.isWinPE ? L"Windows PE" : L"Windows OS";
    }
}

static void scanUnmountedWindowsPartitions(const std::vector<PhysicalDiskInfo>& allDisks,
                                           std::vector<DiscoveredWindowsInstall>& results) {
    for (const auto& d : allDisks) {
        for (const auto& p : d.partitions) {
            if (p.currentDriveLetter != 0 || p.volumeDevicePath.empty()) continue;
            if (p.fsSig != core::FilesystemSignature::NTFS && !core::equalsIgnoreCase(p.fsLabel, L"NTFS")) continue;
            std::wstring volBase = core::ensureTrailingBackslash(p.volumeDevicePath);
            std::wstring winDir = volBase + L"Windows";
            std::wstring ntosPath = winDir + L"\\System32\\ntoskrnl.exe";
            std::error_code ec;
            if (!std::filesystem::exists(ntosPath, ec)) continue;
            bool hasWinload = std::filesystem::exists(winDir + L"\\System32\\winload.efi", ec) ||
                              std::filesystem::exists(winDir + L"\\System32\\winload.exe", ec);
            if (!hasWinload) continue;

            DiscoveredWindowsInstall install;
            install.systemRoot = winDir;
            install.diskNumber = d.diskNumber;
            install.partitionNumber = p.partitionNumber;
            install.volumeDevicePath = volBase;
            install.isWinPE = std::filesystem::exists(winDir + L"\\System32\\winpeshl.exe", ec);
            uint32_t major = 0, minor = 0, build = 0;
            if (readPeFileVersion(ntosPath, major, minor, build)) {
                install.majorVersion = major;
                install.minorVersion = minor;
                install.buildNumberInt = build;
                install.buildNumber = std::to_wstring(build);
                install.osName = (install.isWinPE ? std::wstring(L"Windows PE") : (build >= 22000 ? std::wstring(L"Windows 11") : std::wstring(L"Windows"))) +
                                 L" (Build " + std::to_wstring(build) + L")";
            } else {
                install.osName = install.isWinPE ? L"Windows PE (Unmounted)" : L"Windows OS (Unmounted)";
            }
            results.push_back(std::move(install));
        }
    }
}

std::vector<DiscoveredWindowsInstall> scanForWindowsInstallations() {
    std::vector<DiscoveredWindowsInstall> results;
    core::ErrorModeGuard errGuard;

    wchar_t winDirBuf[MAX_PATH] = {};
    GetWindowsDirectoryW(winDirBuf, MAX_PATH);
    std::wstring currentWinDir = core::toLower(winDirBuf);

    bool isRunningWinPE = core::detectEnvironment().isWinPE;
    auto allDisks = enumerateDisks();
    auto& regPatcher = regoff::OfflineRegistryPatcher::instance();

    auto findDiskPartForLetter = [&](wchar_t letter, uint32_t& outDisk, uint32_t& outPart, std::wstring& outVol) {
        outDisk = UINT32_MAX;
        outPart = 0;
        outVol.clear();
        wchar_t upL = static_cast<wchar_t>(towupper(static_cast<wint_t>(letter)));
        for (const auto& d : allDisks) {
            for (const auto& p : d.partitions) {
                if (p.currentDriveLetter != 0 &&
                    static_cast<wchar_t>(towupper(static_cast<wint_t>(p.currentDriveLetter))) == upL) {
                    outDisk = d.diskNumber;
                    outPart = p.partitionNumber;
                    outVol = p.volumeDevicePath;
                    return;
                }
            }
        }
    };

    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        wchar_t letter = static_cast<wchar_t>(L'A' + i);
        std::wstring rootPath = std::wstring(1, letter) + L":\\";

        UINT driveType = GetDriveTypeW(rootPath.c_str());
        if (driveType != DRIVE_FIXED && driveType != DRIVE_REMOVABLE && driveType != DRIVE_RAMDISK) {
            continue;
        }

        std::wstring winDir = std::wstring(1, letter) + L":\\Windows";
        std::wstring ntoskrnlPath = winDir + L"\\System32\\ntoskrnl.exe";

        std::error_code ec;
        if (!std::filesystem::exists(ntoskrnlPath, ec)) continue;
        bool hasWinload = std::filesystem::exists(winDir + L"\\System32\\winload.efi", ec) ||
                          std::filesystem::exists(winDir + L"\\System32\\winload.exe", ec);
        if (!hasWinload) continue;

        DiscoveredWindowsInstall install;
        install.systemRoot = winDir;
        install.driveLetter = letter;
        findDiskPartForLetter(letter, install.diskNumber, install.partitionNumber, install.volumeDevicePath);

        install.isCurrentRunning = (core::toLower(winDir) == currentWinDir);
        if ((isRunningWinPE && install.isCurrentRunning) ||
            std::filesystem::exists(winDir + L"\\System32\\winpeshl.exe", ec)) {
            install.isWinPE = true;
        }

        uint32_t major = 0, minor = 0, build = 0;
        if (readPeFileVersion(ntoskrnlPath, major, minor, build)) {
            install.majorVersion = major;
            install.minorVersion = minor;
            install.buildNumberInt = build;
            install.buildNumber = std::to_wstring(build);
        }

        populateMountedWindowsMetadata(install, regPatcher);
        results.push_back(std::move(install));
    }

    scanUnmountedWindowsPartitions(allDisks, results);

    // Prefer real non-WinPE Windows installs first (current running OS at index 0), then WinPE
    std::stable_sort(results.begin(), results.end(),
                     [](const DiscoveredWindowsInstall& a, const DiscoveredWindowsInstall& b) {
                         if (a.isWinPE != b.isWinPE) return !a.isWinPE;
                         if (a.isCurrentRunning != b.isCurrentRunning) return a.isCurrentRunning;
                         return false;
                     });

    LOG_INFO(L"Scanned system for Windows installations: found " + std::to_wstring(results.size()));
    return results;
}

std::vector<std::wstring> scanForBootableVhdxFiles() {
    std::vector<std::wstring> results;
    core::ErrorModeGuard errGuard;

    auto addUniqueRel = [&](const std::wstring& rel) {
        bool dup = std::any_of(results.begin(), results.end(), [&](const std::wstring& existing) {
            return core::equalsIgnoreCase(existing, rel);
        });
        if (!dup) results.push_back(rel);
    };
    auto isVhdFilename = [](const std::wstring& name) -> bool {
        return core::hasExtensionIgnoreCase(name, L".vhdx") || core::hasExtensionIgnoreCase(name, L".vhd");
    };
    auto scanVolRoot = [&](const std::wstring& rootPath) {
        std::wstring normRoot = core::ensureTrailingBackslash(rootPath);
        if (normRoot.empty() || core::isWinPeRamdiskPath(normRoot)) return;
        UINT driveType = GetDriveTypeW(normRoot.c_str());
        if (driveType != DRIVE_FIXED && driveType != DRIVE_REMOVABLE) return;

        std::wstring vhdDir = normRoot + L"vhd";
        std::error_code ec;
        if (std::filesystem::is_directory(vhdDir, ec) && !ec) {
            try {
                std::filesystem::path rootFs(normRoot);
                std::error_code ecIt;
                std::filesystem::recursive_directory_iterator it(
                    vhdDir, std::filesystem::directory_options::skip_permission_denied, ecIt);
                std::filesystem::recursive_directory_iterator end;
                while (!ecIt && it != end) {
                    std::error_code ecFile;
                    if (it->is_regular_file(ecFile) && !ecFile) {
                        std::wstring fname = it->path().filename().wstring();
                        if (isVhdFilename(fname)) {
                            std::wstring rel = it->path().lexically_relative(rootFs).wstring();
                            if (!rel.empty()) {
                                if (rel[0] != L'\\') rel = L"\\" + rel;
                                addUniqueRel(rel);
                            }
                        }
                    }
                    it.increment(ecIt);
                }
            } catch (...) {}
        }

        try {
            std::error_code ecRoot;
            std::filesystem::directory_iterator it(
                normRoot, std::filesystem::directory_options::skip_permission_denied, ecRoot);
            std::filesystem::directory_iterator end;
            while (!ecRoot && it != end) {
                std::error_code ecFile;
                if (it->is_regular_file(ecFile) && !ecFile) {
                    std::wstring fname = it->path().filename().wstring();
                    if (isVhdFilename(fname)) {
                        addUniqueRel(L"\\" + fname);
                    }
                }
                it.increment(ecRoot);
            }
        } catch (...) {}
    };

    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        wchar_t letter = static_cast<wchar_t>(L'A' + i);
        std::wstring rootPath = std::wstring(1, letter) + L":\\";
        scanVolRoot(rootPath);
    }

    // Also inspect mounted unlettered NTFS volumes (e.g. WinPE diskpart automount disable)
    wchar_t volBuf[MAX_PATH] = {};
    HANDLE hFindVol = FindFirstVolumeW(volBuf, ARRAYSIZE(volBuf));
    if (hFindVol != INVALID_HANDLE_VALUE) {
        do {
            std::wstring volRoot = core::ensureTrailingBackslash(volBuf);
            if (core::isWinPeRamdiskPath(volRoot)) continue;
            bool hasDriveLetter = false;
            for (const auto& mp : core::getVolumeMountPaths(volRoot)) {
                if (mp.size() == 3 && core::isAsciiDriveLetter(mp[0]) && mp[1] == L':' && mp[2] == L'\\') {
                    hasDriveLetter = true;
                    break;
                }
            }
            if (!hasDriveLetter && core::isVolumeNTFS(volRoot)) {
                scanVolRoot(volRoot);
            }
        } while (FindNextVolumeW(hFindVol, volBuf, ARRAYSIZE(volBuf)));
        FindVolumeClose(hFindVol);
    }

    std::sort(results.begin(), results.end());
    LOG_INFO(L"Scanned system for bootable VHD/VHDX images: found " + std::to_wstring(results.size()));
    return results;
}

static void forceRemoveDirectoryTree(const std::wstring& dirPath) {
    try {
        std::error_code ecTree;
        if (!std::filesystem::exists(dirPath, ecTree) || ecTree) return;
        std::filesystem::recursive_directory_iterator it(
            dirPath, std::filesystem::directory_options::skip_permission_denied, ecTree);
        std::filesystem::recursive_directory_iterator end;
        while (!ecTree && it != end) {
            SetFileAttributesW(it->path().c_str(), FILE_ATTRIBUTE_NORMAL);
            it.increment(ecTree);
        }
        SetFileAttributesW(dirPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        std::error_code ecRm;
        std::filesystem::remove_all(dirPath, ecRm);
    } catch (...) {}
}

static bool wipeAndPrepareEspVolume(uint32_t diskNumber,
                                    uint32_t espPartNumber,
                                    const PhysicalDiskInfo& diskInfo,
                                    const PartitionInfo& espPart,
                                    EspMountGuard& espGuard,
                                    RebuildEspResult& res,
                                    std::wstring& outEspRoot,
                                    std::wstring& outBcdStore)
{
    // Try mounting first (works when existing FAT32 volume is valid), but also tolerate empty/RAW unformatted ESPs
    wchar_t espLetter = espGuard.mountOrReuse(diskNumber, espPartNumber,
                                              espPart.currentDriveLetter, espPart.volumeDevicePath);
    outEspRoot = (espLetter != 0) ? (std::wstring(1, espLetter) + L":") : L"";
    outBcdStore = !outEspRoot.empty() ? (outEspRoot + L"\\EFI\\Microsoft\\Boot\\BCD") : L"";

    // Format by Disk + Partition directly (safe even if the ESP is completely RAW/unformatted without a volume letter)
    LOG_INFO(L"Formatting ESP Disk " + std::to_wstring(diskNumber) + L" Part " + std::to_wstring(espPartNumber) + L" as FAT32...");
    std::wstringstream fmtScript;
    fmtScript << L"select disk " << diskNumber << L"\n";
    fmtScript << L"online disk noerr\n";
    fmtScript << L"attributes disk clear readonly noerr\n";
    fmtScript << L"select partition " << espPartNumber << L"\n";
    fmtScript << L"format quick fs=fat32 label=\"SYSTEM\" override\n";
    fmtScript << L"exit\n";
    auto fmtRes = core::runDiskpartScript(fmtScript.str(), L"vhdbootmgr_wipe_esp");

    if (fmtRes.exitCode != 0) {
        if ((!outBcdStore.empty() && isFileSharingLocked(outBcdStore)) || diskInfo.isSystemOrBoot) {
            res.message = L"ESP format failed while the target ESP or its BCD store is locked by the running Windows OS.\n"
                          L"Aborted cleanly before deleting EFI boot files so the system stays bootable.\n"
                          L"Boot into WinPE to wipe and rebuild the active system disk's ESP.";
            LOG_ERR(L"cleanWipeAndRebuildEsp aborted safely before wiping EFI (fmt exit=" + std::to_wstring(fmtRes.exitCode) + L")");
            return false;
        }
        if (espLetter == 0 || outEspRoot.empty()) {
            res.message = L"ESP format failed (exit " + std::to_wstring(fmtRes.exitCode) + L") and volume could not be mounted: " +
                          extractProcessDetail(fmtRes);
            LOG_ERR(res.message);
            return false;
        }

        // Verify the ESP filesystem is actually writable before deleting \EFI and \Boot when format failed
        std::wstring probePath = outEspRoot + L"\\.vhdbootmgr_esp_probe_" + std::to_wstring(GetCurrentProcessId());
        HANDLE hProbe = CreateFileW(probePath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (hProbe == INVALID_HANDLE_VALUE) {
            DWORD probeErr = GetLastError();
            res.message = L"ESP format failed (exit " + std::to_wstring(fmtRes.exitCode) +
                          L") and the volume is not writable (" + core::formatWin32ErrorSummary(probeErr) +
                          L").\nAborted safely before deleting EFI boot files.";
            LOG_ERR(L"cleanWipeAndRebuildEsp aborted before EFI delete: volume not writable, error=" + std::to_wstring(probeErr));
            return false;
        }
        CloseHandle(hProbe);

        LOG_WARN(L"Diskpart format returned exit code " + std::to_wstring(fmtRes.exitCode) + L": " + fmtRes.stderrStr + L" (Proceeding with folder cleanup)");
        res.warnings.push_back(L"Diskpart format returned non-zero; residual EFI/Boot cleanup attempted.");
    }

    // Mount (or re-verify/remount) the newly formatted FAT32 volume (crucial when ESP started RAW/unmounted)
    updateDiskProperties(diskNumber);
    if (espLetter == 0 || GetFileAttributesW((outEspRoot + L"\\").c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::wstring freshVolPath = espPart.volumeDevicePath;
        auto freshDisks = enumerateDisks();
        if (const PhysicalDiskInfo* fd = findDiskByNumber(freshDisks, diskNumber)) {
            if (const PartitionInfo* fp = findPartitionByNumber(*fd, espPartNumber)) {
                if (!fp->volumeDevicePath.empty()) freshVolPath = fp->volumeDevicePath;
                if (fp->currentDriveLetter != 0 && espLetter == 0) {
                    espGuard.adopt(fp->currentDriveLetter, false);
                    espLetter = fp->currentDriveLetter;
                }
            }
        }
        if (espLetter == 0 || GetFileAttributesW((std::wstring(1, espLetter) + L":\\").c_str()) == INVALID_FILE_ATTRIBUTES) {
            espLetter = (espGuard.letter() != 0)
                ? espGuard.remountAfterFormat(diskNumber, espPartNumber, freshVolPath)
                : espGuard.mountOrReuse(diskNumber, espPartNumber, 0, freshVolPath);
        }
        if (espLetter == 0) {
            res.message = L"ESP could not be assigned a drive letter after formatting.";
            LOG_ERR(res.message);
            return false;
        }
        outEspRoot = std::wstring(1, espLetter) + L":";
        outBcdStore = outEspRoot + L"\\EFI\\Microsoft\\Boot\\BCD";
    }

    // Safely no-op if \EFI or \Boot didn't exist on an empty/RAW ESP; clear attributes if residual files existed
    forceRemoveDirectoryTree(outEspRoot + L"\\EFI");
    forceRemoveDirectoryTree(outEspRoot + L"\\Boot");
    return true;
}

static void registerSecondaryOsAndLocateVhds(const std::wstring& espRoot,
                                               const std::wstring& bcdArg,
                                               bool syncFirmware,
                                               const std::vector<std::wstring>& additionalWinDirs,
                                               const std::vector<std::wstring>& vhdRelativePaths,
                                               RebuildEspResult& res)
{
    std::error_code ec;
    for (const auto& secWinDir : additionalWinDirs) {
        std::wstring secKernel = secWinDir + L"\\System32\\ntoskrnl.exe";
        if (std::filesystem::exists(secKernel, ec) && !ec) {
            LOG_INFO(L"Adding secondary Windows OS: " + secWinDir);
            core::ProcessResult secRes;
            if (runBcdBootUefi(secWinDir, espRoot, true, syncFirmware, syncFirmware, false, secRes)) {
                res.addedEntries.push_back(L"Secondary Windows -> " + secWinDir);
            } else {
                res.warnings.push_back(L"Could not register secondary OS: " + secWinDir);
            }
        }
    }

    for (const auto& rawVhdPath : vhdRelativePaths) {
        std::wstring cleanRel = normalizeLocateVhdPath(rawVhdPath);
        if (cleanRel.size() <= 1 || cleanRel == L"\\") {
            res.warnings.push_back(L"Skipped invalid empty VHDX path: " + rawVhdPath);
            continue;
        }
        std::wstring locator = L"vhd=[locate]" + cleanRel;
        bool isLegacyVhd = core::hasExtensionIgnoreCase(cleanRel, L".vhd");

        std::filesystem::path p(cleanRel);
        std::wstring baseStem = p.stem().wstring();
        std::wstring entryTitle = core::sanitizeCliArgText(
            baseStem + (isLegacyVhd ? L" (VHD UEFI)" : L" (VHDX UEFI)"),
            isLegacyVhd ? L"Windows VHD (UEFI)" : L"Windows VHDX (UEFI)");

        auto createRes = core::runProcess(bcdArg + L"/create /d \"" + entryTitle + L"\" /application osloader");
        if (createRes.exitCode != 0) {
            LOG_WARN(L"Failed to create BCD entry for " + cleanRel + L": " + createRes.stderrStr);
            res.warnings.push_back(L"Failed to create BCD entry for " + cleanRel);
            continue;
        }

        std::wstring guid = extractGuidFromBcdOutput(createRes.stdoutStr);
        if (guid.empty()) {
            LOG_WARN(L"Could not parse GUID for created entry: " + createRes.stdoutStr);
            res.warnings.push_back(L"Could not parse BCD GUID for " + cleanRel);
            continue;
        }

        bcd::VhdOsLoaderConfig cfg;
        cfg.guid = guid;
        cfg.deviceTarget = locator;
        cfg.loaderPath = L"\\Windows\\System32\\winload.efi";
        cfg.applyWin8PlusSettings = !isLegacyVhd;
        cfg.rollbackDeleteOnFailure = true;
        cfg.fallbackLocaleOnMissingInherit = true;
        cfg.requireDisplayOrderSuccess = true;
        if (!bcd::BcdManager::configureVhdOsLoaderEntry(bcdArg, cfg)) {
            LOG_WARN(L"Failed configuring BCD entry " + guid + L" for " + cleanRel + L"; rolled back entry.");
            res.warnings.push_back(L"Failed configuring BCD properties for " + cleanRel);
            continue;
        }

        res.addedEntries.push_back(entryTitle + L" [" + guid + L"] -> " + locator);
        LOG_INFO(L"Injected VHDX boot entry: " + entryTitle + L" (" + guid + L")");
    }
}

RebuildEspResult cleanWipeAndRebuildEsp(
    uint32_t diskNumber,
    uint32_t espPartNumber,
    const std::wstring& sourceWinDir,
    const std::vector<std::wstring>& vhdRelativePaths,
    const std::wstring& hostDescription,
    const std::vector<std::wstring>& additionalWinDirs,
    bool includeSourceInBootMenu)
{
    RebuildEspResult res;
    core::acquirePrivileges();

    LOG_INFO(L"=== Starting Clean ESP Wipe & Rebuild ===");
    LOG_INFO(L"Target: Disk " + std::to_wstring(diskNumber) + L" Partition " + std::to_wstring(espPartNumber));
    LOG_INFO(L"Source Windows (EFI template): " + sourceWinDir +
             (includeSourceInBootMenu ? L" [Register in BCD]" : L" [Template Only]"));

    auto disks = enumerateDisks();
    const PhysicalDiskInfo* diskPtr = findDiskByNumber(disks, diskNumber);
    if (!diskPtr) {
        res.message = L"Physical Disk " + std::to_wstring(diskNumber) + L" not found.";
        LOG_ERR(res.message);
        return res;
    }

    const PartitionInfo* espPart = findPartitionByNumber(*diskPtr, espPartNumber);
    if (!espPart) {
        res.message = L"Partition " + std::to_wstring(espPartNumber) + L" not found on Disk " + std::to_wstring(diskNumber) + L".";
        LOG_ERR(res.message);
        return res;
    }

    // Strict Safety Guards: Must not be WinPE boot media, must be genuine ESP and <= 1 GB
    if (diskPtr->isWinPeBootMedia) {
        res.message = L"SAFETY BLOCK: Refusing to wipe/rebuild the EFI partition on the live WinPE boot media disk (Disk " +
                      std::to_wstring(diskNumber) + L").";
        LOG_ERR(res.message);
        return res;
    }
    std::wstring safetyReason;
    if (!isSafeEspForWipe(*espPart, &safetyReason)) {
        res.message = L"SAFETY BLOCK: Disk " + std::to_wstring(diskNumber) + L" " + safetyReason;
        LOG_ERR(res.message);
        return res;
    }

    std::wstring ntoskrnlPath = sourceWinDir + L"\\System32\\ntoskrnl.exe";
    std::error_code ec;
    if (!std::filesystem::exists(ntoskrnlPath, ec)) {
        res.message = L"Source Windows path '" + sourceWinDir + L"' does not contain a valid bootable Windows OS (missing System32\\ntoskrnl.exe).";
        LOG_ERR(res.message);
        return res;
    }

    // Verify off-target UEFI boot templates BEFORE wiping the ESP
    std::wstring srcBootmgfwCheck = sourceWinDir + L"\\Boot\\EFI\\bootmgfw.efi";
    if (!std::filesystem::is_regular_file(srcBootmgfwCheck, ec) || ec) {
        std::wstring fbBootmgfw = findFallbackBootmgfwFile(diskNumber);
        if (fbBootmgfw.empty()) {
            res.message = L"No off-target bootmgfw.efi template was found (cannot rely on the ESP about to be formatted).";
            LOG_ERR(res.message);
            return res;
        }
    }

    bcd::BcdManager::instance().notifyEspDiskModified(diskNumber);

    EspMountGuard espGuard;
    std::wstring espRoot;
    std::wstring bcdStore;
    if (!wipeAndPrepareEspVolume(diskNumber, espPartNumber, *diskPtr, *espPart, espGuard, res, espRoot, bcdStore)) {
        return res;
    }

    // Execute bcdboot to populate clean UEFI boot files (sync NVRAM only when internal & host is UEFI)
    bool syncFirmware = core::isUefiFirmware() &&
                        (diskPtr->isSystemOrBoot ||
                         (core::isWinPeEnvironment() && diskPtr->busType != BusType::USB && !diskPtr->isHotplugOrRemovable));
    LOG_INFO(L"Running bcdboot from " + sourceWinDir + L" to " + espRoot +
             (syncFirmware ? L" /f UEFI /v..." : L" /f UEFI /nofirmwaresync /v..."));
    core::ProcessResult bcdbootRes;
    bool bcdbootOk = runBcdBootUefi(sourceWinDir, espRoot, false, false, syncFirmware, true, bcdbootRes);
    if (!bcdbootOk && (core::isWinPeRamdiskPath(sourceWinDir) || !findFallbackBootmgfwFile(diskNumber).empty()) && !includeSourceInBootMenu) {
        std::wstring fbErr;
        if (fallbackCreateEmptyBcdFromBootmgfw(sourceWinDir, espRoot[0], &fbErr, diskNumber)) {
            LOG_WARN(L"cleanWipeAndRebuildEsp: bcdboot failed on stripped template source; used direct bootmgfw fallback.");
            bcdbootOk = true;
        }
    }
    if (!bcdbootOk) {
        res.message = L"bcdboot failed with exit code " + std::to_wstring(bcdbootRes.exitCode) + L": " +
                      bcdbootRes.stderrStr + L" " + bcdbootRes.stdoutStr;
        LOG_ERR(res.message);
        return res;
    }
    LOG_INFO(L"bcdboot populated EFI files successfully.");

    if (!std::filesystem::exists(bcdStore, ec) || ec) {
        res.message = L"BCD store file was not found after bcdboot: " + bcdStore;
        LOG_ERR(res.message);
        return res;
    }
    LOG_INFO(L"Pristine BCD store verified at " + bcdStore);

    std::wstring bcdArg = core::resolveSystemToolPath(L"bcdedit.exe") + L" /store \"" + bcdStore + L"\" ";
    if (includeSourceInBootMenu) {
        std::wstring hostDesc = core::sanitizeCliArgText(hostDescription, L"Windows Host OS (UEFI)");
        if (core::runProcess(bcdArg + L"/set {default} description \"" + hostDesc + L"\"").exitCode != 0) {
            res.warnings.push_back(L"Could not rename {default} OS entry description.");
        }
        if (!isTargetWindows7OrOlder(sourceWinDir)) {
            if (core::runProcess(bcdArg + L"/set {default} bootmenupolicy legacy").exitCode != 0) {
                res.warnings.push_back(L"Could not set Legacy boot menu policy on {default}.");
            }
        }
        if (core::runProcess(bcdArg + L"/set {bootmgr} timeout 10").exitCode != 0) {
            res.warnings.push_back(L"Could not set boot menu timeout to 10s.");
        }
        core::runProcess(bcdArg + L"/displayorder {default} /addfirst");

        res.addedEntries.push_back(hostDesc + L" [{default}] -> " + sourceWinDir);
        LOG_INFO(L"Configured primary OS entry: " + hostDesc);
    } else {
        if (!stripOsLoaderEntriesFromStore(bcdStore)) {
            res.message = L"EFI boot files installed, but stripping auto-created source OS entry from BCD failed.";
            LOG_ERR(res.message);
            return res;
        }
        LOG_INFO(L"Stripped bcdboot template OS entry so only explicitly selected entries remain.");
    }

    registerSecondaryOsAndLocateVhds(espRoot, bcdArg, syncFirmware, additionalWinDirs, vhdRelativePaths, res);

    const size_t realAddedCount = res.addedEntries.size();
    if (!includeSourceInBootMenu) {
        core::runProcess(bcdArg + L"/set {bootmgr} timeout 10");
        auto bmRes = core::runProcess(bcdArg + L"/enum BOOTMGR /v");
        if (bmRes.exitCode == 0) {
            bcd::BcdBootMgr bm;
            std::vector<bcd::BcdEntry> bmDummy;
            bcd::BcdManager::parseEnumOutput(bmRes.stdoutStr, L"", bm, bmDummy);
            if (bm.defaultGuid.empty() && !bm.displayOrder.empty()) {
                core::runProcess(bcdArg + L"/set {bootmgr} default " + bm.displayOrder[0]);
            }
        }
        if (res.addedEntries.empty()) {
            res.addedEntries.push_back(L"(0 OS entries — Clean Windows Boot Manager ready for [2] or [4])");
        }
    }

    espGuard.unmount();

    res.success = true;
    res.message = L"EFI System Partition on Disk " + std::to_wstring(diskNumber) +
                  L" successfully wiped clean and rebuilt with pristine UEFI bootloader.\n"
                  L"Total boot entries configured: " + std::to_wstring(realAddedCount);
    LOG_INFO(L"=== Clean ESP Wipe & Rebuild Completed Successfully ===");
    return res;
}

// ============================================================================
// Bare-Metal Physical Drive Installation Helpers (Master PC / WinPE)
// ============================================================================

uint32_t computeBareMetalRecoveryMb(uint64_t diskSizeBytes, bool wantRecovery) noexcept {
    if (!wantRecovery) return 0;
    constexpr uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
    if (diskSizeBytes < 18ULL * kGiB) return 0;
    if (diskSizeBytes < 20ULL * kGiB) return 750;
    return 1000;
}

uint64_t computeBareMetalOsPartitionMb(uint64_t diskSizeBytes,
                                       BareMetalLayoutStyle style,
                                       uint32_t recoverySizeMb) noexcept
{
    if (recoverySizeMb == 0) return 0;
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    uint64_t totalMiB = diskSizeBytes / kMiB;
    if (style == BareMetalLayoutStyle::MBR_BIOS) {
        // Cap at 512B/512e 32-bit MBR addressable span (2^32 - 1 sectors = 2,097,151 MiB)
        constexpr uint64_t kMaxMbrMiB = 2097151ULL;
        if (totalMiB > kMaxMbrMiB) {
            totalMiB = kMaxMbrMiB;
        }
    }
    uint64_t reservedMiB = (style == BareMetalLayoutStyle::GPT_UEFI) ? (500ULL + 16ULL + 4ULL) : (500ULL + 4ULL);
    constexpr uint64_t kMinOsMiB = 8192ULL; // Never shrink OS below 8 GB
    if (totalMiB <= reservedMiB + static_cast<uint64_t>(recoverySizeMb) + kMinOsMiB) {
        return 0;
    }
    return totalMiB - reservedMiB - static_cast<uint64_t>(recoverySizeMb);
}

std::wstring buildBareMetalGptLayoutScript(uint32_t diskNumber,
                                           wchar_t espLetter,
                                           wchar_t osLetter,
                                           const std::wstring& sanitizedLabel,
                                           const std::vector<uint32_t>& deleteAutoPartitions,
                                           uint64_t osPartitionSizeMb)
{
    return buildGptLayoutScriptImpl(diskNumber, espLetter, osLetter, sanitizedLabel,
                                    L"Windows", deleteAutoPartitions,
                                    osPartitionSizeMb, osPartitionSizeMb > 0);
}

std::wstring buildBareMetalMbrScript(uint32_t diskNumber,
                                     wchar_t bootLetter,
                                     wchar_t osLetter,
                                     const std::wstring& sanitizedLabel,
                                     uint64_t osPartitionSizeMb)
{
    std::wstring label = sanitizeVolumeLabel(sanitizedLabel, L"Windows");
    std::wstringstream script;
    script << L"select disk " << diskNumber << L"\n";
    script << L"online disk noerr\n";
    script << L"attributes disk clear readonly noerr\n";
    script << L"clean\n";
    script << L"convert mbr\n";
    script << L"create partition primary size=500\n";
    script << L"format quick fs=ntfs label=\"System Reserved\" override\n";
    script << L"active\n";
    script << L"remove noerr\n";
    script << L"assign letter=" << bootLetter << L"\n";
    if (osPartitionSizeMb > 0) {
        script << L"create partition primary size=" << osPartitionSizeMb << L"\n";
    } else {
        script << L"create partition primary\n";
    }
    script << L"format quick fs=ntfs label=\"" << label << L"\" override\n";
    script << L"remove noerr\n";
    script << L"assign letter=" << osLetter << L"\n";
    if (osPartitionSizeMb > 0) {
        script << L"create partition primary\n";
        script << L"format quick fs=ntfs label=\"Recovery\" override\n";
        script << L"set id=27\n";
        script << L"remove noerr\n";
    }
    script << L"exit\n";
    return script.str();
}

std::wstring buildBcdBootBiosArgs(const std::wstring& winDirSource,
                                  const std::wstring& bootTarget,
                                  bool verbose)
{
    std::wstring cleanWin = core::stripTrailingSlashes(core::stripQuotesAndTrim(winDirSource));
    if (cleanWin.empty()) cleanWin = winDirSource;
    std::wstring args = L"\"" + cleanWin + L"\" /s " + bootTarget + L" /f BIOS";
    if (verbose) args += L" /v";
    return args;
}

std::vector<wchar_t> getActivePagefileDriveLetters() {
    std::vector<wchar_t> letters;
    HKEY hMem = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management",
                      0, KEY_READ, &hMem) != ERROR_SUCCESS) {
        return letters;
    }

    auto readMultiSz = [&](const wchar_t* valName) {
        DWORD type = 0;
        DWORD sizeBytes = 0;
        if (RegQueryValueExW(hMem, valName, nullptr, &type, nullptr, &sizeBytes) != ERROR_SUCCESS ||
            type != REG_MULTI_SZ || sizeBytes < sizeof(wchar_t)) {
            return;
        }
        std::vector<wchar_t> buf((sizeBytes / sizeof(wchar_t)) + 2, L'\0');
        DWORD readBytes = sizeBytes;
        if (RegQueryValueExW(hMem, valName, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &readBytes) != ERROR_SUCCESS) {
            return;
        }
        for (const wchar_t* p = buf.data(); *p != L'\0'; p += wcslen(p) + 1) {
            std::wstring entry = core::trim(p);
            if (core::startsWithIgnoreCase(entry, L"\\??\\") ||
                core::startsWithIgnoreCase(entry, L"\\\\?\\")) {
                entry.erase(0, 4);
            }
            if (entry.size() >= 2 && core::isAsciiDriveLetter(entry[0]) && entry[1] == L':') {
                wchar_t up = static_cast<wchar_t>(towupper(static_cast<wint_t>(entry[0])));
                if (std::find(letters.begin(), letters.end(), up) == letters.end()) {
                    letters.push_back(up);
                }
            } else if (core::startsWithIgnoreCase(entry, L"\\Device\\")) {
                DWORD drives = GetLogicalDrives();
                for (int di = 0; di < 26; ++di) {
                    if (!(drives & (1u << di))) continue;
                    wchar_t drv[3] = { static_cast<wchar_t>(L'A' + di), L':', L'\0' };
                    std::wstring devTarget = core::queryDosDeviceDynamic(drv);
                    if (!devTarget.empty() && core::startsWithIgnoreCase(entry, devTarget) &&
                        (entry.size() == devTarget.size() || entry[devTarget.size()] == L'\\')) {
                        if (std::find(letters.begin(), letters.end(), drv[0]) == letters.end()) {
                            letters.push_back(drv[0]);
                        }
                        break;
                    }
                }
            }
        }
    };

    readMultiSz(L"PagingFiles");
    readMultiSz(L"ExistingPageFiles");
    RegCloseKey(hMem);
    return letters;
}

std::vector<uint32_t> collectAllAttachedVhdHostDiskNumbers() {
    core::ErrorModeGuard errMode;
    std::vector<uint32_t> result;
    std::vector<DWORD> hostDwords;

    wchar_t volName[MAX_PATH] = {};
    HANDLE hFindVol = FindFirstVolumeW(volName, ARRAYSIZE(volName));
    if (hFindVol != INVALID_HANDLE_VALUE) {
        do {
            std::wstring trimmed = core::stripTrailingSlashes(volName);
            if (!trimmed.empty()) {
                HANDLE hVol = CreateFileW(trimmed.c_str(), 0,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          nullptr, OPEN_EXISTING, 0, nullptr);
                if (hVol != INVALID_HANDLE_VALUE) {
                    collectHostVhdDiskNumbers(hVol, hostDwords);
                    CloseHandle(hVol);
                }
            }
        } while (FindNextVolumeW(hFindVol, volName, ARRAYSIZE(volName)));
        FindVolumeClose(hFindVol);
    }

    // Also inspect raw/unpartitioned attached virtual disks and DefineDosDevice-mounted CDROM/virtual drives
    const auto diskDepFlags = static_cast<GET_STORAGE_DEPENDENCY_FLAG>(
        GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES | GET_STORAGE_DEPENDENCY_FLAG_DISK_HANDLE);
    DWORD allDrives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(allDrives & (1u << i))) continue;
        wchar_t devRoot[8] = { L'\\', L'\\', L'.', L'\\', static_cast<wchar_t>(L'A' + i), L':', L'\0' };
        HANDLE hDrv = CreateFileW(devRoot, 0,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
        if (hDrv != INVALID_HANDLE_VALUE) {
            collectHostVhdDiskNumbers(hDrv, hostDwords);
            collectHostVhdDiskNumbers(hDrv, hostDwords, diskDepFlags);
            CloseHandle(hDrv);
        }
    }
    for (uint32_t i = 0; i < 16; ++i) {
        std::wstring cdPath = L"\\\\?\\GLOBALROOT\\Device\\CdRom" + std::to_wstring(i);
        HANDLE hCd = CreateFileW(cdPath.c_str(), 0,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, 0, nullptr);
        if (hCd != INVALID_HANDLE_VALUE) {
            collectHostVhdDiskNumbers(hCd, hostDwords, diskDepFlags);
            CloseHandle(hCd);
        }
    }
    for (uint32_t i = 0; i < 64; ++i) {
        std::wstring diskPath = L"\\\\.\\PhysicalDrive" + std::to_wstring(i);
        HANDLE hDisk = CreateFileW(diskPath.c_str(), 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
        if (hDisk != INVALID_HANDLE_VALUE) {
            collectHostVhdDiskNumbers(hDisk, hostDwords, diskDepFlags);
            CloseHandle(hDisk);
        }
    }

    for (DWORD dn : hostDwords) {
        uint32_t u = static_cast<uint32_t>(dn);
        if (std::find(result.begin(), result.end(), u) == result.end()) {
            result.push_back(u);
        }
    }
    return result;
}

BareMetalDiskValidation validateBareMetalTargetDisk(
    const PhysicalDiskInfo& disk,
    const std::vector<uint32_t>& blockedSourceDisks,
    const std::vector<wchar_t>& pagefileLetters,
    const std::vector<uint32_t>& attachedVhdxHostDisks)
{
    BareMetalDiskValidation out;

    if (disk.isSystemOrBoot) {
        out.blockReason = L"Disk " + std::to_wstring(disk.diskNumber) +
                          L" contains or hosts the currently running Windows operating system.";
        return out;
    }

    if (disk.isWinPeBootMedia) {
        out.blockReason = L"Disk " + std::to_wstring(disk.diskNumber) +
                          L" hosts the live WinPE boot media (boot.wim).";
        return out;
    }

    if (std::find(blockedSourceDisks.begin(), blockedSourceDisks.end(), disk.diskNumber) != blockedSourceDisks.end()) {
        out.blockReason = L"Disk " + std::to_wstring(disk.diskNumber) +
                          L" hosts vhdbootmgr.exe or the active Windows setup source (.ISO/.WIM).";
        return out;
    }

    for (const auto& p : disk.partitions) {
        if (p.currentDriveLetter != 0 && core::isAsciiDriveLetter(p.currentDriveLetter)) {
            wchar_t up = static_cast<wchar_t>(towupper(static_cast<wint_t>(p.currentDriveLetter)));
            bool hasPagefile = std::any_of(pagefileLetters.begin(), pagefileLetters.end(), [up](wchar_t pf) {
                return core::isAsciiDriveLetter(pf) &&
                       static_cast<wchar_t>(towupper(static_cast<wint_t>(pf))) == up;
            });
            if (hasPagefile) {
                out.hasPagefile = true;
                out.blockReason = L"Disk " + std::to_wstring(disk.diskNumber) +
                                  L" holds an active Windows virtual memory pagefile on drive " +
                                  std::wstring(1, up) + L":.";
                return out;
            }
        }
    }

    if (std::find(attachedVhdxHostDisks.begin(), attachedVhdxHostDisks.end(), disk.diskNumber) != attachedVhdxHostDisks.end()) {
        out.hasAttachedVirtualDisk = true;
        out.blockReason = L"Disk " + std::to_wstring(disk.diskNumber) +
                          L" hosts a currently mounted virtual disk (.vhd/.vhdx/.iso). Detach it first.";
        return out;
    }

    out.allowed = true;
    return out;
}

BareMetalDiskValidation inspectBareMetalTargetDisk(
    const PhysicalDiskInfo& disk,
    const std::vector<uint32_t>& blockedSourceDisks)
{
    core::ErrorModeGuard errMode;
    auto pagefiles = getActivePagefileDriveLetters();
    auto vhdHosts = collectAllAttachedVhdHostDiskNumbers();
    auto res = validateBareMetalTargetDisk(disk, blockedSourceDisks, pagefiles, vhdHosts);

    std::error_code ec;
    for (const auto& p : disk.partitions) {
        std::wstring summary = L"Part " + std::to_wstring(p.partitionNumber) + L" (" +
                               core::formatBytes(p.partitionLength);
        if (p.isEsp) {
            summary += L", EFI Boot";
        } else if (IsEqualGUID(p.partitionTypeGuid, MSR_GUID)) {
            summary += L", Reserved";
        } else if (IsEqualGUID(p.partitionTypeGuid, RECOVERY_GUID)) {
            summary += L", Recovery";
        } else {
            summary += L", Data/OS";
        }
        if (p.currentDriveLetter != 0) {
            summary += L", " + std::wstring(1, p.currentDriveLetter) + L":";
        }
        summary += L")";
        res.existingWarnings.push_back(summary);

        std::wstring probeBase;
        if (p.currentDriveLetter != 0) {
            probeBase = std::wstring(1, p.currentDriveLetter) + L":\\";
        } else if (!p.volumeDevicePath.empty()) {
            probeBase = core::ensureTrailingBackslash(p.volumeDevicePath);
        }

        if (!probeBase.empty()) {
            if (core::isBitLockerProtected(probeBase)) {
                res.existingWarnings.push_back(L"BitLocker volume detected on Part " + std::to_wstring(p.partitionNumber));
            }
            if (p.currentDriveLetter != 0 &&
                std::filesystem::exists(probeBase + L"Windows\\System32\\ntoskrnl.exe", ec) && !ec) {
                res.existingWarnings.push_back(L"Existing Windows installation on " + probeBase);
            }
        }
    }
    return res;
}

bool provisionBareMetalDisk(const BareMetalTargetIdentity& target,
                            BareMetalLayoutStyle style,
                            bool createRecoveryPartition,
                            const std::wstring& ntfsLabel,
                            const std::vector<uint32_t>& blockedSourceDisks,
                            std::wstring& outBootDrive,
                            std::wstring& outOsDrive,
                            uint32_t& outRecoveryPartNum,
                            uint32_t& outActualRecoveryMb,
                            std::wstring* outError)
{
    if (outError) outError->clear();
    outBootDrive.clear();
    outOsDrive.clear();
    outRecoveryPartNum = 0;
    outActualRecoveryMb = 0;

    core::acquirePrivileges();

    auto setErr = [&](const std::wstring& msg) {
        LOG_ERR(msg);
        if (outError) *outError = msg;
    };

    if (target.diskNumber == UINT32_MAX || target.expectedSizeBytes == 0) {
        setErr(L"Invalid target physical disk identity.");
        return false;
    }

    // Pre-validate label ANSI representability BEFORE wiping any partition table
    std::wstring safeLabel = sanitizeVolumeLabel(ntfsLabel, L"Windows");
    unsigned int labelCp = CP_ACP;
    if (!core::isAnsiCodepageRepresentable(safeLabel, &labelCp)) {
        setErr(L"Volume label '" + safeLabel + L"' cannot be represented safely in system codepage " +
               std::to_wstring(labelCp) + L".");
        return false;
    }

    // Reserve two distinct free drive letters before touching disk
    wchar_t bootLetter = core::findFreeDriveLetter();
    if (bootLetter == 0) {
        setErr(L"No free drive letters available (D-Z in use) for boot partition.");
        return false;
    }
    wchar_t osLetter = core::findFreeDriveLetter(bootLetter);
    if (osLetter == 0) {
        setErr(L"No second free drive letter available (D-Z in use) for Windows partition.");
        return false;
    }

    // Re-enumerate live disks immediately before wipe and assert exact hardware identity lock
    auto liveDisks = enumerateDisks();
    const PhysicalDiskInfo* diskPtr = findDiskByNumber(liveDisks, target.diskNumber);
    if (!diskPtr) {
        setErr(L"Physical Disk " + std::to_wstring(target.diskNumber) + L" is no longer present.");
        return false;
    }

    if (diskPtr->sizeBytes != target.expectedSizeBytes ||
        (!target.expectedModel.empty() && core::trim(diskPtr->model) != core::trim(target.expectedModel)) ||
        (!target.expectedSerial.empty() && core::trim(diskPtr->serialNumber) != core::trim(target.expectedSerial))) {
        setErr(L"Target Disk " + std::to_wstring(target.diskNumber) +
               L" identity changed since selection (model/serial/capacity mismatch). Aborted safely before wiping.");
        return false;
    }

    constexpr uint64_t kMinDiskBytes = 1024ULL * 1024ULL * 1024ULL;
    if (diskPtr->sizeBytes < kMinDiskBytes) {
        setErr(L"Disk " + std::to_wstring(target.diskNumber) + L" is smaller than 1 GB.");
        return false;
    }

    constexpr uint64_t kMaxMbrBytes = 0xFFFFFFFFULL * 512ULL; // 512B/512e 32-bit MBR limit (~2 TiB)
    if (style == BareMetalLayoutStyle::MBR_BIOS && diskPtr->sizeBytes > kMaxMbrBytes) {
        setErr(L"Legacy BIOS (MBR) layouts cannot address disks larger than 2 TiB (" +
               core::formatBytes(diskPtr->sizeBytes) +
               L"). Switch Partition & Boot Mode to UEFI (GPT Layout) for this drive.");
        return false;
    }

    auto validation = inspectBareMetalTargetDisk(*diskPtr, blockedSourceDisks);
    if (!validation.allowed) {
        setErr(L"SAFETY BLOCK: " + validation.blockReason);
        return false;
    }

    bcd::BcdManager::instance().notifyEspDiskModified(target.diskNumber);

    uint32_t wantedRecMb = computeBareMetalRecoveryMb(diskPtr->sizeBytes, createRecoveryPartition);
    uint64_t osPartMb = computeBareMetalOsPartitionMb(diskPtr->sizeBytes, style, wantedRecMb);
    if (osPartMb == 0) {
        wantedRecMb = 0;
    }

    auto cleanupAssignedLetters = [&]() {
        unmountEspLetter(bootLetter);
        std::wstring osDev = std::wstring(1, osLetter) + L":";
        std::wstring osCheckRoot = osDev + L"\\";
        if (!core::queryDosDeviceDynamic(osDev).empty() ||
            GetFileAttributesW(osCheckRoot.c_str()) != INVALID_FILE_ATTRIBUTES) {
            unmountEspLetter(osLetter);
        }
    };

    LOG_INFO(L"Provisioning bare-metal Disk " + std::to_wstring(target.diskNumber) + L" (" + diskPtr->model +
             L", " + (style == BareMetalLayoutStyle::GPT_UEFI ? L"GPT/UEFI" : L"MBR/BIOS") +
             L", Recovery=" + std::to_wstring(wantedRecMb) + L" MB)");

    if (style == BareMetalLayoutStyle::GPT_UEFI) {
        std::vector<uint32_t> autoParts;
        std::wstring step1Err;
        if (!cleanConvertGptAndCollectAutoParts(target.diskNumber, L"vhdbootmgr_bm_gpt", false, autoParts, &step1Err)) {
            setErr(step1Err);
            return false;
        }

        std::wstring layoutScript = buildBareMetalGptLayoutScript(
            target.diskNumber, bootLetter, osLetter, safeLabel, autoParts, osPartMb);
        auto layoutRes = core::runDiskpartScript(layoutScript, L"vhdbootmgr_bm_layout");
        if (layoutRes.exitCode != 0) {
            cleanupAssignedLetters();
            setErr(L"diskpart GPT partition/format failed (exit " + std::to_wstring(layoutRes.exitCode) + L"): " +
                   extractProcessDetail(layoutRes));
            return false;
        }
    } else {
        std::wstring mbrScript = buildBareMetalMbrScript(
            target.diskNumber, bootLetter, osLetter, safeLabel, osPartMb);
        auto mbrRes = core::runDiskpartScript(mbrScript, L"vhdbootmgr_bm_mbr");
        if (mbrRes.exitCode != 0) {
            cleanupAssignedLetters();
            setErr(L"diskpart MBR partition/format failed (exit " + std::to_wstring(mbrRes.exitCode) + L"): " +
                   extractProcessDetail(mbrRes));
            return false;
        }
    }

    // Checkpoint 1: Verify boot and OS volumes are mounted with expected filesystems
    updateDiskProperties(target.diskNumber);
    std::wstring bootRoot = std::wstring(1, bootLetter) + L":\\";
    std::wstring osRoot = std::wstring(1, osLetter) + L":\\";
    const wchar_t* expectedBootFs = (style == BareMetalLayoutStyle::GPT_UEFI) ? L"FAT32" : L"NTFS";

    auto checkVolFs = [](const std::wstring& rootSlash, const wchar_t* expectFs) -> bool {
        for (int attempt = 0; attempt < 5; ++attempt) {
            wchar_t fsBuf[64] = {};
            if (GetVolumeInformationW(rootSlash.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fsBuf, ARRAYSIZE(fsBuf))) {
                return _wcsicmp(fsBuf, expectFs) == 0;
            }
            Sleep(250);
        }
        return false;
    };

    if (!checkVolFs(bootRoot, expectedBootFs)) {
        cleanupAssignedLetters();
        setErr(L"Boot partition (" + bootRoot + L") did not format or mount cleanly as " + std::wstring(expectedBootFs) + L".");
        return false;
    }
    if (!checkVolFs(osRoot, L"NTFS")) {
        cleanupAssignedLetters();
        setErr(L"Windows OS partition (" + osRoot + L") did not mount cleanly as NTFS "
               L"(legacy removable USB sticks on older Windows versions only expose Partition 1).");
        return false;
    }

    outBootDrive = std::wstring(1, bootLetter) + L":";
    outOsDrive = std::wstring(1, osLetter) + L":";
    outActualRecoveryMb = wantedRecMb;

    if (wantedRecMb > 0) {
        auto afterDisks = enumerateDisks();
        for (const auto& d : afterDisks) {
            if (d.diskNumber != target.diskNumber) continue;
            for (const auto& p : d.partitions) {
                if (style == BareMetalLayoutStyle::GPT_UEFI && IsEqualGUID(p.partitionTypeGuid, RECOVERY_GUID)) {
                    outRecoveryPartNum = p.partitionNumber;
                    break;
                }
            }
            if (outRecoveryPartNum == 0) {
                uint32_t expectedNum = (style == BareMetalLayoutStyle::GPT_UEFI) ? 4U : 3U;
                for (const auto& p : d.partitions) {
                    if (p.partitionNumber == expectedNum) {
                        outRecoveryPartNum = p.partitionNumber;
                        break;
                    }
                }
            }
            break;
        }
    }

    LOG_INFO(L"Bare-metal provisioning verified. Boot=" + outBootDrive + L", OS=" + outOsDrive +
             L", RecoveryPart=" + std::to_wstring(outRecoveryPartNum));
    return true;
}

static bool isHostWindows8OrNewer() {
    using PFN_RtlGetVersion = LONG (WINAPI*)(PRTL_OSVERSIONINFOW);
    HMODULE hNt = GetModuleHandleW(L"ntdll.dll");
    if (!hNt) return false;
    auto pRtl = reinterpret_cast<PFN_RtlGetVersion>(
        reinterpret_cast<void*>(GetProcAddress(hNt, "RtlGetVersion")));
    if (!pRtl) return false;
    RTL_OSVERSIONINFOW vi = {};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (pRtl(&vi) != 0) return false;
    return vi.dwMajorVersion > 6 || (vi.dwMajorVersion == 6 && vi.dwMinorVersion >= 2);
}

bool readPeFileVersion(const std::wstring& exePath,
                       uint32_t& outMajor,
                       uint32_t& outMinor,
                       uint32_t& outBuild) {
    outMajor = 0;
    outMinor = 0;
    outBuild = 0;
    if (exePath.empty()) return false;

    DWORD dwHandle = 0;
    DWORD verSize = GetFileVersionInfoSizeW(exePath.c_str(), &dwHandle);
    if (verSize == 0) return false;

    std::vector<BYTE> verData(verSize);
    if (!GetFileVersionInfoW(exePath.c_str(), 0, verSize, verData.data())) {
        return false;
    }

    LPVOID lpBuffer = nullptr;
    UINT uLen = 0;
    if (!VerQueryValueW(verData.data(), L"\\", &lpBuffer, &uLen) ||
        lpBuffer == nullptr || uLen < sizeof(VS_FIXEDFILEINFO)) {
        return false;
    }

    const VS_FIXEDFILEINFO* pFileInfo = reinterpret_cast<const VS_FIXEDFILEINFO*>(lpBuffer);
    outMajor = static_cast<uint32_t>(HIWORD(pFileInfo->dwFileVersionMS));
    outMinor = static_cast<uint32_t>(LOWORD(pFileInfo->dwFileVersionMS));
    outBuild = static_cast<uint32_t>(HIWORD(pFileInfo->dwFileVersionLS));
    return true;
}

bool isCrossGenWin7WinReMismatch(const std::wstring& osWinDir) {
    std::wstring cleanWinDir = core::stripQuotesAndTrim(osWinDir);
    while (cleanWinDir.size() > 1 && (cleanWinDir.back() == L'\\' || cleanWinDir.back() == L'/')) {
        cleanWinDir.pop_back();
    }
    if (cleanWinDir.empty()) return false;
    return isTargetWindows7OrOlder(cleanWinDir) && isHostWindows8OrNewer();
}

bool validateReAgentXmlContent(const std::wstring& xmlPath,
                               const std::wstring& expectedPathFragment) {
    if (xmlPath.empty()) return false;
    HANDLE hFile = CreateFileW(xmlPath.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    core::HandleGuard guard(hFile);

    LARGE_INTEGER fileSize = {};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 0 ||
        fileSize.QuadPart > 4LL * 1024LL * 1024LL) {
        return false;
    }

    size_t totalBytes = static_cast<size_t>(fileSize.QuadPart);
    std::string raw(totalBytes, '\0');
    size_t offset = 0;
    while (offset < totalBytes) {
        DWORD chunkReq = static_cast<DWORD>((std::min<size_t>)(totalBytes - offset, 65536));
        DWORD chunkRead = 0;
        if (!ReadFile(hFile, &raw[offset], chunkReq, &chunkRead, nullptr)) {
            return false;
        }
        if (chunkRead == 0) break;
        offset += chunkRead;
    }
    raw.resize(offset);
    if (raw.empty()) return false;

    auto u8 = [&](size_t idx) -> unsigned char { return static_cast<unsigned char>(raw[idx]); };
    std::wstring decoded;
    bool looksUtf16Le = (raw.size() >= 2 && u8(0) == 0xFF && u8(1) == 0xFE) ||
                        (raw.size() >= 6 && u8(1) == 0x00 && u8(3) == 0x00 && u8(5) == 0x00);
    if (looksUtf16Le) {
        size_t start = (raw.size() >= 2 && u8(0) == 0xFF && u8(1) == 0xFE) ? 2 : 0;
        decoded.reserve((raw.size() - start) / 2);
        for (size_t i = start; i + 1 < raw.size(); i += 2) {
            uint16_t ch = static_cast<uint16_t>(u8(i) | (static_cast<uint16_t>(u8(i + 1)) << 8));
            if (ch != 0) decoded.push_back(static_cast<wchar_t>(ch));
        }
    } else {
        size_t start = (raw.size() >= 3 && u8(0) == 0xEF && u8(1) == 0xBB && u8(2) == 0xBF) ? 3 : 0;
        if (start >= raw.size()) return false;
        int byteLen = static_cast<int>(raw.size() - start);
        int needed = MultiByteToWideChar(CP_UTF8, 0, raw.data() + start, byteLen, nullptr, 0);
        if (needed > 0) {
            decoded.resize(static_cast<size_t>(needed));
            MultiByteToWideChar(CP_UTF8, 0, raw.data() + start, byteLen, &decoded[0], needed);
        } else {
            decoded.reserve(raw.size() - start);
            for (size_t i = start; i < raw.size(); ++i) {
                decoded.push_back(static_cast<wchar_t>(u8(i)));
            }
        }
    }

    std::wstring xmlLower = core::toLower(decoded);
    std::replace(xmlLower.begin(), xmlLower.end(), L'/', L'\\');
    if (xmlLower.find(L"<windowsre") == std::wstring::npos) {
        return false;
    }

    if (!expectedPathFragment.empty()) {
        std::wstring fragLower = core::toLower(expectedPathFragment);
        std::replace(fragLower.begin(), fragLower.end(), L'/', L'\\');
        if (xmlLower.find(fragLower) == std::wstring::npos) {
            return false;
        }
    }
    return true;
}

static std::wstring probeCompatibleToolInDirs(const wchar_t* exeName,
                                                const std::vector<std::wstring>& extraDirs) {
    if (!exeName || exeName[0] == L'\0') return L"";
    auto tryDir = [&](const std::wstring& dir) -> std::wstring {
        if (dir.empty()) return L"";
        std::wstring cand = core::ensureTrailingBackslash(dir) + exeName;
        DWORD attrs = GetFileAttributesW(cand.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
            core::isPeExecutableCompatibleWithHost(cand)) {
            return L"\"" + cand + L"\"";
        }
        return L"";
    };
    wchar_t sysDir[MAX_PATH] = {};
    UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::wstring hit = tryDir(sysDir);
        if (!hit.empty()) return hit;
    }
    for (const auto& dir : extraDirs) {
        std::wstring hit = tryDir(dir);
        if (!hit.empty()) return hit;
    }
    return L"";
}

std::wstring resolveBootsectCommand(const std::wstring& fallbackMediaPath,
                                    bool preferSystem32) {
    auto isExeCompatible = [](const std::wstring& path) -> bool {
        if (path.empty()) return false;
        DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
        return core::isPeExecutableCompatibleWithHost(path);
    };
    auto getArchSubdirs = []() -> std::vector<std::wstring> {
        const std::wstring host = core::getHostArchitecture();
        if (host == L"arm64") return { L"arm64", L"x64", L"amd64", L"x86" };
        if (host == L"x86") return { L"x86" };
        return { L"x64", L"amd64", L"x86" };
    };
    if (preferSystem32) {
        std::vector<std::wstring> extraDirs;
        if (core::isWinPeEnvironment()) {
            extraDirs.push_back(core::getWindowsDriveRoot() + L"sources");
            extraDirs.push_back(L"X:\\sources");
        }
        std::wstring exeDir = core::getExecutableDirectory();
        if (!exeDir.empty()) {
            extraDirs.push_back(exeDir);
        }
        std::wstring sysCmd = probeCompatibleToolInDirs(L"bootsect.exe", extraDirs);
        if (!sysCmd.empty()) {
            return sysCmd;
        }
    }

    std::wstring raw = core::stripQuotesAndTrim(fallbackMediaPath);
    if (!raw.empty()) {
        if (raw.size() == 2 && core::isAsciiDriveLetter(raw[0]) && raw[1] == L':') {
            raw += L'\\';
        }
        while (raw.size() > 3 && (raw.back() == L'\\' || raw.back() == L'/')) {
            raw.pop_back();
        }

        std::vector<std::filesystem::path> candidateRoots;
        auto addRoot = [&](const std::filesystem::path& p) {
            if (p.empty()) return;
            for (const auto& existing : candidateRoots) {
                if (core::toLower(existing.wstring()) == core::toLower(p.wstring())) return;
            }
            candidateRoots.push_back(p);
        };

        auto isArchSubdir = [](const std::wstring& dirName) {
            std::wstring low = core::toLower(dirName);
            return low == L"x64" || low == L"x86" || low == L"amd64" || low == L"arm64";
        };

        std::error_code ec;
        std::filesystem::path mediaP(raw);
        std::filesystem::path baseDir = (std::filesystem::is_directory(mediaP, ec) && !ec) ? mediaP : mediaP.parent_path();
        addRoot(baseDir);
        if (core::toLower(baseDir.filename().wstring()) == L"sources") {
            std::filesystem::path p1 = baseDir.parent_path();
            addRoot(p1);
            if (isArchSubdir(p1.filename().wstring())) {
                addRoot(p1.parent_path());
            }
        }
        if (mediaP.has_root_path()) {
            addRoot(mediaP.root_path());
        }

        for (const auto& root : candidateRoots) {
            for (const auto& arch : getArchSubdirs()) {
                std::filesystem::path archBs = root / arch / L"boot" / L"bootsect.exe";
                if (isExeCompatible(archBs.wstring())) {
                    return L"\"" + archBs.wstring() + L"\"";
                }
            }
            std::filesystem::path bs = root / L"boot" / L"bootsect.exe";
            if (isExeCompatible(bs.wstring())) {
                return L"\"" + bs.wstring() + L"\"";
            }
        }
    }

    // Last resort in WinPE: scan mounted local/CD/USB drives for \boot\bootsect.exe or dual-arch bootsect.exe
    if (core::isWinPeEnvironment()) {
        core::ErrorModeGuard errGuard;
        DWORD drives = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if (!(drives & (1u << i))) continue;
            wchar_t root[4] = { static_cast<wchar_t>(L'A' + i), L':', L'\\', 0 };
            UINT dt = GetDriveTypeW(root);
            if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE && dt != DRIVE_CDROM) continue;
            for (const auto& arch : getArchSubdirs()) {
                std::wstring archBs = std::wstring(root) + arch + L"\\boot\\bootsect.exe";
                if (isExeCompatible(archBs)) return L"\"" + archBs + L"\"";
            }
            std::wstring bs1 = std::wstring(root) + L"boot\\bootsect.exe";
            if (isExeCompatible(bs1)) return L"\"" + bs1 + L"\"";
            std::wstring bs2 = std::wstring(root) + L"sources\\bootsect.exe";
            if (isExeCompatible(bs2)) return L"\"" + bs2 + L"\"";
        }
    }
    return L"";
}

static std::wstring resolveReagentcPath() {
    std::vector<std::wstring> extraDirs;
    wchar_t winDir[MAX_PATH] = {};
    if (GetWindowsDirectoryW(winDir, MAX_PATH) >= 2 &&
        core::isAsciiDriveLetter(winDir[0]) && winDir[1] == L':') {
        extraDirs.push_back(std::wstring(1, winDir[0]) + L":\\sources");
    }
    if (core::isWinPeEnvironment()) {
        extraDirs.push_back(L"X:\\sources");
    }
    std::wstring exeDir = core::getExecutableDirectory();
    if (!exeDir.empty()) {
        extraDirs.push_back(exeDir);
    }
    return probeCompatibleToolInDirs(L"reagentc.exe", extraDirs);
}

bool isReagentcAvailable() {
    return !resolveReagentcPath().empty();
}

bool stageBareMetalWinRE(uint32_t diskNumber,
                         uint32_t recoveryPartNum,
                         wchar_t osDriveLetter,
                         std::wstring* outStatusNote)
{
    if (outStatusNote) outStatusNote->clear();
    if (!core::isAsciiDriveLetter(osDriveLetter)) {
        if (outStatusNote) *outStatusNote = L"Skipped WinRE staging (invalid OS drive letter).";
        return false;
    }

    auto findRecoveryPart = [&]() -> std::pair<wchar_t, std::wstring> {
        if (recoveryPartNum == 0) return { 0, L"" };
        auto disks = enumerateDisks();
        for (const auto& d : disks) {
            if (d.diskNumber != diskNumber) continue;
            for (const auto& p : d.partitions) {
                if (p.partitionNumber == recoveryPartNum) {
                    return { p.currentDriveLetter, p.volumeDevicePath };
                }
            }
        }
        return { 0, L"" };
    };

    auto hideStrayRecoveryLetter = [&]() {
        if (recoveryPartNum > 0) {
            auto [strayLetter, strayVol] = findRecoveryPart();
            (void)strayVol;
            if (strayLetter != 0) {
                unmountEspLetter(strayLetter);
            }
        }
    };

    wchar_t upOs = static_cast<wchar_t>(towupper(static_cast<wint_t>(osDriveLetter)));
    std::wstring osWinDir = std::wstring(1, upOs) + L":\\Windows";
    std::wstring recoverySubDir = osWinDir + L"\\System32\\Recovery";
    std::wstring srcWinre = recoverySubDir + L"\\Winre.wim";

    DWORD srcAttrs = GetFileAttributesW(srcWinre.c_str());
    if (srcAttrs == INVALID_FILE_ATTRIBUTES || (srcAttrs & FILE_ATTRIBUTE_DIRECTORY)) {
        hideStrayRecoveryLetter();
        if (outStatusNote) *outStatusNote = L"Image does not contain Winre.wim; skipped separate WinRE staging.";
        LOG_INFO(L"stageBareMetalWinRE: Winre.wim absent at " + srcWinre);
        return true;
    }

    if (isCrossGenWin7WinReMismatch(osWinDir)) {
        hideStrayRecoveryLetter();
        if (outStatusNote) {
            *outStatusNote = L"Windows 7 image on Windows 8+ host: kept Winre.wim in System32\\Recovery "
                             L"(skipped cross-generation ReAgentC /setreimage).";
        }
        LOG_INFO(L"stageBareMetalWinRE: skipped cross-generation ReAgentC for Win7 target " + osWinDir);
        return true;
    }

    if (recoveryPartNum == 0) {
        if (outStatusNote) *outStatusNote = L"Small disk mode: Winre.wim left inside Windows\\System32\\Recovery.";
        LOG_INFO(L"stageBareMetalWinRE: recoveryPartNum == 0; keeping Winre.wim inside OS volume.");
        return true;
    }

    std::wstring reagentExe = resolveReagentcPath();
    if (reagentExe.empty()) {
        hideStrayRecoveryLetter();
        if (outStatusNote) {
            *outStatusNote = L"reagentc.exe is absent in this WinPE environment; kept Winre.wim inside Windows\\System32\\Recovery.";
        }
        LOG_INFO(L"stageBareMetalWinRE: reagentc.exe absent in System32; skipping offline WinRE staging cleanly.");
        return true;
    }

    auto [existingRecLetter, recVolPath] = findRecoveryPart();
    EspMountGuard recGuard;
    wchar_t recLetter = 0;
    if (existingRecLetter != 0) {
        recGuard.adopt(existingRecLetter, true);
        recLetter = existingRecLetter;
    } else {
        recLetter = recGuard.mountOrReuse(diskNumber, recoveryPartNum, 0, recVolPath);
    }
    if (recLetter == 0) {
        if (outStatusNote) *outStatusNote = L"Could not temporarily mount Recovery partition; Winre.wim kept in OS volume.";
        LOG_WARN(L"stageBareMetalWinRE: failed mounting Disk " + std::to_wstring(diskNumber) +
                 L" Part " + std::to_wstring(recoveryPartNum));
        return false;
    }

    std::wstring recRoot = std::wstring(1, recLetter) + L":";
    std::wstring recFolder = recRoot + L"\\Recovery";
    std::wstring recWinreDir = recFolder + L"\\WindowsRE";
    CreateDirectoryW(recFolder.c_str(), nullptr);
    SetFileAttributesW(recFolder.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    if (!CreateDirectoryW(recWinreDir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        DWORD err = GetLastError();
        recGuard.unmount();
        if (outStatusNote) *outStatusNote = L"Could not create Recovery\\WindowsRE folder (" + core::formatWin32ErrorSummary(err) + L").";
        LOG_WARN(L"stageBareMetalWinRE: failed creating " + recWinreDir);
        return false;
    }

    std::wstring dstWinre = recWinreDir + L"\\Winre.wim";
    DWORD dstAttrs = GetFileAttributesW(dstWinre.c_str());
    if (dstAttrs != INVALID_FILE_ATTRIBUTES) {
        SetFileAttributesW(dstWinre.c_str(), FILE_ATTRIBUTE_NORMAL);
    }
    if (!CopyFileW(srcWinre.c_str(), dstWinre.c_str(), FALSE)) {
        DWORD err = GetLastError();
        recGuard.unmount();
        if (outStatusNote) *outStatusNote = L"Failed copying Winre.wim to Recovery partition (" + core::formatWin32ErrorSummary(err) + L").";
        LOG_WARN(L"stageBareMetalWinRE: CopyFileW failed, error=" + std::to_wstring(err));
        return false;
    }
    SetFileAttributesW(dstWinre.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);

    std::wstring reagentWorkDir = std::filesystem::path(core::stripQuotesAndTrim(reagentExe)).parent_path().wstring();
    std::wstring cmd = reagentExe + L" /setreimage /path \"" + recWinreDir + L"\" /target \"" + osWinDir + L"\"";
    auto regRes = core::runProcess(cmd, reagentWorkDir);

    std::wstring reagentXml = recoverySubDir + L"\\ReAgent.xml";
    bool dstExists = (GetFileAttributesW(dstWinre.c_str()) != INVALID_FILE_ATTRIBUTES);
    bool xmlExists = (GetFileAttributesW(reagentXml.c_str()) != INVALID_FILE_ATTRIBUTES);
    bool xmlValid = xmlExists && validateReAgentXmlContent(reagentXml, L"Recovery\\WindowsRE");

    if (regRes.exitCode != 0 || !dstExists || !xmlValid) {
        if (dstExists) {
            SetFileAttributesW(dstWinre.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(dstWinre.c_str());
        }
        recGuard.unmount();
        std::wstring detail = extractProcessDetail(regRes);
        if (outStatusNote) {
            *outStatusNote = L"ReAgentC offline registration did not confirm (" +
                             (detail.empty() ? (L"exit " + std::to_wstring(regRes.exitCode) +
                                                (!xmlValid && xmlExists ? L", invalid ReAgent.xml" : L""))
                                             : detail) +
                             L"); original Winre.wim preserved in OS volume.";
        }
        LOG_WARN(L"stageBareMetalWinRE: ReAgentC exit=" + std::to_wstring(regRes.exitCode) +
                 L", dstExists=" + std::to_wstring(dstExists ? 1 : 0) +
                 L", xmlValid=" + std::to_wstring(xmlValid ? 1 : 0));
        return false;
    }

    // Verified staged cleanly on dedicated Recovery partition; remove redundant copy in System32\Recovery
    SetFileAttributesW(srcWinre.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!DeleteFileW(srcWinre.c_str())) {
        SetFileAttributesW(srcWinre.c_str(), srcAttrs);
    }

    recGuard.unmount();
    if (outStatusNote) {
        *outStatusNote = L"WinRE staged on hidden Recovery partition and registered offline (auto-enables on first boot).";
    }
    LOG_INFO(L"Staged WinRE successfully on Disk " + std::to_wstring(diskNumber) +
             L" Part " + std::to_wstring(recoveryPartNum) + L" and hid temporary drive letter.");
    return true;
}

bool installBareMetalBootloader(wchar_t osDriveLetter,
                                wchar_t bootDriveLetter,
                                BareMetalLayoutStyle style,
                                const std::wstring& entryDescription,
                                bool syncFirmware,
                                std::wstring* outError,
                                const std::wstring& fallbackMediaPath,
                                std::wstring* outNotice)
{
    if (outError) outError->clear();
    if (outNotice) outNotice->clear();
    auto setErr = [&](const std::wstring& msg) {
        LOG_ERR(msg);
        if (outError) *outError = msg;
    };

    if (!core::isAsciiDriveLetter(osDriveLetter) || !core::isAsciiDriveLetter(bootDriveLetter)) {
        setErr(L"Invalid OS or Boot drive letter for bootloader setup.");
        return false;
    }

    wchar_t upOs = static_cast<wchar_t>(towupper(static_cast<wint_t>(osDriveLetter)));
    wchar_t upBoot = static_cast<wchar_t>(towupper(static_cast<wint_t>(bootDriveLetter)));
    std::wstring osWinDir = std::wstring(1, upOs) + L":\\Windows";
    std::wstring bootTarget = std::wstring(1, upBoot) + L":";

    // Checkpoint 2: Verify core OS image files before installing bootloader
    std::error_code ec;
    std::wstring ntosPath = osWinDir + L"\\System32\\ntoskrnl.exe";
    std::wstring sysHivePath = osWinDir + L"\\System32\\config\\SYSTEM";
    std::wstring winloadPath = osWinDir + L"\\System32\\" +
                               ((style == BareMetalLayoutStyle::GPT_UEFI) ? L"winload.efi" : L"winload.exe");
    if (!std::filesystem::is_regular_file(ntosPath, ec) ||
        !std::filesystem::is_regular_file(sysHivePath, ec) ||
        !std::filesystem::is_regular_file(winloadPath, ec)) {
        setErr(L"Applied Windows image at " + osWinDir + L" is incomplete (missing ntoskrnl.exe, SYSTEM hive, or winload).");
        return false;
    }

    std::wstring bcdPath;
    std::wstring bootBinPath;

    if (style == BareMetalLayoutStyle::GPT_UEFI) {
        core::ProcessResult bcdbootRes;
        bool actualSynced = false;
        LOG_INFO(L"Installing bare-metal UEFI bootloader from " + osWinDir + L" onto " + bootTarget +
                 (syncFirmware ? L" (NVRAM sync ON)" : L" (/nofirmwaresync)"));
        if (!runBcdBootUefi(osWinDir, bootTarget, false, false, syncFirmware, true, bcdbootRes, &actualSynced)) {
            std::wstring detail = extractProcessDetail(bcdbootRes);
            setErr(L"bcdboot /f UEFI failed (exit " + std::to_wstring(bcdbootRes.exitCode) + L")" +
                   (detail.empty() ? L"." : (L": " + detail)));
            return false;
        }
        if (syncFirmware && !actualSynced && outNotice) {
            *outNotice = L"UEFI NVRAM registration fell back to /nofirmwaresync (ESP files were written cleanly; use UEFI boot key / efibootmgr if NVRAM did not update).";
        }
        bcdPath = bootTarget + L"\\EFI\\Microsoft\\Boot\\BCD";
        bootBinPath = bootTarget + L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
    } else {
        LOG_INFO(L"Installing bare-metal Legacy BIOS bootloader onto " + bootTarget);
        core::ProcessResult bcdbootRes;
        if (!runBcdBootBios(osWinDir, bootTarget, true, bcdbootRes)) {
            std::wstring detail = extractProcessDetail(bcdbootRes);
            setErr(L"bcdboot /f BIOS failed (exit " + std::to_wstring(bcdbootRes.exitCode) + L")" +
                   (detail.empty() ? L"." : (L": " + detail)));
            return false;
        }

        // Write MBR & PBR boot code via bootsect.exe (required so MBR LBA 0 bootstrap is populated after diskpart clean)
        if (!writeMbrBootSector(bootTarget, fallbackMediaPath, outError)) {
            return false;
        }
        bcdPath = bootTarget + L"\\Boot\\BCD";
        bootBinPath = bootTarget + L"\\bootmgr";
    }

    // Checkpoint 4: Verify boot binaries and BCD store exist before hiding boot partition
    if (!std::filesystem::is_regular_file(bcdPath, ec) ||
        !std::filesystem::is_regular_file(bootBinPath, ec)) {
        setErr(L"Bootloader verification failed: missing BCD or boot manager binary at " + bootTarget + L".");
        return false;
    }

    std::wstring bcdArg = core::resolveSystemToolPath(L"bcdedit.exe") + L" /store \"" + bcdPath + L"\" ";
    core::runProcess(bcdArg + L"/set {bootmgr} timeout 5");
    if (!core::trim(entryDescription).empty()) {
        std::wstring safeDesc = core::sanitizeCliArgText(entryDescription, L"Windows");
        core::runProcess(bcdArg + L"/set {default} description \"" + safeDesc + L"\"");
    }

    LOG_INFO(L"Verified bare-metal bootloader artifacts at " + bootTarget);
    return true;
}

bool flushVolumeWriteCache(wchar_t driveLetter) noexcept {
    if (!core::isAsciiDriveLetter(driveLetter)) return false;
    wchar_t up = static_cast<wchar_t>(towupper(static_cast<wint_t>(driveLetter)));
    std::wstring volPath = L"\\\\.\\" + std::wstring(1, up) + L":";
    HANDLE hVol = CreateFileW(volPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (hVol == INVALID_HANDLE_VALUE) {
        return false;
    }
    BOOL ok = FlushFileBuffers(hVol);
    CloseHandle(hVol);
    return ok != FALSE;
}

std::vector<DiskGapInfo> calculateUnallocatedGaps(uint64_t diskSizeBytes,
                                                  PartitionStyle style,
                                                  const std::vector<PartitionInfo>& partitions,
                                                  uint64_t minGapBytes,
                                                  const std::vector<MbrExtendedContainer>& mbrExtendedContainers)
{
    std::vector<DiskGapInfo> gaps;
    if (diskSizeBytes < minGapBytes) {
        return gaps;
    }

    // Standard 1 MiB start alignment leaves room for MBR / primary GPT header
    constexpr uint64_t kAlignBytes = 1048576ULL;
    // GPT stores backup partition table in final 33 LBAs (~16.5 KiB on 512B, 132 KiB on 4K); reserve 1 MiB margin.
    // MBR 32-bit LBA fields cannot address beyond 0xFFFFFFFF * 512 bytes (~2 TiB).
    constexpr uint64_t kMbrMaxBytes = 0xFFFFFFFFULL * 512ULL;
    uint64_t tailLimit = diskSizeBytes;
    if (style == PartitionStyle::GPT && diskSizeBytes > kAlignBytes) {
        tailLimit = diskSizeBytes - kAlignBytes;
    } else if (style == PartitionStyle::MBR) {
        tailLimit = (std::min)(diskSizeBytes, kMbrMaxBytes);
    }

    std::vector<std::pair<uint64_t, uint64_t>> occupied;
    occupied.reserve(partitions.size() + mbrExtendedContainers.size());
    for (const auto& p : partitions) {
        if (p.partitionLength > 0) {
            occupied.emplace_back(p.startingOffset, p.startingOffset + p.partitionLength);
        }
    }
    if (style == PartitionStyle::MBR) {
        for (const auto& ext : mbrExtendedContainers) {
            if (ext.partitionLength > 0) {
                occupied.emplace_back(ext.startingOffset, ext.startingOffset + ext.partitionLength);
            }
        }
    }
    std::sort(occupied.begin(), occupied.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });

    uint64_t cursor = kAlignBytes;
    for (const auto& span : occupied) {
        if (span.first > cursor) {
            uint64_t gapLen = span.first - cursor;
            if (gapLen >= minGapBytes) {
                gaps.push_back({ cursor, gapLen });
            }
        }
        if (span.second > cursor) {
            cursor = span.second;
        }
    }

    if (tailLimit > cursor) {
        uint64_t tailLen = tailLimit - cursor;
        if (tailLen >= minGapBytes) {
            gaps.push_back({ cursor, tailLen });
        }
    }

    // Also expose reclaimable space inside MBR extended containers (e.g. after deleting logical partitions)
    if (style == PartitionStyle::MBR) {
        for (const auto& ext : mbrExtendedContainers) {
            if (ext.partitionLength <= kAlignBytes) continue;
            uint64_t extStart = ext.startingOffset + kAlignBytes;
            uint64_t extEnd = (std::min)(ext.startingOffset + ext.partitionLength, tailLimit);
            if (extEnd <= extStart) continue;

            std::vector<std::pair<uint64_t, uint64_t>> logicalSpans;
            for (const auto& p : partitions) {
                if (p.partitionLength == 0) continue;
                uint64_t pEnd = p.startingOffset + p.partitionLength;
                if (p.startingOffset >= ext.startingOffset && pEnd <= ext.startingOffset + ext.partitionLength) {
                    logicalSpans.emplace_back(p.startingOffset, pEnd);
                }
            }
            std::sort(logicalSpans.begin(), logicalSpans.end(), [](const auto& a, const auto& b) {
                return a.first < b.first;
            });
            uint64_t lCur = extStart;
            for (const auto& ls : logicalSpans) {
                if (ls.first > lCur && (ls.first - lCur) >= minGapBytes) {
                    gaps.push_back({ lCur, ls.first - lCur });
                }
                // Reserve 1 MiB EBR link track after each logical partition for subsequent chained logical partitions
                uint64_t nextBase = (ls.second <= extEnd && (extEnd - ls.second) > kAlignBytes)
                    ? (ls.second + kAlignBytes)
                    : extEnd;
                if (nextBase > lCur) lCur = nextBase;
            }
            if (extEnd > lCur && (extEnd - lCur) >= minGapBytes) {
                gaps.push_back({ lCur, extEnd - lCur });
            }
        }
        std::sort(gaps.begin(), gaps.end(), [](const DiskGapInfo& a, const DiskGapInfo& b) {
            return a.startingOffset < b.startingOffset;
        });
    }
    return gaps;
}

bool isLinuxOrForeignPartition(const PartitionInfo& part) {
    if (part.fsSig == core::FilesystemSignature::EXT_FS ||
        part.fsSig == core::FilesystemSignature::BTRFS ||
        part.fsSig == core::FilesystemSignature::XFS ||
        part.fsSig == core::FilesystemSignature::LINUX_SWAP ||
        part.fsSig == core::FilesystemSignature::BITLOCKER) {
        return true;
    }
    if (part.mbrPartitionType == 0x42 ||
        part.mbrPartitionType == 0x82 || part.mbrPartitionType == 0x83 ||
        part.mbrPartitionType == 0x8E || part.mbrPartitionType == 0xFD) {
        return true;
    }
    return IsEqualGUID(part.partitionTypeGuid, LINUX_FS_GUID) ||
           IsEqualGUID(part.partitionTypeGuid, LINUX_SWAP_GUID) ||
           IsEqualGUID(part.partitionTypeGuid, LINUX_ROOT_X64_GUID) ||
           IsEqualGUID(part.partitionTypeGuid, kGptLdmMetaGuid) ||
           IsEqualGUID(part.partitionTypeGuid, kGptLdmDataGuid);
}

bool diskHasMsrPartition(const PhysicalDiskInfo& disk) {
    if (disk.partStyle != PartitionStyle::GPT) return false;
    for (const auto& p : disk.partitions) {
        if (IsEqualGUID(p.partitionTypeGuid, MSR_GUID)) return true;
    }
    return false;
}

uint64_t calculateContiguousTrailingGapBytes(const PhysicalDiskInfo& disk, uint32_t partNumber) {
    if (disk.partStyle == PartitionStyle::RAW) return 0;
    constexpr uint64_t kAlignBytes = 1048576ULL;
    constexpr uint64_t kMbrMaxBytes = 0xFFFFFFFFULL * 512ULL;
    uint64_t tailLimit = disk.sizeBytes;
    if (disk.partStyle == PartitionStyle::GPT && disk.sizeBytes > kAlignBytes) {
        tailLimit = disk.sizeBytes - kAlignBytes;
    } else if (disk.partStyle == PartitionStyle::MBR) {
        tailLimit = (std::min)(disk.sizeBytes, kMbrMaxBytes);
    }

    const PartitionInfo* target = findPartitionByNumber(disk, partNumber);
    if (!target || target->partitionLength == 0) return 0;
    uint64_t targetEnd = target->startingOffset + target->partitionLength;

    if (disk.partStyle == PartitionStyle::MBR && target->isLogical) {
        for (const auto& ext : disk.mbrExtendedContainers) {
            if (target->startingOffset >= ext.startingOffset &&
                targetEnd <= ext.startingOffset + ext.partitionLength) {
                tailLimit = (std::min)(tailLimit, ext.startingOffset + ext.partitionLength);
                break;
            }
        }
    }
    if (targetEnd >= tailLimit) return 0;

    uint64_t nextStart = tailLimit;
    for (const auto& p : disk.partitions) {
        if (p.partitionNumber == partNumber || p.partitionLength == 0) continue;
        if (p.startingOffset >= targetEnd) {
            uint64_t pEffectiveStart = p.startingOffset;
            if (disk.partStyle == PartitionStyle::MBR && target->isLogical && p.isLogical) {
                // Subsequent logical partition's EBR header occupies the 1 MiB track immediately before p.startingOffset
                pEffectiveStart = (p.startingOffset >= targetEnd + kAlignBytes)
                    ? (p.startingOffset - kAlignBytes)
                    : targetEnd;
            }
            if (pEffectiveStart < nextStart) {
                nextStart = pEffectiveStart;
            }
        }
    }
    if (disk.partStyle == PartitionStyle::MBR && !target->isLogical) {
        for (const auto& ext : disk.mbrExtendedContainers) {
            if (ext.partitionLength == 0) continue;
            if (ext.startingOffset >= targetEnd && ext.startingOffset < nextStart) {
                nextStart = ext.startingOffset;
            }
        }
    }
    return (nextStart > targetEnd) ? (nextStart - targetEnd) : 0;
}

std::wstring buildCreatePartitionInGapScript(uint32_t diskNumber,
                                             PartitionStyle style,
                                             CustomPartRole role,
                                             uint64_t alignedOffsetBytes,
                                             uint64_t sizeMb,
                                             wchar_t assignLetter,
                                             const std::wstring& sanitizedLabel,
                                             bool insideMbrExtended)
{
    uint64_t offsetKb = alignedOffsetBytes / 1024ULL;
    std::wstringstream ss;
    ss << L"select disk " << diskNumber << L"\n";
    ss << L"online disk noerr\n";
    ss << L"attributes disk clear readonly noerr\n";

    if (role == CustomPartRole::MSR_RESERVED && style == PartitionStyle::GPT) {
        ss << L"create partition msr";
        if (sizeMb > 0) ss << L" size=" << sizeMb;
        if (offsetKb > 0) ss << L" offset=" << offsetKb;
        ss << L"\n";
        ss << L"exit\n";
        return ss.str();
    }

    if (role == CustomPartRole::EFI_FAT32 && style == PartitionStyle::GPT) {
        ss << L"create partition efi";
        if (sizeMb > 0) ss << L" size=" << sizeMb;
        if (offsetKb > 0) ss << L" offset=" << offsetKb;
        ss << L"\n";
        ss << L"format quick fs=fat32 label=\"SYSTEM\" override\n";
        ss << L"remove noerr\n";
        ss << L"exit\n";
        return ss.str();
    }

    ss << ((style == PartitionStyle::MBR && insideMbrExtended)
               ? L"create partition logical"
               : L"create partition primary");
    if (sizeMb > 0) ss << L" size=" << sizeMb;
    if (offsetKb > 0) ss << L" offset=" << offsetKb;
    ss << L"\n";
    const bool isFat32 = (role == CustomPartRole::BASIC_DATA_FAT32);
    const bool isExFat = (role == CustomPartRole::BASIC_DATA_EXFAT);
    const size_t maxLbl = isFat32 ? 11 : (isExFat ? 15 : 32);
    const wchar_t* fsName = isFat32 ? L"fat32" : (isExFat ? L"exfat" : L"ntfs");
    std::wstring label = sanitizeVolumeLabel(sanitizedLabel, L"VHD_DATA", maxLbl);
    ss << L"format quick fs=" << fsName << L" label=\"" << label << L"\" override\n";
    if (core::isAsciiDriveLetter(assignLetter)) {
        wchar_t upL = static_cast<wchar_t>(towupper(static_cast<wint_t>(assignLetter)));
        ss << L"remove noerr\n";
        ss << L"assign letter=" << upL << L"\n";
    }
    ss << L"exit\n";
    return ss.str();
}

std::wstring buildExtendPartitionScript(uint32_t diskNumber,
                                        uint32_t partNumber,
                                        uint64_t extendMb)
{
    std::wstringstream ss;
    ss << L"select disk " << diskNumber << L"\n";
    ss << L"online disk noerr\n";
    ss << L"attributes disk clear readonly noerr\n";
    ss << L"select partition " << partNumber << L"\n";
    ss << L"extend";
    if (extendMb > 0) {
        ss << L" size=" << extendMb;
    }
    ss << L"\n";
    ss << L"exit\n";
    return ss.str();
}

std::wstring buildFormatPartitionScript(uint32_t diskNumber,
                                        uint32_t partNumber,
                                        PartitionStyle style,
                                        bool needsTypeReset,
                                        FormatPartitionTarget target,
                                        const std::wstring& sanitizedLabel,
                                        wchar_t assignLetter)
{
    const bool toEfi = (target == FormatPartitionTarget::EFI_SYSTEM_FAT32);
    const bool isFat32 = (target == FormatPartitionTarget::FAT32_DATA || toEfi);
    const bool isExFat = (target == FormatPartitionTarget::EXFAT_DATA);
    const size_t maxLbl = isFat32 ? 11 : (isExFat ? 15 : 32);
    const wchar_t* fsName = isFat32 ? L"fat32" : (isExFat ? L"exfat" : L"ntfs");
    std::wstring label = sanitizeVolumeLabel(sanitizedLabel, toEfi ? L"SYSTEM" : L"Data", maxLbl);

    std::wstringstream ss;
    ss << L"select disk " << diskNumber << L"\n";
    ss << L"online disk noerr\n";
    ss << L"attributes disk clear readonly noerr\n";
    ss << L"select partition " << partNumber << L"\n";

    if (style == PartitionStyle::GPT) {
        if (toEfi) {
            ss << L"remove noerr\n";
            // GPT EFI System Partition Type GUID + clear inherited hidden/no-automount/RO attributes
            ss << L"set id=c12a7328-f81f-11d2-ba4b-00a0c93ec93b override\n";
            ss << L"gpt attributes=0x0000000000000000\n";
        } else {
            if (needsTypeReset) {
                // Convert EFI/Recovery/Linux/Foreign GPT Type GUID back to Basic Data
                ss << L"set id=ebd0a0a2-b9e5-4433-87c0-68b6b72699c7 override\n";
            }
            ss << L"gpt attributes=0x0000000000000000\n";
            ss << L"attributes volume clear readonly noerr\n";
            ss << L"attributes volume clear nodefaultdriveletter noerr\n";
        }
    } else if (style == PartitionStyle::MBR) {
        if (needsTypeReset) {
            ss << L"set id=" << (isFat32 ? L"0c" : L"07") << L" override\n";
        }
        ss << L"attributes volume clear readonly noerr\n";
        ss << L"attributes volume clear nodefaultdriveletter noerr\n";
    }

    ss << L"format quick fs=" << fsName << L" label=\"" << label << L"\" override\n";
    if (!toEfi && core::isAsciiDriveLetter(assignLetter)) {
        wchar_t upL = static_cast<wchar_t>(towupper(static_cast<wint_t>(assignLetter)));
        ss << L"remove noerr\n";
        ss << L"remove letter=" << upL << L" noerr\n";
        ss << L"assign letter=" << upL << L"\n";
    } else if (toEfi) {
        ss << L"remove noerr\n";
    }
    ss << L"exit\n";
    return ss.str();
}

std::wstring buildDriveLetterScript(uint32_t diskNumber,
                                     uint32_t partNumber,
                                     wchar_t currentLetter,
                                     wchar_t newLetter)
{
    std::wstringstream ss;
    ss << L"select disk " << diskNumber << L"\n";
    ss << L"online disk noerr\n";
    ss << L"attributes disk clear readonly noerr\n";
    ss << L"select partition " << partNumber << L"\n";
    if (core::isAsciiDriveLetter(currentLetter)) {
        wchar_t upCur = static_cast<wchar_t>(towupper(static_cast<wint_t>(currentLetter)));
        ss << L"remove letter=" << upCur << L" noerr\n";
    } else {
        ss << L"remove noerr\n";
    }
    if (core::isAsciiDriveLetter(newLetter)) {
        wchar_t upNew = static_cast<wchar_t>(towupper(static_cast<wint_t>(newLetter)));
        ss << L"assign letter=" << upNew << L"\n";
    }
    ss << L"exit\n";
    return ss.str();
}

bool createPartitionInGap(uint32_t diskNumber,
                          PartitionStyle style,
                          CustomPartRole role,
                          uint64_t gapStartBytes,
                          uint64_t gapLengthBytes,
                          uint64_t sizeMb,
                          const std::wstring& volumeLabel,
                          wchar_t* outAssignedLetter,
                          std::wstring* outError)
{
    if (outAssignedLetter) *outAssignedLetter = 0;
    if (outError) outError->clear();
    auto setErr = [&](const std::wstring& msg) {
        LOG_ERR(msg);
        if (outError) *outError = msg;
    };

    if (style != PartitionStyle::GPT &&
        (role == CustomPartRole::EFI_FAT32 || role == CustomPartRole::MSR_RESERVED)) {
        setErr(L"EFI and MSR partitions require a GPT partition table.");
        return false;
    }

    auto disks = enumerateDisks();
    const PhysicalDiskInfo* dPtr = findDiskByNumber(disks, diskNumber);
    if (!dPtr) {
        setErr(L"Target Disk " + std::to_wstring(diskNumber) + L" not found.");
        return false;
    }
    if (dPtr->isWinPeBootMedia) {
        setErr(L"SAFETY BLOCK: Disk " + std::to_wstring(diskNumber) + L" hosts the live WinPE boot media.");
        return false;
    }
    if (dPtr->isDynamicDisk) {
        setErr(L"SAFETY BLOCK: Disk " + std::to_wstring(diskNumber) +
               L" is a Windows Dynamic Disk (LDM). Basic-disk partition creation is blocked.");
        return false;
    }

    bool insideExtended = false;
    if (dPtr && style == PartitionStyle::MBR) {
        for (const auto& ext : dPtr->mbrExtendedContainers) {
            if (gapStartBytes >= ext.startingOffset &&
                gapStartBytes + gapLengthBytes <= ext.startingOffset + ext.partitionLength) {
                insideExtended = true;
                break;
            }
        }
    }

    if (dPtr && style == PartitionStyle::MBR && !insideExtended && dPtr->mbrPrimarySlotCount >= 4) {
        setErr(L"MBR disks support at most 4 primary partitions. Convert disk to GPT or delete an unused partition first.");
        return false;
    }

    constexpr uint64_t kAlign = 1048576ULL;
    uint64_t alignedOff = ((gapStartBytes + kAlign - 1ULL) / kAlign) * kAlign;
    uint64_t gapEnd = gapStartBytes + gapLengthBytes;
    if (alignedOff >= gapEnd || (gapEnd - alignedOff) < (16ULL * kAlign)) {
        setErr(L"Unallocated gap is too small after 1 MiB alignment (< 16 MB).");
        return false;
    }
    uint64_t maxAvailMb = (gapEnd - alignedOff) / kAlign;
    const bool useMaxWholeGap = (sizeMb == 0);
    if (!useMaxWholeGap && sizeMb > maxAvailMb) {
        setErr(L"Requested partition size (" + std::to_wstring(sizeMb) +
               L" MB) exceeds selected unallocated gap (" + std::to_wstring(maxAvailMb) + L" MB).");
        return false;
    }
    uint64_t effSizeMb = useMaxWholeGap ? maxAvailMb : sizeMb;
    if (role == CustomPartRole::MSR_RESERVED && effSizeMb < 16) effSizeMb = 16;
    if (effSizeMb < 16 || effSizeMb > maxAvailMb) {
        setErr(L"Requested partition size (" + std::to_wstring(effSizeMb) +
               L" MB) does not fit in selected unallocated gap (" + std::to_wstring(maxAvailMb) + L" MB).");
        return false;
    }
    if (role == CustomPartRole::EFI_FAT32 && effSizeMb < 32) {
        setErr(L"EFI FAT32 partitions must be at least 32 MB (260-500 MB recommended).");
        return false;
    }
    if ((role == CustomPartRole::BASIC_DATA_FAT32 || role == CustomPartRole::EFI_FAT32) && effSizeMb > 32768ULL) {
        setErr(L"FAT32 format is limited to 32,768 MB (32 GB) in Windows DiskPart.");
        return false;
    }

    constexpr uint64_t kMbrMaxBytes = 0xFFFFFFFFULL * 512ULL;
    uint64_t scriptSizeMb = effSizeMb;
    if ((useMaxWholeGap || (insideExtended && effSizeMb >= maxAvailMb)) &&
        !(style == PartitionStyle::MBR && gapEnd > kMbrMaxBytes)) {
        // Omitting size= lets diskpart claim the full gap cleanly and account for MBR EBR link overhead
        scriptSizeMb = 0;
    }

    const bool isData = (role == CustomPartRole::BASIC_DATA_NTFS ||
                         role == CustomPartRole::BASIC_DATA_FAT32 ||
                         role == CustomPartRole::BASIC_DATA_EXFAT);
    const size_t maxLbl = (role == CustomPartRole::BASIC_DATA_FAT32) ? 11
                        : ((role == CustomPartRole::BASIC_DATA_EXFAT) ? 15 : 32);
    std::wstring cleanLabel = sanitizeVolumeLabel(volumeLabel, L"VHD_DATA", maxLbl);
    if (isData && !core::isAnsiCodepageRepresentable(cleanLabel)) {
        setErr(L"Volume label contains characters not representable in system ANSI codepage.");
        return false;
    }

    wchar_t dataLetter = 0;
    if (isData) {
        dataLetter = core::findFreeDriveLetter();
    }

    std::wstring script = buildCreatePartitionInGapScript(
        diskNumber, style, role, alignedOff, scriptSizeMb, dataLetter, cleanLabel, insideExtended);
    auto res = core::runDiskpartScript(script, L"vhdbootmgr_mkpart");
    if (res.exitCode != 0) {
        setErr(L"diskpart create partition failed (exit " + std::to_wstring(res.exitCode) + L"): " + extractProcessDetail(res));
        return false;
    }

    updateDiskProperties(diskNumber);
    if (isData && dataLetter != 0) {
        std::wstring dataRoot = std::wstring(1, dataLetter) + L":\\";
        for (int i = 0; i < 6; ++i) {
            if (GetFileAttributesW(dataRoot.c_str()) != INVALID_FILE_ATTRIBUTES) {
                break;
            }
            Sleep(200);
        }
        if (outAssignedLetter) *outAssignedLetter = dataLetter;
    }
    LOG_INFO(L"Created single partition on Disk " + std::to_wstring(diskNumber) +
             L" (offset=" + std::to_wstring(alignedOff) + L", sizeMb=" + std::to_wstring(effSizeMb) + L")");
    return true;
}

uint64_t parseDiskpartShrinkMaxMb(const std::wstring& output) {
    // Matches "The maximum number of reclaimable bytes is: 123456 MB", "123 456 Mo", "12,5 GB", Cyrillic "123 456 МБ", etc.
    std::wregex re(
        L"([0-9][0-9,\\.' \\u00A0\\u202F]*[0-9]|[0-9]+)\\s*(MB|GB|KB|Mo|Go|Ko|\\u041C\\u0411|\\u043C\\u0431|\\u0413\\u0411|\\u0433\\u0431|\\u041A\\u0411|\\u043A\\u0431)",
        std::regex_constants::icase);
    std::wsmatch m;
    if (!std::regex_search(output, m, re)) {
        return 0;
    }
    const std::wstring rawNum = m[1].str();
    size_t lastSep = rawNum.find_last_of(L",.");
    bool hasFraction = false;
    if (lastSep != std::wstring::npos) {
        size_t digitsAfter = 0;
        bool cleanAfter = true;
        for (size_t i = lastSep + 1; i < rawNum.size(); ++i) {
            if (iswdigit(static_cast<wint_t>(rawNum[i]))) {
                ++digitsAfter;
            } else {
                cleanAfter = false;
                break;
            }
        }
        if (cleanAfter && (digitsAfter == 1 || digitsAfter == 2)) {
            hasFraction = true;
        }
    }

    auto foldUnitLower = [](const std::wstring& u) {
        std::wstring out;
        out.reserve(u.size());
        for (wchar_t ch : u) {
            if (ch >= L'A' && ch <= L'Z') {
                out.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
            } else if (ch >= 0x0410 && ch <= 0x042F) {
                out.push_back(static_cast<wchar_t>(ch + 0x20));
            } else {
                out.push_back(ch);
            }
        }
        return out;
    };
    const std::wstring unit = foldUnitLower(m[2].str());
    const bool isGb = (unit == L"gb" || unit == L"go" || unit == L"\u0433\u0431");
    const bool isKb = (unit == L"kb" || unit == L"ko" || unit == L"\u043A\u0431");

    if (hasFraction) {
        std::wstring decStr;
        for (size_t i = 0; i < rawNum.size(); ++i) {
            wchar_t ch = rawNum[i];
            if (iswdigit(static_cast<wint_t>(ch))) {
                decStr.push_back(ch);
            } else if (i == lastSep) {
                decStr.push_back(L'.');
            }
        }
        wchar_t* endPtr = nullptr;
        double dVal = wcstod(decStr.c_str(), &endPtr);
        if (endPtr == decStr.c_str() || dVal < 0.0) {
            return 0;
        }
        if (isGb) dVal *= 1024.0;
        else if (isKb) dVal /= 1024.0;
        if (dVal > 1000000000.0) return 0;
        return static_cast<uint64_t>(dVal);
    }

    std::wstring numStr;
    for (wchar_t ch : rawNum) {
        if (iswdigit(static_cast<wint_t>(ch))) {
            numStr.push_back(ch);
        }
    }
    uint64_t val = 0;
    if (!core::parseBoundedUint64(numStr, 0ULL, 1000000000ULL, val)) {
        return 0;
    }
    if (isGb) {
        return val * 1024ULL;
    }
    if (isKb) {
        return val / 1024ULL;
    }
    return val;
}

bool queryNtfsShrinkMaxMb(uint32_t diskNumber,
                          uint32_t partNumber,
                          uint64_t& outMaxShrinkMb,
                          std::wstring* outError)
{
    outMaxShrinkMb = 0;
    if (outError) outError->clear();

    std::wstringstream ss;
    ss << L"select disk " << diskNumber << L"\n";
    ss << L"online disk noerr\n";
    ss << L"select partition " << partNumber << L"\n";
    ss << L"shrink querymax\n";
    ss << L"exit\n";

    auto res = core::runDiskpartScript(ss.str(), L"vhdbootmgr_shrink_q");
    if (res.exitCode != 0) {
        std::wstring detail = extractProcessDetail(res);
        std::wstring low = core::toLower(detail);
        if (outError) {
            if (core::isWinPeEnvironment() &&
                (low.find(L"service") != std::wstring::npos ||
                 low.find(L"defrag") != std::wstring::npos ||
                 low.find(L"virtual disk service") != std::wstring::npos ||
                 res.exitCode == -2147211240 || res.exitCode == -2147212287)) {
                *outError = L"NTFS shrink is unavailable in WinPE (the Windows Defragmentation service / defragsvc is not running in WinPE). " +
                            detail;
            } else {
                *outError = L"shrink querymax failed (exit " + std::to_wstring(res.exitCode) + L"): " + detail;
            }
        }
        return false;
    }
    outMaxShrinkMb = parseDiskpartShrinkMaxMb(res.stdoutStr);
    if (outMaxShrinkMb == 0 && outError) {
        *outError = L"DiskPart reported 0 MB reclaimable (volume may not be NTFS or unmovable files exist at end of volume).";
    }
    return true;
}

bool shrinkNtfsPartition(uint32_t diskNumber,
                         uint32_t partNumber,
                         uint64_t shrinkMb,
                         std::wstring* outError)
{
    if (outError) outError->clear();
    if (shrinkMb < 16) {
        if (outError) *outError = L"Shrink size must be at least 16 MB.";
        return false;
    }

    auto disks = enumerateDisks();
    const PhysicalDiskInfo* dPtr = findDiskByNumber(disks, diskNumber);
    const PartitionInfo* pPtr = dPtr ? findPartitionByNumber(*dPtr, partNumber) : nullptr;
    if (!dPtr || !pPtr) {
        if (outError) *outError = L"Target partition not found on Disk " + std::to_wstring(diskNumber) + L".";
        return false;
    }
    if (dPtr->isWinPeBootMedia) {
        if (outError) *outError = L"SAFETY BLOCK: Refusing to shrink partitions on the live WinPE boot media disk.";
        return false;
    }
    if (dPtr->isDynamicDisk || pPtr->mbrPartitionType == 0x42) {
        if (outError) *outError = L"SAFETY BLOCK: Refusing to shrink partitions on a Windows Dynamic Disk (LDM).";
        return false;
    }
    {
        auto safety = validatePartitionMutationSafety(*dPtr, *pPtr, L"");
        if (!safety.allowed) {
            if (outError) *outError = L"SAFETY BLOCK: " + safety.blockReason;
            return false;
        }
    }
    if (dPtr->partStyle == PartitionStyle::GPT && IsEqualGUID(pPtr->partitionTypeGuid, MSR_GUID)) {
        if (outError) *outError = L"Microsoft Reserved (MSR) partitions cannot be shrunk.";
        return false;
    }
    if (pPtr->isEsp) {
        if (outError) *outError = L"EFI System Partitions should not be shrunk.";
        return false;
    }
    if (isLinuxOrForeignPartition(*pPtr)) {
        if (outError) *outError = L"Non-Windows / BitLocker partitions cannot be safely shrunk via diskpart.";
        return false;
    }
    const bool isNtfs = (pPtr->fsSig == core::FilesystemSignature::NTFS ||
                         core::equalsIgnoreCase(pPtr->fsLabel, L"NTFS"));
    if (!isNtfs) {
        if (outError) {
            std::wstring detected = pPtr->fsLabel.empty() ? L"Unknown/RAW" : pPtr->fsLabel;
            *outError = L"Only NTFS data volumes can be shrunk via diskpart. Detected filesystem: " + detected + L".";
        }
        return false;
    }
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    if (shrinkMb > (UINT64_MAX - 16ULL * kMiB) / kMiB ||
        pPtr->partitionLength <= (shrinkMb + 16ULL) * kMiB) {
        if (outError) *outError = L"Requested shrink leaves less than 16 MB on Partition " + std::to_wstring(partNumber) + L".";
        return false;
    }

    std::wstringstream ss;
    ss << L"select disk " << diskNumber << L"\n";
    ss << L"online disk noerr\n";
    ss << L"attributes disk clear readonly noerr\n";
    ss << L"select partition " << partNumber << L"\n";
    ss << L"shrink desired=" << shrinkMb << L" minimum=" << shrinkMb << L"\n";
    ss << L"exit\n";

    auto res = core::runDiskpartScript(ss.str(), L"vhdbootmgr_shrink");
    if (res.exitCode != 0) {
        if (outError) {
            *outError = L"diskpart shrink failed (exit " + std::to_wstring(res.exitCode) + L"): " + extractProcessDetail(res);
        }
        return false;
    }
    updateDiskProperties(diskNumber);
    LOG_INFO(L"Shrank Disk " + std::to_wstring(diskNumber) + L" Part " + std::to_wstring(partNumber) +
             L" by " + std::to_wstring(shrinkMb) + L" MB");
    return true;
}

bool queryVolumeExtendMaxMb(uint32_t diskNumber,
                            uint32_t partNumber,
                            uint64_t& outMaxExtendMb,
                            std::wstring* outError)
{
    outMaxExtendMb = 0;
    if (outError) outError->clear();

    auto disks = enumerateDisks();
    const PhysicalDiskInfo* dPtr = findDiskByNumber(disks, diskNumber);
    const PartitionInfo* pPtr = dPtr ? findPartitionByNumber(*dPtr, partNumber) : nullptr;
    if (!dPtr || !pPtr) {
        if (outError) *outError = L"Target partition not found on Disk " + std::to_wstring(diskNumber) + L".";
        return false;
    }
    if (dPtr->isWinPeBootMedia) {
        if (outError) *outError = L"SAFETY BLOCK: Refusing to extend partitions on the live WinPE boot media disk.";
        return false;
    }
    if (dPtr->isDynamicDisk || pPtr->mbrPartitionType == 0x42) {
        if (outError) *outError = L"SAFETY BLOCK: Refusing to extend partitions on a Windows Dynamic Disk (LDM).";
        return false;
    }
    {
        auto safety = validatePartitionMutationSafety(*dPtr, *pPtr, L"");
        if (!safety.allowed) {
            if (outError) *outError = L"SAFETY BLOCK: " + safety.blockReason;
            return false;
        }
    }
    if (dPtr->partStyle == PartitionStyle::GPT && IsEqualGUID(pPtr->partitionTypeGuid, MSR_GUID)) {
        if (outError) *outError = L"Microsoft Reserved (MSR) partitions cannot be extended.";
        return false;
    }
    if (pPtr->isEsp) {
        if (outError) *outError = L"EFI System Partitions should not be extended with this tool.";
        return false;
    }
    if (isLinuxOrForeignPartition(*pPtr)) {
        if (outError) *outError = L"Non-Windows / BitLocker partitions cannot be safely extended via diskpart.";
        return false;
    }
    const bool isNtfs = (pPtr->fsSig == core::FilesystemSignature::NTFS ||
                         core::equalsIgnoreCase(pPtr->fsLabel, L"NTFS"));
    if (!isNtfs) {
        if (outError) {
            std::wstring detected = pPtr->fsLabel.empty() ? L"Unknown/RAW" : pPtr->fsLabel;
            *outError = L"Only NTFS data volumes can be extended via diskpart. "
                        L"Detected filesystem: " + detected + L".";
        }
        return false;
    }

    uint64_t gapBytes = calculateContiguousTrailingGapBytes(*dPtr, partNumber);
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    uint64_t gapMb = gapBytes / kMiB;
    if (gapMb < 16) {
        if (outError) {
            *outError = L"No contiguous unallocated space (>= 16 MB) immediately follows Part " +
                        std::to_wstring(partNumber) +
                        L". Note: diskpart can only extend into unallocated space directly adjacent to the right of a partition.";
        }
        return false;
    }
    outMaxExtendMb = (gapMb > 16) ? (gapMb - 1) : gapMb;
    return true;
}

bool extendPartition(uint32_t diskNumber,
                     uint32_t partNumber,
                     uint64_t extendMb,
                     std::wstring* outError)
{
    if (outError) outError->clear();
    if (extendMb > 0 && extendMb < 16) {
        if (outError) *outError = L"Extend size must be at least 16 MB (or 0 / MAX for 100% of contiguous gap).";
        return false;
    }

    uint64_t maxExtendMb = 0;
    std::wstring qErr;
    if (!queryVolumeExtendMaxMb(diskNumber, partNumber, maxExtendMb, &qErr)) {
        if (outError) *outError = qErr;
        return false;
    }
    if (extendMb > maxExtendMb) {
        if (outError) {
            *outError = L"Requested extend size (" + std::to_wstring(extendMb) +
                        L" MB) exceeds contiguous trailing space (" + std::to_wstring(maxExtendMb) + L" MB).";
        }
        return false;
    }

    uint64_t scriptExtendMb = extendMb;
    if (extendMb == 0) {
        constexpr uint64_t kMbrMaxBytes = 0xFFFFFFFFULL * 512ULL;
        auto disks = enumerateDisks();
        const PhysicalDiskInfo* dPtr = findDiskByNumber(disks, diskNumber);
        if (dPtr && dPtr->partStyle == PartitionStyle::MBR && dPtr->sizeBytes > kMbrMaxBytes) {
            scriptExtendMb = maxExtendMb;
        }
    }

    std::wstring script = buildExtendPartitionScript(diskNumber, partNumber, scriptExtendMb);
    bcd::BcdManager::instance().notifyEspDiskModified(diskNumber);
    auto res = core::runDiskpartScript(script, L"vhdbootmgr_extend");
    if (res.exitCode != 0) {
        if (outError) {
            *outError = L"diskpart extend failed (exit " + std::to_wstring(res.exitCode) + L"): " + extractProcessDetail(res);
        }
        return false;
    }
    updateDiskProperties(diskNumber);
    LOG_INFO(L"Extended Disk " + std::to_wstring(diskNumber) + L" Part " + std::to_wstring(partNumber) +
             (scriptExtendMb == 0 ? L" by 100% of contiguous gap (MAX)" : (L" by " + std::to_wstring(scriptExtendMb) + L" MB")));
    return true;
}

static bool resolvePathVolumeRootOrDisks(const std::wstring& path,
                                         std::wstring& outVolGuid,
                                         wchar_t& outDriveLetter)
{
    return resolvePathToVolumeGuidAndLetter(path, &outVolGuid, &outDriveLetter, nullptr);
}

static bool isDiskHostingActiveVhdForPartition(uint32_t diskNumber,
                                               const PartitionInfo& part,
                                               const std::function<bool(wchar_t, const std::wstring&)>& sameVol,
                                               std::wstring& outBlockReason)
{
    auto sysInfo = core::detectEnvironment();
    if (sysInfo.isInsideVHDX && !sysInfo.currentVHDXPath.empty()) {
        std::wstring vhVol;
        wchar_t vhLtr = 0;
        resolvePathVolumeRootOrDisks(sysInfo.currentVHDXPath, vhVol, vhLtr);
        if (sameVol(vhLtr, vhVol)) {
            outBlockReason = L"[VHDX HOST] This partition hosts the currently booted virtual disk: " + sysInfo.currentVHDXPath;
            return true;
        }
    }

    const uint64_t partStart = part.startingOffset;
    const uint64_t partEnd = (part.partitionLength > 0) ? (partStart + part.partitionLength) : 0;
    bool anyUnresolvedHost = false;

    auto hostMatchesTargetPartition = [&](const std::wstring& rawHost) -> bool {
        std::wstring openPath = normalizeVhdHostOpenPath(rawHost);
        if (openPath.empty()) {
            anyUnresolvedHost = true;
            return false;
        }
        wchar_t rawLtr = (rawHost.size() >= 2 && core::isAsciiDriveLetter(rawHost[0]) && rawHost[1] == L':')
                             ? rawHost[0]
                             : 0;
        if (sameVol(rawLtr, openPath)) {
            return true;
        }
        for (const auto& mp : core::getVolumeMountPaths(rawHost)) {
            wchar_t mpLtr = (!mp.empty() && core::isAsciiDriveLetter(mp[0])) ? mp[0] : 0;
            if (sameVol(mpLtr, openPath)) {
                return true;
            }
        }

        HANDLE hHost = CreateFileW(openPath.c_str(), 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
        if (hHost == INVALID_HANDLE_VALUE) {
            anyUnresolvedHost = true;
            return false;
        }

        std::vector<VolumeDiskExtentSpan> spans;
        bool extOk = getVolumeDiskExtentsWithSpans(hHost, spans);
        CloseHandle(hHost);

        if (!extOk) {
            anyUnresolvedHost = true;
            return false;
        }
        for (const auto& ext : spans) {
            if (ext.diskNumber != diskNumber) continue;
            const uint64_t extStart = ext.startingOffset;
            const uint64_t extEnd = extStart + ext.extentLength;
            if (partEnd > partStart && extEnd > extStart) {
                if (extStart < partEnd && partStart < extEnd) {
                    return true;
                }
            } else if (!part.isEsp && !IsEqualGUID(part.partitionTypeGuid, MSR_GUID)) {
                return true;
            }
        }
        return false;
    };

    auto checkHandleDeps = [&](HANDLE hCand,
                               GET_STORAGE_DEPENDENCY_FLAG flags,
                               const std::wstring& vhdLabel) -> bool {
        std::vector<std::wstring> hosts;
        if (!collectStorageDependencyHostNames(hCand, flags, hosts)) {
            return false;
        }
        for (const auto& hv : hosts) {
            if (hostMatchesTargetPartition(hv)) {
                std::wstring partDesc = (part.currentDriveLetter != 0)
                    ? (L"Partition " + std::wstring(1, static_cast<wchar_t>(towupper(static_cast<wint_t>(part.currentDriveLetter)))) + L":")
                    : (L"Disk " + std::to_wstring(diskNumber) + L" Part " + std::to_wstring(part.partitionNumber));
                outBlockReason = L"[VHDX HOST] " + partDesc + L" hosts an attached virtual disk (" + vhdLabel + L").";
                return true;
            }
        }
        return false;
    };

    core::ErrorModeGuard errMode;
    wchar_t volName[MAX_PATH] = {};
    HANDLE hFindVol = FindFirstVolumeW(volName, ARRAYSIZE(volName));
    if (hFindVol != INVALID_HANDLE_VALUE) {
        do {
            std::wstring trimmed = core::stripTrailingSlashes(volName);
            if (!trimmed.empty()) {
                HANDLE hVol = CreateFileW(trimmed.c_str(), 0,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          nullptr, OPEN_EXISTING, 0, nullptr);
                if (hVol != INVALID_HANDLE_VALUE) {
                    std::wstring label = trimmed;
                    auto mps = core::getVolumeMountPaths(volName);
                    if (!mps.empty()) {
                        label = core::stripTrailingSlashes(mps[0]);
                    }
                    bool matched = checkHandleDeps(hVol, GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES, label);
                    CloseHandle(hVol);
                    if (matched) {
                        FindVolumeClose(hFindVol);
                        return true;
                    }
                }
            }
        } while (FindNextVolumeW(hFindVol, volName, ARRAYSIZE(volName)));
        FindVolumeClose(hFindVol);
    }

    const auto diskDepFlags = static_cast<GET_STORAGE_DEPENDENCY_FLAG>(
        GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES | GET_STORAGE_DEPENDENCY_FLAG_DISK_HANDLE);
    for (uint32_t i = 0; i < 64; ++i) {
        std::wstring diskPath = L"\\\\.\\PhysicalDrive" + std::to_wstring(i);
        HANDLE hDisk = CreateFileW(diskPath.c_str(), 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
        if (hDisk != INVALID_HANDLE_VALUE) {
            bool matched = checkHandleDeps(hDisk, diskDepFlags, L"PhysicalDrive" + std::to_wstring(i));
            CloseHandle(hDisk);
            if (matched) return true;
        }
    }

    if (anyUnresolvedHost && part.currentDriveLetter == 0 &&
        !part.isEsp && !IsEqualGUID(part.partitionTypeGuid, MSR_GUID)) {
        for (uint32_t vhdDisk : collectAllAttachedVhdHostDiskNumbers()) {
            if (vhdDisk == diskNumber) {
                outBlockReason = L"[VHDX HOST] Disk " + std::to_wstring(diskNumber) +
                                 L" hosts an attached virtual disk; modifying unmounted partitions on it is blocked for safety.";
                return true;
            }
        }
    }
    return false;
}

PartitionMutationValidation validatePartitionMutationSafety(
    const PhysicalDiskInfo& disk,
    const PartitionInfo& part,
    const std::wstring& exePath)
{
    PartitionMutationValidation v;
    v.allowed = true;

    auto sameVol = [&](wchar_t letter, const std::wstring& volGuid) -> bool {
        if (letter != 0 && part.currentDriveLetter != 0 &&
            towupper(static_cast<wint_t>(letter)) == towupper(static_cast<wint_t>(part.currentDriveLetter))) {
            return true;
        }
        if (!volGuid.empty() && !part.volumeDevicePath.empty()) {
            std::wstring g1 = core::stripTrailingSlashes(volGuid);
            std::wstring g2 = core::stripTrailingSlashes(part.volumeDevicePath);
            if (_wcsicmp(g1.c_str(), g2.c_str()) == 0) {
                return true;
            }
        }
        return false;
    };

    // Layer 0: Live WinPE boot media & Windows Dynamic Disk (LDM) protection
    if (disk.isWinPeBootMedia) {
        v.allowed = false;
        v.blockReason = L"[WINPE MEDIA] Disk " + std::to_wstring(disk.diskNumber) +
                          L" hosts the live WinPE boot media (boot.wim).";
        return v;
    }
    if (disk.isDynamicDisk || part.mbrPartitionType == 0x42) {
        v.allowed = false;
        v.blockReason = L"[DYNAMIC DISK] Disk " + std::to_wstring(disk.diskNumber) +
                          L" uses Windows Dynamic Disks (LDM); per-partition edits are blocked to protect multi-extent volumes.";
        return v;
    }

    // Layer 1: Active running Windows OS volume
    wchar_t winDir[MAX_PATH] = {};
    if (GetWindowsDirectoryW(winDir, MAX_PATH) >= 2) {
        std::wstring sysVolGuid;
        wchar_t sysLtr = 0;
        resolvePathVolumeRootOrDisks(winDir, sysVolGuid, sysLtr);
        if (sameVol(sysLtr, sysVolGuid)) {
            v.allowed = false;
            v.blockReason = L"[SYSTEM DRIVE] This partition hosts the currently running Windows OS.";
            return v;
        }
    }

    // Layer 2: Active kernel-locked ESP / BCD hive
    if (!part.volumeDevicePath.empty() || part.currentDriveLetter != 0) {
        std::wstring probeBase = !part.volumeDevicePath.empty()
            ? part.volumeDevicePath
            : (std::wstring(1, part.currentDriveLetter) + L":\\");
        probeBase = core::ensureTrailingBackslash(probeBase);
        if (isFileSharingLocked(probeBase + L"EFI\\Microsoft\\Boot\\BCD") ||
            isFileSharingLocked(probeBase + L"Boot\\BCD")) {
            v.allowed = false;
            v.blockReason = L"[SYSTEM BOOT] This partition holds the active kernel-locked BCD boot store.";
            return v;
        }
    }

    // Layer 3: Active pagefile volume
    for (wchar_t pfLtr : getActivePagefileDriveLetters()) {
        if (sameVol(pfLtr, L"")) {
            v.allowed = false;
            v.blockReason = L"[PAGEFILE] This partition hosts an active Windows virtual memory pagefile.";
            return v;
        }
    }

    // Layer 4: Attached VHD/VHDX host volume check
    if (isDiskHostingActiveVhdForPartition(disk.diskNumber, part, sameVol, v.blockReason)) {
        v.allowed = false;
        return v;
    }

    // Layer 5: vhdbootmgr.exe executable volume check
    std::wstring exeTarget = exePath.empty() ? core::getExecutableDirectory() : exePath;
    if (!exeTarget.empty()) {
        std::wstring exeVol;
        wchar_t exeLtr = 0;
        resolvePathVolumeRootOrDisks(exeTarget, exeVol, exeLtr);
        if (sameVol(exeLtr, exeVol)) {
            v.allowed = false;
            v.blockReason = L"[EXECUTABLE HOST] This partition contains the running vhdbootmgr.exe binary.";
            return v;
        }
    }

    // Fallback safety for multi-extent/unmapped volumes on an active System/Boot disk
    if (disk.isSystemOrBoot && part.currentDriveLetter == 0 && part.volumeDevicePath.empty() && !part.isEsp) {
        v.allowed = false;
        v.blockReason = L"[SYSTEM DISK] Unmapped container/volume on active System/Boot Disk " +
                          std::to_wstring(disk.diskNumber) + L" cannot be modified safely.";
        return v;
    }

    // Foreign / Linux / BitLocker warnings
    if (isLinuxOrForeignPartition(part)) {
        v.isForeignOrNonWindows = true;
        v.foreignSignatureLabel = part.fsLabel.empty() ? L"Linux / Non-Windows" : part.fsLabel;
        v.warnings.push_back(L"NON-WINDOWS / LINUX SIGNATURE DETECTED (" + v.foreignSignatureLabel +
                             L") — Proceeding will permanently destroy this foreign OS/encrypted volume!");
    }
    if (part.isEsp) {
        v.warnings.push_back(L"This is an EFI System Partition (may contain Windows or Linux/GRUB bootloaders).");
    }
    if (part.currentDriveLetter != 0) {
        std::error_code ec;
        std::wstring winPath = std::wstring(1, part.currentDriveLetter) + L":\\Windows\\System32\\ntoskrnl.exe";
        if (std::filesystem::is_regular_file(winPath, ec) && !ec) {
            v.warnings.push_back(L"Offline Windows installation detected on " + std::wstring(1, part.currentDriveLetter) + L":\\Windows.");
        }
    }
    return v;
}

static bool authorizeLoadedPartitionMutation(const PhysicalDiskInfo& disk,
                                             const PartitionInfo& part,
                                             const std::wstring& exePath,
                                             const wchar_t* opName,
                                             std::wstring* outError)
{
    auto val = validatePartitionMutationSafety(disk, part, exePath);
    if (!val.allowed) {
        if (outError) *outError = L"SAFETY BLOCK: " + val.blockReason;
        LOG_ERR(std::wstring(opName) + L" blocked: " + val.blockReason);
        return false;
    }

    bcd::BcdManager::instance().notifyEspDiskModified(disk.diskNumber);
    return true;
}

static bool authorizePartitionMutation(uint32_t diskNumber,
                                       uint32_t partNumber,
                                       const std::wstring& exePath,
                                       const wchar_t* opName,
                                       std::wstring* outError)
{
    auto disks = enumerateDisks();
    const PhysicalDiskInfo* dPtr = findDiskByNumber(disks, diskNumber);
    const PartitionInfo* pPtr = dPtr ? findPartitionByNumber(*dPtr, partNumber) : nullptr;
    if (!dPtr || !pPtr) {
        if (outError) *outError = L"Target partition not found on Disk " + std::to_wstring(diskNumber);
        return false;
    }

    return authorizeLoadedPartitionMutation(*dPtr, *pPtr, exePath, opName, outError);
}

bool formatPartitionWithRole(uint32_t diskNumber,
                             uint32_t partNumber,
                             FormatPartitionTarget target,
                             const std::wstring& volumeLabel,
                             bool assignFreeLetterIfNone,
                             wchar_t* outAssignedLetter,
                             const std::wstring& exePath,
                             std::wstring* outError)
{
    if (outAssignedLetter) *outAssignedLetter = 0;
    if (outError) outError->clear();

    auto disks = enumerateDisks();
    const PhysicalDiskInfo* dPtr = findDiskByNumber(disks, diskNumber);
    const PartitionInfo* pPtr = dPtr ? findPartitionByNumber(*dPtr, partNumber) : nullptr;
    if (!dPtr || !pPtr) {
        if (outError) *outError = L"Target partition not found on Disk " + std::to_wstring(diskNumber) + L".";
        return false;
    }
    if (dPtr->partStyle == PartitionStyle::GPT && IsEqualGUID(pPtr->partitionTypeGuid, MSR_GUID)) {
        if (outError) {
            *outError = L"Partition " + std::to_wstring(partNumber) +
                        L" is a Microsoft Reserved (MSR) partition with no filesystem. Delete it with [X] instead of formatting.";
        }
        return false;
    }
    if (target == FormatPartitionTarget::EFI_SYSTEM_FAT32) {
        if (dPtr->partStyle != PartitionStyle::GPT) {
            if (outError) *outError = L"EFI System Partition role requires a GPT disk.";
            return false;
        }
        if (pPtr->partitionLength < 32ULL * 1024 * 1024) {
            if (outError) *outError = L"Partition is too small (< 32 MB) for FAT32 EFI System Partition.";
            return false;
        }
    }

    const bool toEfi = (target == FormatPartitionTarget::EFI_SYSTEM_FAT32);
    const bool isFat32 = (target == FormatPartitionTarget::FAT32_DATA || toEfi);
    const bool isExFat = (target == FormatPartitionTarget::EXFAT_DATA);
    if (isFat32 && pPtr->partitionLength > 32768ULL * 1024ULL * 1024ULL) {
        if (outError) {
            *outError = L"FAT32 format is limited to 32768 MB (32 GB) by Windows/diskpart. "
                        L"Choose NTFS or exFAT, or shrink the partition first.";
        }
        return false;
    }

    if (!authorizeLoadedPartitionMutation(*dPtr, *pPtr, exePath, L"formatPartitionWithRole", outError)) {
        return false;
    }

    const size_t maxLbl = isFat32 ? 11 : (isExFat ? 15 : 32);
    std::wstring cleanLabel = sanitizeVolumeLabel(volumeLabel, toEfi ? L"SYSTEM" : L"Data", maxLbl);
    if (!core::isAnsiCodepageRepresentable(cleanLabel)) {
        if (outError) *outError = L"Volume label contains characters not representable in system ANSI codepage.";
        return false;
    }

    constexpr GUID kBasicDataGuid = {
        0xebd0a0a2, 0xb9e5, 0x4433, { 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 }
    };
    const bool needsTypeReset = (dPtr->partStyle == PartitionStyle::GPT)
        ? (!IsEqualGUID(pPtr->partitionTypeGuid, kBasicDataGuid))
        : (dPtr->partStyle == PartitionStyle::MBR &&
           (isFat32 ? (pPtr->mbrPartitionType != 0x0B && pPtr->mbrPartitionType != 0x0C)
                    : (pPtr->mbrPartitionType != 0x07)));

    wchar_t newLetter = pPtr->currentDriveLetter;
    wchar_t letterToAssign = 0;
    if (!toEfi) {
        if (pPtr->currentDriveLetter != 0) {
            // Preserve existing drive letter across format quick (prevents WinPE automount disable from dropping it)
            letterToAssign = pPtr->currentDriveLetter;
        } else if (assignFreeLetterIfNone) {
            letterToAssign = core::findFreeDriveLetter();
            newLetter = letterToAssign;
        }
    }

    std::wstring script = buildFormatPartitionScript(
        diskNumber, partNumber, dPtr->partStyle, needsTypeReset, target, cleanLabel, letterToAssign);
    auto res = core::runDiskpartScript(script, L"vhdbootmgr_fmtpart");
    if (res.exitCode != 0) {
        if (outError) *outError = L"diskpart format failed (exit " + std::to_wstring(res.exitCode) + L"): " + extractProcessDetail(res);
        return false;
    }
    updateDiskProperties(diskNumber);
    if (letterToAssign != 0) {
        std::wstring root = std::wstring(1, letterToAssign) + L":\\";
        for (int i = 0; i < 6; ++i) {
            if (GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES) {
                break;
            }
            Sleep(200);
        }
    }

    // Re-probe actual disk/volume metadata to verify filesystem & role conversion really took effect
    auto afterDisks = enumerateDisks();
    const PhysicalDiskInfo* afterDisk = findDiskByNumber(afterDisks, diskNumber);
    const PartitionInfo* afterPart = afterDisk ? findPartitionByNumber(*afterDisk, partNumber) : nullptr;
    if (afterPart) {
        if (toEfi && !afterPart->isEsp) {
            if (outError) *outError = L"Format ran, but partition did not transition to GPT EFI System Partition.";
            return false;
        }
        if (!toEfi && afterPart->isEsp) {
            if (outError) *outError = L"Format ran, but partition retained GPT EFI System Partition type ID.";
            return false;
        }
        const core::FilesystemSignature wantSig = isFat32
            ? core::FilesystemSignature::FAT32
            : (isExFat ? core::FilesystemSignature::EXFAT : core::FilesystemSignature::NTFS);
        if (afterPart->fsSig != core::FilesystemSignature::UNKNOWN && afterPart->fsSig != wantSig) {
            if (outError) {
                *outError = L"Diskpart exited 0, but volume still reports filesystem '" +
                            afterPart->fsLabel + L"' instead of requested format.";
            }
            return false;
        }
        if (afterPart->currentDriveLetter != 0) {
            newLetter = afterPart->currentDriveLetter;
        }
    }
    if (!toEfi && outAssignedLetter) {
        *outAssignedLetter = newLetter;
    }

    LOG_INFO(L"Formatted Disk " + std::to_wstring(diskNumber) + L" Part " + std::to_wstring(partNumber) +
             (toEfi ? L" (EFI FAT32)" : (isFat32 ? L" (FAT32 Data)" : (isExFat ? L" (exFAT Data)" : L" (NTFS Data)"))));
    return true;
}

bool deleteSinglePartition(uint32_t diskNumber,
                           uint32_t partNumber,
                           const std::wstring& exePath,
                           std::wstring* outError)
{
    if (outError) outError->clear();
    if (!authorizePartitionMutation(diskNumber, partNumber, exePath, L"deleteSinglePartition", outError)) {
        return false;
    }

    std::wstringstream ss;
    ss << L"select disk " << diskNumber << L"\n";
    ss << L"online disk noerr\n";
    ss << L"attributes disk clear readonly noerr\n";
    ss << L"select partition " << partNumber << L"\n";
    ss << L"delete partition override\n";
    ss << L"exit\n";

    auto res = core::runDiskpartScript(ss.str(), L"vhdbootmgr_delpart");
    if (res.exitCode != 0) {
        if (outError) *outError = L"diskpart delete failed (exit " + std::to_wstring(res.exitCode) + L"): " + extractProcessDetail(res);
        return false;
    }
    updateDiskProperties(diskNumber);
    LOG_INFO(L"Deleted Disk " + std::to_wstring(diskNumber) + L" Part " + std::to_wstring(partNumber));
    return true;
}

bool deleteEmptyMbrExtendedContainer(uint32_t diskNumber,
                                       uint64_t extendedStartOffset,
                                       const std::wstring& exePath,
                                       std::wstring* outError)
{
    if (outError) outError->clear();
    auto disks = enumerateDisks();
    const PhysicalDiskInfo* dPtr = findDiskByNumber(disks, diskNumber);
    if (!dPtr) {
        if (outError) *outError = L"Target Disk " + std::to_wstring(diskNumber) + L" not found.";
        return false;
    }
    if (dPtr->partStyle != PartitionStyle::MBR) {
        if (outError) *outError = L"Extended containers only exist on MBR disks.";
        return false;
    }
    if (dPtr->isWinPeBootMedia) {
        if (outError) *outError = L"SAFETY BLOCK: Refusing to edit partitions on the live WinPE boot media disk.";
        return false;
    }
    if (dPtr->isDynamicDisk) {
        if (outError) *outError = L"SAFETY BLOCK: Dynamic Disk (LDM) modifications are blocked.";
        return false;
    }
    if (dPtr->isSystemOrBoot) {
        if (outError) *outError = L"SAFETY BLOCK: Refusing to delete an Extended container on an active System/Boot disk.";
        return false;
    }
    std::wstring exeTarget = exePath.empty() ? core::getExecutableDirectory() : exePath;
    if (!exeTarget.empty()) {
        auto exeDisks = getPhysicalDiskNumbersForPath(exeTarget);
        if (std::find(exeDisks.begin(), exeDisks.end(), diskNumber) != exeDisks.end()) {
            if (outError) *outError = L"SAFETY BLOCK: Disk hosts the running vhdbootmgr.exe executable.";
            return false;
        }
    }

    const MbrExtendedContainer* targetExt = nullptr;
    for (const auto& ext : dPtr->mbrExtendedContainers) {
        if (ext.startingOffset == extendedStartOffset) {
            targetExt = &ext;
            break;
        }
    }
    if (!targetExt || targetExt->partitionNumber == 0) {
        if (outError) *outError = L"Empty MBR Extended partition container not found on Disk " + std::to_wstring(diskNumber) + L".";
        return false;
    }

    for (const auto& p : dPtr->partitions) {
        if (p.partitionLength == 0) continue;
        uint64_t pEnd = p.startingOffset + p.partitionLength;
        if (p.startingOffset >= targetExt->startingOffset &&
            pEnd <= targetExt->startingOffset + targetExt->partitionLength) {
            if (outError) {
                *outError = L"Extended container still contains logical partition " + std::to_wstring(p.partitionNumber) +
                            L". Delete logical partitions inside it first.";
            }
            return false;
        }
    }

    std::wstringstream ss;
    ss << L"select disk " << diskNumber << L"\n";
    ss << L"online disk noerr\n";
    ss << L"attributes disk clear readonly noerr\n";
    ss << L"select partition " << targetExt->partitionNumber << L"\n";
    ss << L"delete partition\n";
    ss << L"exit\n";

    auto res = core::runDiskpartScript(ss.str(), L"vhdbootmgr_delext");
    if (res.exitCode != 0) {
        if (outError) {
            *outError = L"diskpart failed deleting empty Extended container (exit " +
                        std::to_wstring(res.exitCode) + L"): " + extractProcessDetail(res);
        }
        return false;
    }
    updateDiskProperties(diskNumber);
    LOG_INFO(L"Deleted empty MBR Extended container (Part " + std::to_wstring(targetExt->partitionNumber) +
             L") on Disk " + std::to_wstring(diskNumber));
    return true;
}

bool assignPartitionDriveLetter(uint32_t diskNumber,
                                uint32_t partNumber,
                                wchar_t newLetter,
                                const std::wstring& exePath,
                                std::wstring* outError)
{
    if (outError) outError->clear();
    if (!core::isAsciiDriveLetter(newLetter)) {
        if (outError) *outError = L"Invalid drive letter requested.";
        return false;
    }
    wchar_t upNew = static_cast<wchar_t>(towupper(static_cast<wint_t>(newLetter)));

    auto disks = enumerateDisks();
    const PhysicalDiskInfo* dPtr = findDiskByNumber(disks, diskNumber);
    const PartitionInfo* pPtr = dPtr ? findPartitionByNumber(*dPtr, partNumber) : nullptr;
    if (!dPtr || !pPtr) {
        if (outError) *outError = L"Target partition not found on Disk " + std::to_wstring(diskNumber) + L".";
        return false;
    }
    if (dPtr->partStyle == PartitionStyle::GPT && IsEqualGUID(pPtr->partitionTypeGuid, MSR_GUID)) {
        if (outError) *outError = L"Microsoft Reserved (MSR) partitions do not host a volume and cannot take a drive letter.";
        return false;
    }
    if (pPtr->currentDriveLetter != 0 &&
        static_cast<wchar_t>(towupper(static_cast<wint_t>(pPtr->currentDriveLetter))) == upNew) {
        return true;
    }
    if (!authorizeLoadedPartitionMutation(*dPtr, *pPtr, exePath, L"assignPartitionDriveLetter", outError)) {
        return false;
    }

    // Verify newLetter is not already mapped in Windows or DosDevices (including SUBST)
    DWORD mask = GetLogicalDrives();
    int bit = upNew - L'A';
    wchar_t drvColon[3] = { upNew, L':', L'\0' };
    if ((bit >= 0 && bit < 26 && (mask & (1u << bit)) != 0) ||
        !core::queryDosDeviceDynamic(drvColon).empty()) {
        if (outError) *outError = L"Drive letter " + std::wstring(1, upNew) + L": is already in use.";
        return false;
    }

    std::wstring script = buildDriveLetterScript(diskNumber, partNumber, pPtr->currentDriveLetter, upNew);
    auto res = core::runDiskpartScript(script, L"vhdbootmgr_setltr");
    if (res.exitCode != 0) {
        if (outError) *outError = L"diskpart assign letter failed (exit " + std::to_wstring(res.exitCode) + L"): " + extractProcessDetail(res);
        return false;
    }
    updateDiskProperties(diskNumber);
    std::wstring root = std::wstring(1, upNew) + L":\\";
    for (int i = 0; i < 5; ++i) {
        if (GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES) break;
        Sleep(150);
    }
    LOG_INFO(L"Assigned drive letter " + std::wstring(1, upNew) + L": to Disk " +
             std::to_wstring(diskNumber) + L" Part " + std::to_wstring(partNumber));
    return true;
}

bool removePartitionDriveLetter(uint32_t diskNumber,
                                uint32_t partNumber,
                                const std::wstring& exePath,
                                std::wstring* outError)
{
    if (outError) outError->clear();
    auto disks = enumerateDisks();
    const PhysicalDiskInfo* dPtr = findDiskByNumber(disks, diskNumber);
    const PartitionInfo* pPtr = dPtr ? findPartitionByNumber(*dPtr, partNumber) : nullptr;
    if (!dPtr || !pPtr) {
        if (outError) *outError = L"Target partition not found on Disk " + std::to_wstring(diskNumber) + L".";
        return false;
    }
    if (pPtr->currentDriveLetter == 0) {
        return true;
    }
    if (!authorizeLoadedPartitionMutation(*dPtr, *pPtr, exePath, L"removePartitionDriveLetter", outError)) {
        return false;
    }

    std::wstring script = buildDriveLetterScript(diskNumber, partNumber, pPtr->currentDriveLetter, 0);
    auto res = core::runDiskpartScript(script, L"vhdbootmgr_rmltr");
    if (res.exitCode != 0) {
        if (outError) *outError = L"diskpart remove letter failed (exit " + std::to_wstring(res.exitCode) + L"): " + extractProcessDetail(res);
        return false;
    }
    updateDiskProperties(diskNumber);
    LOG_INFO(L"Removed drive letter " + std::wstring(1, pPtr->currentDriveLetter) + L": from Disk " +
             std::to_wstring(diskNumber) + L" Part " + std::to_wstring(partNumber));
    return true;
}

std::wstring buildExtendContiguityHint(const PhysicalDiskInfo& disk, uint32_t attemptedPartNumber) {
    std::vector<PartitionInfo> sorted = disk.partitions;
    std::sort(sorted.begin(), sorted.end(), [](const PartitionInfo& a, const PartitionInfo& b) {
        return a.startingOffset < b.startingOffset;
    });

    uint32_t blockingRightPart = 0;
    for (size_t i = 0; i < sorted.size(); ++i) {
        if (sorted[i].partitionNumber == attemptedPartNumber && i + 1 < sorted.size()) {
            blockingRightPart = sorted[i + 1].partitionNumber;
            break;
        }
    }

    std::wstring base = (blockingRightPart != 0)
        ? (L"Basic disks cannot extend Part " + std::to_wstring(attemptedPartNumber) +
           L" across Part " + std::to_wstring(blockingRightPart) +
           L" without converting to Dynamic Disk.")
        : L"Basic disks cannot extend across another partition without converting to Dynamic Disk.";

    auto gaps = calculateUnallocatedGaps(disk.sizeBytes, disk.partStyle, disk.partitions, 16ULL * 1024 * 1024, disk.mbrExtendedContainers);
    if (gaps.empty()) {
        return base + L" No unallocated gap >= 16 MB exists on Disk " + std::to_wstring(disk.diskNumber) + L".";
    }

    for (const auto& g : gaps) {
        const PartitionInfo* leftPart = nullptr;
        for (const auto& p : sorted) {
            if (p.partitionLength == 0) continue;
            uint64_t endOff = p.startingOffset + p.partitionLength;
            if (endOff <= g.startingOffset) {
                leftPart = &p;
            }
        }
        if (leftPart && leftPart->partitionNumber != attemptedPartNumber) {
            return base + L" Part " + std::to_wstring(leftPart->partitionNumber) +
                   L" sits directly left of the " + core::formatBytes(g.lengthBytes) +
                   L" unallocated gap and can be extended into it.";
        }
    }
    return base + L" Unallocated space sits before Part 1 (no partition lies directly to its left).";
}

namespace {

int findMatchingPartIndex(const std::vector<PartitionInfo>& parts,
                          const GUID& targetId,
                          uint64_t targetStartOffset) {
    const GUID zeroGuid{};
    if (!IsEqualGUID(targetId, zeroGuid)) {
        for (size_t i = 0; i < parts.size(); ++i) {
            if (IsEqualGUID(parts[i].partitionId, targetId)) {
                return static_cast<int>(i);
            }
        }
    }
    for (size_t i = 0; i < parts.size(); ++i) {
        if (parts[i].startingOffset == targetStartOffset) {
            return static_cast<int>(i);
        }
    }
    constexpr uint64_t kAlignTol = 1048576ULL;
    int bestIdx = -1;
    uint64_t bestDiff = UINT64_MAX;
    for (size_t i = 0; i < parts.size(); ++i) {
        uint64_t diff = (parts[i].startingOffset >= targetStartOffset)
            ? (parts[i].startingOffset - targetStartOffset)
            : (targetStartOffset - parts[i].startingOffset);
        if (diff <= kAlignTol && diff < bestDiff) {
            bestDiff = diff;
            bestIdx = static_cast<int>(i);
        }
    }
    return bestIdx;
}

int findMatchingGapIndex(const std::vector<DiskGapInfo>& gaps, uint64_t targetStartOffset) {
    constexpr uint64_t kAlignTol = 1048576ULL;
    int bestIdx = -1;
    uint64_t bestDiff = UINT64_MAX;
    for (size_t i = 0; i < gaps.size(); ++i) {
        uint64_t diff = (gaps[i].startingOffset >= targetStartOffset)
            ? (gaps[i].startingOffset - targetStartOffset)
            : (targetStartOffset - gaps[i].startingOffset);
        if (diff <= kAlignTol && diff < bestDiff) {
            bestDiff = diff;
            bestIdx = static_cast<int>(i);
        }
        if (targetStartOffset >= gaps[i].startingOffset &&
            targetStartOffset < gaps[i].startingOffset + gaps[i].lengthBytes) {
            return static_cast<int>(i);
        }
    }
    return bestIdx;
}

void sortAndRenumberSimulated(PhysicalDiskInfo& disk, bool renumber) {
    std::sort(disk.partitions.begin(), disk.partitions.end(), [](const PartitionInfo& a, const PartitionInfo& b) {
        return a.startingOffset < b.startingOffset;
    });
    if (renumber) {
        for (size_t i = 0; i < disk.partitions.size(); ++i) {
            disk.partitions[i].partitionNumber = static_cast<uint32_t>(i + 1);
        }
    }
}

} // namespace

SimulatedDiskState simulatePartitionPlan(const PhysicalDiskInfo& baseDisk, const PartitionPlan& plan) {
    SimulatedDiskState state;
    state.projectedDisk = baseDisk;
    constexpr uint64_t kAlign = 1048576ULL;
    constexpr GUID kBasicDataGuid = {
        0xebd0a0a2, 0xb9e5, 0x4433, { 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 }
    };

    sortAndRenumberSimulated(state.projectedDisk, false);
    state.remainingGaps = calculateUnallocatedGaps(
        state.projectedDisk.sizeBytes, state.projectedDisk.partStyle, state.projectedDisk.partitions,
        16ULL * kAlign, state.projectedDisk.mbrExtendedContainers);

    for (size_t idx = 0; idx < plan.steps.size(); ++idx) {
        const auto& op = plan.steps[idx];
        auto failStep = [&](const std::wstring& msg, const std::wstring& hint = L"") {
            state.valid = false;
            state.errorMessage = L"Plan Step " + std::to_wstring(idx + 1) + L" invalid: " + msg;
            state.contiguityHint = hint;
            return state;
        };

        if (state.projectedDisk.partStyle == PartitionStyle::RAW) {
            return failStep(L"Disk has no GPT/MBR partition table.");
        }
        if (state.projectedDisk.isDynamicDisk) {
            return failStep(L"Dynamic Disks (LDM) cannot be modified with Basic-disk partition plans.");
        }

        if (op.type == PlannedOpType::CREATE_IN_GAP) {
            if (state.projectedDisk.partStyle != PartitionStyle::GPT &&
                (op.createRole == CustomPartRole::EFI_FAT32 || op.createRole == CustomPartRole::MSR_RESERVED)) {
                return failStep(L"EFI and MSR partitions require a GPT disk.");
            }
            int gIdx = findMatchingGapIndex(state.remainingGaps, op.targetStartOffset);
            if (gIdx < 0) {
                return failStep(L"Selected unallocated gap is no longer available after earlier queued steps.");
            }
            const auto& gap = state.remainingGaps[static_cast<size_t>(gIdx)];
            bool insideExtended = false;
            if (state.projectedDisk.partStyle == PartitionStyle::MBR) {
                for (const auto& ext : state.projectedDisk.mbrExtendedContainers) {
                    if (gap.startingOffset >= ext.startingOffset &&
                        gap.startingOffset + gap.lengthBytes <= ext.startingOffset + ext.partitionLength) {
                        insideExtended = true;
                        break;
                    }
                }
            }
            if (state.projectedDisk.partStyle == PartitionStyle::MBR &&
                !insideExtended &&
                state.projectedDisk.mbrPrimarySlotCount >= 4) {
                return failStep(L"MBR Basic disks support at most 4 primary partitions (only gaps inside an Extended container accept Logical volumes).");
            }
            uint64_t alignedOff = ((gap.startingOffset + kAlign - 1ULL) / kAlign) * kAlign;
            uint64_t gapEnd = gap.startingOffset + gap.lengthBytes;
            if (alignedOff >= gapEnd || (gapEnd - alignedOff) < (16ULL * kAlign)) {
                return failStep(L"Unallocated gap is smaller than 16 MB after 1 MiB alignment.");
            }
            uint64_t availBytes = gapEnd - alignedOff;
            uint64_t newLenBytes = op.claimMaxGap ? availBytes : (op.sizeMb * kAlign);
            if (op.createRole == CustomPartRole::MSR_RESERVED && !op.claimMaxGap && newLenBytes < 16ULL * kAlign) {
                newLenBytes = 16ULL * kAlign;
            }
            uint64_t minReqBytes = (op.createRole == CustomPartRole::EFI_FAT32) ? (32ULL * kAlign) : (16ULL * kAlign);
            if (newLenBytes < minReqBytes || newLenBytes > availBytes) {
                return failStep(L"Requested size exceeds contiguous gap (" + std::to_wstring(availBytes / kAlign) + L" MB available).");
            }
            const bool isFat32Create = (op.createRole == CustomPartRole::EFI_FAT32 ||
                                        op.createRole == CustomPartRole::BASIC_DATA_FAT32);
            if (isFat32Create && newLenBytes > 32768ULL * kAlign) {
                return failStep(L"FAT32 partitions are limited to 32768 MB (32 GB) by Windows/diskpart.");
            }

            PartitionInfo np;
            np.startingOffset = alignedOff;
            np.partitionLength = newLenBytes;
            np.partitionId = { 0x77770000U + static_cast<uint32_t>(idx), 0x1234, 0x5678,
                               { 0x90, 0xAB, 0xCD, 0xEF, 0x01, 0x02, 0x03, static_cast<BYTE>(idx & 0xFF) } };
            np.volumeDevicePath = L"[PLANNED]";
            np.isEsp = (op.createRole == CustomPartRole::EFI_FAT32);
            np.isLogical = insideExtended;
            if (op.createRole == CustomPartRole::EFI_FAT32) {
                np.partitionTypeGuid = ESP_GUID;
                np.fsSig = core::FilesystemSignature::FAT32;
                np.fsLabel = L"FAT32";
            } else if (op.createRole == CustomPartRole::MSR_RESERVED) {
                np.partitionTypeGuid = MSR_GUID;
                np.fsLabel = L"MSR";
            } else {
                np.partitionTypeGuid = kBasicDataGuid;
                np.fsSig = (op.createRole == CustomPartRole::BASIC_DATA_FAT32)
                    ? core::FilesystemSignature::FAT32
                    : ((op.createRole == CustomPartRole::BASIC_DATA_EXFAT)
                           ? core::FilesystemSignature::EXFAT
                           : core::FilesystemSignature::NTFS);
                np.fsLabel = (op.createRole == CustomPartRole::BASIC_DATA_FAT32)
                    ? L"FAT32"
                    : ((op.createRole == CustomPartRole::BASIC_DATA_EXFAT) ? L"exFAT" : L"NTFS");
            }
            state.projectedDisk.partitions.push_back(std::move(np));
            if (state.projectedDisk.partStyle == PartitionStyle::MBR && !insideExtended) {
                ++state.projectedDisk.mbrPrimarySlotCount;
            }
            sortAndRenumberSimulated(state.projectedDisk, true);
        } else {
            int pIdx = findMatchingPartIndex(state.projectedDisk.partitions, op.targetPartitionId, op.targetStartOffset);
            if (pIdx < 0) {
                return failStep(L"Target Part " + std::to_wstring(op.displayPartNumber) + L" no longer exists after earlier queued steps.");
            }
            auto& tp = state.projectedDisk.partitions[static_cast<size_t>(pIdx)];
            const bool isMsr = (state.projectedDisk.partStyle == PartitionStyle::GPT && IsEqualGUID(tp.partitionTypeGuid, MSR_GUID));

            if (op.type == PlannedOpType::SHRINK_NTFS) {
                const bool isNtfs = (tp.fsSig == core::FilesystemSignature::NTFS ||
                                     core::equalsIgnoreCase(tp.fsLabel, L"NTFS"));
                if (isMsr || tp.isEsp || isLinuxOrForeignPartition(tp) || !isNtfs) {
                    return failStep(L"Only NTFS partitions can be shrunk.");
                }
                uint64_t shrinkBytes = op.sizeMb * kAlign;
                if (shrinkBytes < 16ULL * kAlign || tp.partitionLength <= shrinkBytes + 16ULL * kAlign) {
                    return failStep(L"Shrink size leaves less than 16 MB in Partition " + std::to_wstring(tp.partitionNumber) + L".");
                }
                tp.partitionLength -= shrinkBytes;
            } else if (op.type == PlannedOpType::EXTEND_NTFS) {
                if (isMsr || tp.isEsp || isLinuxOrForeignPartition(tp)) {
                    return failStep(L"Target partition cannot be extended.");
                }
                const bool isNtfs = (tp.fsSig == core::FilesystemSignature::NTFS ||
                                     core::equalsIgnoreCase(tp.fsLabel, L"NTFS"));
                if (!isNtfs) {
                    return failStep(L"Only NTFS Basic partitions can be extended.");
                }
                uint64_t trailBytes = calculateContiguousTrailingGapBytes(state.projectedDisk, tp.partitionNumber);
                if (trailBytes < 16ULL * kAlign) {
                    std::wstring hint = buildExtendContiguityHint(state.projectedDisk, tp.partitionNumber);
                    return failStep(L"Part " + std::to_wstring(tp.partitionNumber) + L" has no contiguous free space >= 16 MB to its right.", hint);
                }
                uint64_t trailMb = trailBytes / kAlign;
                uint64_t maxExtMb = (trailMb > 16) ? (trailMb - 1) : trailMb;
                uint64_t addBytes = op.claimMaxGap ? trailBytes : (op.sizeMb * kAlign);
                if (op.claimMaxGap ? (addBytes < 16ULL * kAlign) : (op.sizeMb < 16 || op.sizeMb > maxExtMb)) {
                    return failStep(L"Extend size exceeds safe contiguous trailing gap limit (" +
                                    std::to_wstring(maxExtMb) + L" MB).");
                }
                tp.partitionLength += addBytes;
            } else if (op.type == PlannedOpType::FORMAT_PART) {
                if (isMsr) {
                    return failStep(L"Microsoft Reserved (MSR) partitions cannot be formatted; use Delete instead.");
                }
                const bool toEfi = (op.formatTarget == FormatPartitionTarget::EFI_SYSTEM_FAT32);
                const bool toFat32 = (toEfi || op.formatTarget == FormatPartitionTarget::FAT32_DATA);
                if (toEfi && state.projectedDisk.partStyle != PartitionStyle::GPT) {
                    return failStep(L"EFI System Partition role requires GPT.");
                }
                if (toEfi && tp.partitionLength < 32ULL * kAlign) {
                    return failStep(L"Partition must be at least 32 MB for FAT32 EFI System Partition.");
                }
                if (toFat32 && tp.partitionLength > 32768ULL * kAlign) {
                    return failStep(L"FAT32 format is limited to 32768 MB (32 GB) by Windows/diskpart.");
                }
                tp.isEsp = toEfi;
                if (state.projectedDisk.partStyle == PartitionStyle::GPT) {
                    tp.partitionTypeGuid = toEfi ? ESP_GUID : kBasicDataGuid;
                } else if (state.projectedDisk.partStyle == PartitionStyle::MBR) {
                    tp.mbrPartitionType = toFat32 ? 0x0C : 0x07;
                }
                if (toEfi) {
                    tp.currentDriveLetter = 0;
                    tp.fsSig = core::FilesystemSignature::FAT32;
                    tp.fsLabel = L"FAT32";
                } else if (op.formatTarget == FormatPartitionTarget::FAT32_DATA) {
                    tp.fsSig = core::FilesystemSignature::FAT32;
                    tp.fsLabel = L"FAT32";
                } else if (op.formatTarget == FormatPartitionTarget::EXFAT_DATA) {
                    tp.fsSig = core::FilesystemSignature::EXFAT;
                    tp.fsLabel = L"exFAT";
                } else {
                    tp.fsSig = core::FilesystemSignature::NTFS;
                    tp.fsLabel = L"NTFS";
                }
            } else if (op.type == PlannedOpType::DELETE_PART) {
                if (state.projectedDisk.partStyle == PartitionStyle::MBR && !tp.isLogical &&
                    state.projectedDisk.mbrPrimarySlotCount > 0) {
                    --state.projectedDisk.mbrPrimarySlotCount;
                }
                state.projectedDisk.partitions.erase(state.projectedDisk.partitions.begin() + pIdx);
                sortAndRenumberSimulated(state.projectedDisk, true);
            }
        }

        state.remainingGaps = calculateUnallocatedGaps(
            state.projectedDisk.sizeBytes, state.projectedDisk.partStyle, state.projectedDisk.partitions,
            16ULL * kAlign, state.projectedDisk.mbrExtendedContainers);
    }

    state.valid = true;
    return state;
}

PartitionPlanExecResult executePartitionPlan(const PartitionPlan& plan, const std::wstring& exePath) {
    PartitionPlanExecResult result;
    if (plan.steps.empty()) {
        result.errorMessage = L"Plan contains no operations.";
        return result;
    }

    auto initialDisks = enumerateDisks();
    const PhysicalDiskInfo* initDisk = findDiskByNumber(initialDisks, plan.diskNumber);
    if (!initDisk) {
        result.errorMessage = L"Disk " + std::to_wstring(plan.diskNumber) + L" is no longer present.";
        return result;
    }

    if (initDisk->isDynamicDisk) {
        result.errorMessage = L"Safety Block: Disk " + std::to_wstring(plan.diskNumber) +
                              L" is a Windows Dynamic Disk (LDM). Basic-disk partition edits are blocked.";
        return result;
    }
    SimulatedDiskState simCheck = simulatePartitionPlan(*initDisk, plan);
    if (!simCheck.valid) {
        result.errorMessage = simCheck.errorMessage +
                              (simCheck.contiguityHint.empty() ? L"" : (L"\n" + simCheck.contiguityHint));
        return result;
    }

    // Up-front 5-layer safety validation on every existing real partition referenced by mutating ops
    for (size_t idx = 0; idx < plan.steps.size(); ++idx) {
        const auto& op = plan.steps[idx];
        if (op.type == PlannedOpType::CREATE_IN_GAP) continue;
        int realIdx = findMatchingPartIndex(initDisk->partitions, op.targetPartitionId, op.targetStartOffset);
        if (realIdx >= 0) {
            auto val = validatePartitionMutationSafety(*initDisk, initDisk->partitions[static_cast<size_t>(realIdx)], exePath);
            if (!val.allowed) {
                result.errorMessage = L"Safety Block on Step " + std::to_wstring(idx + 1) + L": " + val.blockReason;
                return result;
            }
        }
    }

    auto formatReport = [&](size_t failIdx, const std::wstring& stepErr) {
        std::wstringstream msg;
        msg << L"Plan halted at Step " << (failIdx + 1) << L" of " << plan.steps.size() << L": " << stepErr << L"\n\n";
        if (failIdx > 0) {
            msg << L"Succeeded Steps:\n";
            for (size_t s = 0; s < failIdx; ++s) {
                msg << L"  [OK] " << (s + 1) << L". " << plan.steps[s].summaryText << L"\n";
            }
        }
        msg << L"Failed Step:\n  [X] " << (failIdx + 1) << L". " << plan.steps[failIdx].summaryText << L"\n";
        if (failIdx + 1 < plan.steps.size()) {
            msg << L"Skipped Steps (Unchanged):\n";
            for (size_t k = failIdx + 1; k < plan.steps.size(); ++k) {
                msg << L"  [-] " << (k + 1) << L". " << plan.steps[k].summaryText << L"\n";
            }
        }
        return msg.str();
    };

    for (size_t idx = 0; idx < plan.steps.size(); ++idx) {
        const auto& op = plan.steps[idx];
        auto liveDisks = enumerateDisks();
        const PhysicalDiskInfo* liveDisk = findDiskByNumber(liveDisks, plan.diskNumber);
        if (!liveDisk) {
            result.failedStepIndex = idx;
            result.completedSteps = idx;
            result.errorMessage = formatReport(idx, L"Disk " + std::to_wstring(plan.diskNumber) + L" disconnected.");
            return result;
        }

        bool stepOk = false;
        std::wstring stepErr;

        if (op.type == PlannedOpType::CREATE_IN_GAP) {
            auto liveGaps = calculateUnallocatedGaps(
                liveDisk->sizeBytes, liveDisk->partStyle, liveDisk->partitions,
                16ULL * 1024 * 1024, liveDisk->mbrExtendedContainers);
            int gIdx = findMatchingGapIndex(liveGaps, op.targetStartOffset);
            if (gIdx < 0) {
                stepErr = L"Target unallocated gap no longer found on live disk.";
            } else {
                const auto& lg = liveGaps[static_cast<size_t>(gIdx)];
                wchar_t newLtr = 0;
                stepOk = createPartitionInGap(
                    plan.diskNumber, liveDisk->partStyle, op.createRole,
                    lg.startingOffset, lg.lengthBytes,
                    op.claimMaxGap ? 0ULL : op.sizeMb,
                    op.volumeLabel, &newLtr, &stepErr);
                if (stepOk) {
                    result.stepLogs.push_back(L"[OK] " + op.summaryText +
                                              (newLtr ? (L" (" + std::wstring(1, newLtr) + L":)") : L""));
                }
            }
        } else {
            int pIdx = findMatchingPartIndex(liveDisk->partitions, op.targetPartitionId, op.targetStartOffset);
            if (pIdx < 0) {
                stepErr = L"Could not relocate target partition by offset/GUID on live disk.";
            } else {
                const auto& lp = liveDisk->partitions[static_cast<size_t>(pIdx)];
                uint32_t livePartNum = lp.partitionNumber;
                if (op.type == PlannedOpType::SHRINK_NTFS) {
                    stepOk = shrinkNtfsPartition(plan.diskNumber, livePartNum, op.sizeMb, &stepErr);
                } else if (op.type == PlannedOpType::EXTEND_NTFS) {
                    stepOk = extendPartition(plan.diskNumber, livePartNum, op.claimMaxGap ? 0ULL : op.sizeMb, &stepErr);
                } else if (op.type == PlannedOpType::FORMAT_PART) {
                    wchar_t fmtLtr = 0;
                    stepOk = formatPartitionWithRole(
                        plan.diskNumber, livePartNum, op.formatTarget, op.volumeLabel,
                        true, &fmtLtr, exePath, &stepErr);
                } else if (op.type == PlannedOpType::DELETE_PART) {
                    stepOk = deleteSinglePartition(plan.diskNumber, livePartNum, exePath, &stepErr);
                }
                if (stepOk) {
                    result.stepLogs.push_back(L"[OK] " + op.summaryText + L" (live Part " + std::to_wstring(livePartNum) + L")");
                }
            }
        }

        if (!stepOk) {
            result.success = false;
            result.completedSteps = idx;
            result.failedStepIndex = idx;
            result.errorMessage = formatReport(idx, stepErr.empty() ? L"Unknown diskpart failure." : stepErr);
            return result;
        }
    }

    result.success = true;
    result.completedSteps = plan.steps.size();
    return result;
}

bool isManageBdeAvailable() {
    return !core::probeSystemToolPath(L"manage-bde.exe").empty();
}

bool isValidBitLockerRecoveryPassword(const std::wstring& recoveryPassword) {
    std::wstring trimmed = core::trim(recoveryPassword);
    if (trimmed.empty()) return false;
    size_t digits = 0;
    for (wchar_t ch : trimmed) {
        if (ch >= L'0' && ch <= L'9') {
            ++digits;
        } else if (ch != L'-' && ch != L' ') {
            return false;
        }
    }
    return digits == 48;
}

bool unlockBitLockerPartition(uint32_t diskNumber,
                                uint32_t partNumber,
                                wchar_t existingDriveLetter,
                                const std::wstring& volumeDevicePath,
                                const std::wstring& recoveryPassword,
                                wchar_t* outAssignedLetter,
                                std::wstring* outError)
{
    if (outAssignedLetter) *outAssignedLetter = existingDriveLetter;
    if (outError) outError->clear();

    if (!isManageBdeAvailable()) {
        if (outError) *outError = L"manage-bde.exe is not present in System32 (stripped WinPE without BitLocker support).";
        return false;
    }

    // Validate raw key first before canonicalizing digits into hyphenated 6-digit blocks.
    if (!isValidBitLockerRecoveryPassword(recoveryPassword)) {
        if (outError) *outError = L"Invalid BitLocker recovery key format (expected 48 digits).";
        return false;
    }
    std::wstring cleanKey;
    size_t digitCount = 0;
    for (wchar_t ch : recoveryPassword) {
        if (ch >= L'0' && ch <= L'9') {
            if (digitCount > 0 && (digitCount % 6) == 0) {
                cleanKey.push_back(L'-');
            }
            cleanKey.push_back(ch);
            ++digitCount;
        }
    }

    wchar_t letter = existingDriveLetter;
    bool assignedTempLetter = false;
    bool usedSetVolumeMountPoint = false;
    if (letter == 0) {
        letter = core::findFreeDriveLetter();
        if (letter == 0) {
            if (outError) *outError = L"No free drive letters available to unlock BitLocker volume.";
            return false;
        }
        auto dpRes = assignDriveLetterByDiskpart(diskNumber, partNumber, letter, L"vhdbootmgr_bl_assign");
        if (dpRes.exitCode != 0) {
            // Try SetVolumeMountPoint fallback
            if (!volumeDevicePath.empty()) {
                std::wstring mp = std::wstring(1, letter) + L":\\";
                std::wstring vp = core::ensureTrailingBackslash(volumeDevicePath);
                if (!SetVolumeMountPointW(mp.c_str(), vp.c_str())) {
                    if (outError) *outError = L"Failed assigning drive letter to locked BitLocker partition.";
                    return false;
                }
                usedSetVolumeMountPoint = true;
            } else {
                if (outError) *outError = L"Failed assigning drive letter to locked BitLocker partition.";
                return false;
            }
        }
        assignedTempLetter = true;
    }

    std::wstring manageBde = core::resolveSystemToolPath(L"manage-bde.exe");
    std::wstring targetDrv = std::wstring(1, static_cast<wchar_t>(towupper(static_cast<wint_t>(letter)))) + L":";
    std::wstring cmd = manageBde + L" -unlock " + targetDrv + L" -RecoveryPassword " + cleanKey;
    LOG_INFO(L"Attempting BitLocker unlock on " + targetDrv);
    auto res = core::runProcess(cmd);
    if (res.exitCode != 0) {
        if (assignedTempLetter) {
            if (usedSetVolumeMountPoint) {
                std::wstring mp = std::wstring(1, letter) + L":\\";
                DeleteVolumeMountPointW(mp.c_str());
            } else {
                unmountEspLetter(letter);
            }
        }
        std::wstring detail = extractProcessDetail(res);
        if (outError) {
            *outError = L"manage-bde -unlock failed (exit " + std::to_wstring(res.exitCode) + L")" +
                        (detail.empty() ? L"." : (L": " + detail));
        }
        return false;
    }

    updateDiskProperties(diskNumber);
    if (outAssignedLetter) *outAssignedLetter = static_cast<wchar_t>(towupper(static_cast<wint_t>(letter)));
    LOG_INFO(L"BitLocker volume " + targetDrv + L" unlocked cleanly.");
    return true;
}

std::vector<std::wstring> filterThirdPartyEfiFolderNames(const std::vector<std::wstring>& efiSubdirNames) {
    std::vector<std::wstring> thirdParty;
    for (const auto& name : efiSubdirNames) {
        std::wstring clean = core::trim(name);
        if (clean.empty() || clean == L"." || clean == L"..") continue;
        std::wstring low = core::toLower(clean);
        if (low == L"microsoft" || low == L"boot") continue;
        thirdParty.push_back(clean);
    }
    return thirdParty;
}

std::vector<std::wstring> scanThirdPartyEfiBootloaders(wchar_t espDriveLetter) {
    std::vector<std::wstring> rawDirs;
    if (!core::isAsciiDriveLetter(espDriveLetter)) {
        return rawDirs;
    }
    wchar_t up = static_cast<wchar_t>(towupper(static_cast<wint_t>(espDriveLetter)));
    std::wstring efiDir = std::wstring(1, up) + L":\\EFI";
    std::error_code ec;
    if (!std::filesystem::is_directory(efiDir, ec) || ec) {
        return rawDirs;
    }
    try {
        std::filesystem::directory_iterator it(
            efiDir, std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::directory_iterator end;
        while (!ec && it != end) {
            std::error_code ecDir;
            if (it->is_directory(ecDir) && !ecDir) {
                rawDirs.push_back(it->path().filename().wstring());
            }
            it.increment(ec);
        }
    } catch (...) {}
    return filterThirdPartyEfiFolderNames(rawDirs);
}

} // namespace disk
