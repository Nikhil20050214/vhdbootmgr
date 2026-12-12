#include "vhdx/vhdx_mgr.hpp"
#include "disk/disk_mgr.hpp"
#include "core/guards.hpp"
#include "core/logger.hpp"
#include "core/sysinfo.hpp"
#include "core/utils.hpp"

#include <windows.h>
#include <winioctl.h>
#include <cguid.h>
#include <virtdisk.h>
#include <cstddef>
#include <filesystem>
#include <sstream>
#include <algorithm>
#include <map>
#include <set>
#include <cwchar>

namespace vhdx {

std::wstring VhdxNode::getTypeString() const {
    switch (type) {
    case VhdxType::FIXED:        return L"Fixed";
    case VhdxType::DYNAMIC:      return L"Dynamic";
    case VhdxType::DIFFERENCING: return L"Differencing";
    default:                     return L"Unknown";
    }
}

std::wstring VhdxNode::getFormattedVirtualSize() const {
    return core::formatBytes(virtualSizeBytes, 1);
}

std::wstring VhdxNode::getFormattedPhysicalSize() const {
    return core::formatBytes(physicalSizeBytes, 1);
}

std::wstring VhdxNode::getLinkStatusString() const {
    switch (linkStatus) {
    case LinkStatus::OK:             return L"OK";
    case LinkStatus::BROKEN_PARENT:  return L"BROKEN PARENT";
    case LinkStatus::ID_MISMATCH:    return L"ID MISMATCH";
    case LinkStatus::ACTIVE_BOOT_OS: return L"ACTIVE OS";
    default:                         return L"UNKNOWN";
    }
}

VhdxManager& VhdxManager::instance() {
    static VhdxManager* mgr = new VhdxManager();
    return *mgr;
}

std::wstring VhdxManager::normalizeSearchDirPath(const std::wstring& dir) {
    if (dir.empty()) return L"";
    std::wstring norm;
    if (core::startsWithIgnoreCase(dir, L"\\\\?\\Volume{")) {
        auto braceEnd = dir.find(L'}');
        if (braceEnd != std::wstring::npos) {
            // Preserve trailing backslash required on bare \\?\Volume{GUID}\ roots without doubling slashes
            std::wstring volRoot = core::ensureTrailingBackslash(dir.substr(0, braceEnd + 1));
            std::wstring rest = dir.substr(braceEnd + 1);
            while (!rest.empty() && (rest.front() == L'\\' || rest.front() == L'/')) {
                rest.erase(rest.begin());
            }
            rest = core::stripTrailingSlashes(rest);
            norm = rest.empty() ? volRoot : (volRoot + rest);
        }
    }
    if (norm.empty()) {
        std::error_code ec;
        std::wstring absDir = std::filesystem::absolute(dir, ec).lexically_normal().wstring();
        if (core::startsWithIgnoreCase(absDir, L"\\\\?\\Volume{")) {
            norm = core::ensureTrailingBackslash(absDir);
        } else {
            bool isBareDriveRoot = (absDir.size() == 3 && core::isAsciiDriveLetter(absDir[0]) &&
                                    absDir[1] == L':' && (absDir[2] == L'\\' || absDir[2] == L'/'));
            norm = isBareDriveRoot ? core::ensureTrailingBackslash(absDir)
                                   : core::stripTrailingSlashes(absDir);
        }
    }
    return norm;
}

static void registerCustomSearchDir(std::vector<std::wstring>& dirs, const std::wstring& dir) {
    std::wstring norm = VhdxManager::normalizeSearchDirPath(dir);
    if (norm.empty()) return;
    for (const auto& d : dirs) {
        if (core::equalsIgnoreCase(d, norm)) return;
    }
    dirs.push_back(norm);
    LOG_INFO(L"Registered custom VHDX search directory: " + norm);
}

void VhdxManager::addSearchDir(const std::wstring& dir) {
    registerCustomSearchDir(m_customSearchDirs, dir);
}

static void setErr(std::wstring* outError, const std::wstring& msg) {
    if (outError) {
        *outError = msg;
    }
}

static bool isVhdExtension(const std::wstring& path) {
    return core::hasExtensionIgnoreCase(path, L".vhdx") || core::hasExtensionIgnoreCase(path, L".vhd");
}

static bool isExistingLocalPath(const std::wstring& path) {
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(path, ec) && !ec;
}

static std::wstring roMapKey(const std::wstring& path) {
    std::wstring canon = core::canonicalizeExistingPathLower(path);
    return !canon.empty() ? canon : core::normalizePathLower(path);
}

static bool sameDiskFormatFamily(const std::wstring& pathA, const std::wstring& pathB) {
    return core::hasExtensionIgnoreCase(pathA, L".vhd") == core::hasExtensionIgnoreCase(pathB, L".vhd");
}

static VIRTUAL_STORAGE_TYPE getStorageTypeForPath(const std::wstring& path) {
    VIRTUAL_STORAGE_TYPE storageType = {};
    storageType.DeviceId = core::hasExtensionIgnoreCase(path, L".vhd")
        ? VIRTUAL_STORAGE_TYPE_DEVICE_VHD
        : VIRTUAL_STORAGE_TYPE_DEVICE_VHDX;
    storageType.VendorId = VIRTUAL_STORAGE_TYPE_VENDOR_MICROSOFT;
    return storageType;
}

static std::wstring resolveParentPath(const std::wstring& childPath, const std::wstring& rawParentPath) {
    if (rawParentPath.empty()) return L"";
    std::filesystem::path p(rawParentPath);
    if (!p.is_absolute()) {
        p = std::filesystem::path(childPath).parent_path() / p;
    }
    std::error_code ec;
    std::filesystem::path absP = std::filesystem::absolute(p, ec);
    return (ec ? p : absP).lexically_normal().wstring();
}

static bool clearReadOnlyAttr(const std::wstring& path, DWORD& outOrigAttrs, bool& outWasReadOnly) {
    outOrigAttrs = GetFileAttributesW(path.c_str());
    outWasReadOnly = false;
    if (outOrigAttrs == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    if (outOrigAttrs & FILE_ATTRIBUTE_READONLY) {
        outWasReadOnly = true;
        DWORD cleared = outOrigAttrs & static_cast<DWORD>(~FILE_ATTRIBUTE_READONLY);
        return SetFileAttributesW(path.c_str(), cleared) != FALSE;
    }
    return true;
}

static void restoreAttributesIfNeeded(const std::wstring& path, DWORD origAttrs, bool shouldRestore) {
    if (shouldRestore && origAttrs != INVALID_FILE_ATTRIBUTES) {
        SetFileAttributesW(path.c_str(), origAttrs);
    }
}

static bool parsePhysicalDriveNumber(const std::wstring& physPath, uint32_t& outDiskNum) {
    auto pos = physPath.find(L"PhysicalDrive");
    if (pos == std::wstring::npos) return false;
    const wchar_t* start = physPath.c_str() + pos + 13;
    wchar_t* endPtr = nullptr;
    unsigned long parsed = std::wcstoul(start, &endPtr, 10);
    if (endPtr == start) return false;
    outDiskNum = static_cast<uint32_t>(parsed);
    return true;
}

static wchar_t pickMountedDriveLetter(const std::vector<disk::PhysicalDiskInfo>& disks, uint32_t diskNum) {
    wchar_t nonEspFallback = 0;
    wchar_t anyFallback = 0;
    for (const auto& d : disks) {
        if (d.diskNumber != diskNum) continue;
        for (const auto& p : d.partitions) {
            if (p.currentDriveLetter == 0) continue;
            std::wstring winPath = std::wstring(1, p.currentDriveLetter) + L":\\Windows";
            if (GetFileAttributesW(winPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                return p.currentDriveLetter;
            }
            if (!p.isEsp && nonEspFallback == 0) {
                nonEspFallback = p.currentDriveLetter;
            }
            if (anyFallback == 0) {
                anyFallback = p.currentDriveLetter;
            }
        }
    }
    return nonEspFallback != 0 ? nonEspFallback : anyFallback;
}

static void collectLocalDriveRoots(std::vector<std::wstring>& outRoots,
                                   std::vector<std::wstring>* outVhdDirs) {
    const bool inWinPE = core::isWinPeEnvironment();
    const std::wstring winRoot = core::getWindowsDriveRoot();
    auto appendRoot = [&](const std::wstring& root) {
        for (const auto& existing : outRoots) {
            if (core::equalsIgnoreCase(existing, root)) return;
        }
        outRoots.push_back(root);
        if (outVhdDirs) {
            std::wstring vhdDir = core::ensureTrailingBackslash(root) + L"vhd";
            DWORD vAttrs = GetFileAttributesW(vhdDir.c_str());
            if (vAttrs != INVALID_FILE_ATTRIBUTES && (vAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                for (const auto& ed : *outVhdDirs) {
                    if (core::equalsIgnoreCase(ed, vhdDir)) return;
                }
                outVhdDirs->push_back(vhdDir);
            }
        }
    };

    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        wchar_t root[4] = { static_cast<wchar_t>(L'A' + i), L':', L'\\', 0 };
        UINT driveType = GetDriveTypeW(root);
        if (driveType == DRIVE_FIXED || driveType == DRIVE_REMOVABLE) {
            if (inWinPE && core::equalsIgnoreCase(root, winRoot)) continue;
            appendRoot(root);
        }
    }

    // Also include unlettered mounted NTFS volumes (common in WinPE with diskpart automount disable)
    wchar_t volBuf[MAX_PATH] = {};
    HANDLE hFindVol = FindFirstVolumeW(volBuf, ARRAYSIZE(volBuf));
    if (hFindVol != INVALID_HANDLE_VALUE) {
        do {
            std::wstring volRoot = core::ensureTrailingBackslash(volBuf);
            if (core::isWinPeRamdiskPath(volRoot)) continue;
            UINT dt = GetDriveTypeW(volRoot.c_str());
            if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE) continue;
            auto mountPaths = core::getVolumeMountPaths(volRoot);
            bool hasDriveLetter = false;
            for (const auto& mp : mountPaths) {
                if (mp.size() == 3 && core::isAsciiDriveLetter(mp[0]) && mp[1] == L':' && mp[2] == L'\\') {
                    hasDriveLetter = true;
                    break;
                }
            }
            if (!hasDriveLetter && core::isVolumeNTFS(volRoot)) {
                appendRoot(volRoot);
            }
        } while (FindNextVolumeW(hFindVol, volBuf, ARRAYSIZE(volBuf)));
        FindVolumeClose(hFindVol);
    }
}

/// Opens a VHD/VHDX read-only using VirtDisk v2 (GetInfoOnly=FALSE, ReadOnly=TRUE, VIRTUAL_DISK_ACCESS_NONE)
/// with Win7 v1 (RWDepth=0) fallback when V2 is unsupported.
static DWORD openVirtualDiskReadOnlyWithFallback(const std::wstring& path,
                                                VIRTUAL_DISK_ACCESS_MASK accessMask,
                                                OPEN_VIRTUAL_DISK_FLAG openFlags,
                                                HANDLE& outHandle) {
    outHandle = INVALID_HANDLE_VALUE;
    VIRTUAL_STORAGE_TYPE storageType = getStorageTypeForPath(path);

    OPEN_VIRTUAL_DISK_PARAMETERS p2 = {};
    p2.Version = OPEN_VIRTUAL_DISK_VERSION_2;
    p2.Version2.GetInfoOnly = FALSE;
    p2.Version2.ReadOnly = TRUE;
    DWORD ret = OpenVirtualDisk(&storageType, path.c_str(), VIRTUAL_DISK_ACCESS_NONE, openFlags, &p2, &outHandle);
    if (ret != ERROR_SUCCESS && outHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(outHandle);
        outHandle = INVALID_HANDLE_VALUE;
    }
    if (ret == ERROR_INVALID_PARAMETER || ret == ERROR_NOT_SUPPORTED) {
        outHandle = INVALID_HANDLE_VALUE;
        OPEN_VIRTUAL_DISK_PARAMETERS p1 = {};
        p1.Version = OPEN_VIRTUAL_DISK_VERSION_1;
        p1.Version1.RWDepth = 0; // Read-only fallback on Windows 7
        ret = OpenVirtualDisk(&storageType, path.c_str(), accessMask, openFlags, &p1, &outHandle);
    }
    if (ret != ERROR_SUCCESS || outHandle == INVALID_HANDLE_VALUE) {
        if (outHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(outHandle);
        }
        outHandle = INVALID_HANDLE_VALUE;
    }
    return ret;
}

static DWORD detachVirtualDiskHandleWithRetry(HANDLE hVhd, int maxRetries, DWORD sleepMs) {
    DWORD dr = DetachVirtualDisk(hVhd, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
    for (int r = 0; r < maxRetries && dr == ERROR_SHARING_VIOLATION; ++r) {
        Sleep(sleepMs);
        dr = DetachVirtualDisk(hVhd, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
    }
    return dr;
}

static core::ProcessResult runDiskpartDetachVhd(const std::wstring& path, const wchar_t* tag) {
    std::error_code ecAbs;
    std::filesystem::path absP = std::filesystem::absolute(path, ecAbs);
    std::wstring diskpartPath = (!ecAbs && !absP.empty()) ? absP.lexically_normal().wstring() : path;
    std::wstringstream script;
    script << L"select vdisk file=\"" << diskpartPath << L"\"\n";
    script << L"detach vdisk\n";
    script << L"exit\n";
    return core::runDiskpartScript(script.str(), tag);
}

template <typename Callback>
static void scanDirectoryForVhdFiles(const std::wstring& dir, bool recursive, Callback&& cb) {
    if (dir.empty()) return;
    std::error_code ecExists;
    if (!std::filesystem::exists(dir, ecExists) || ecExists) return;

    auto processEntry = [&](const std::filesystem::directory_entry& entry) {
        std::error_code ecFile;
        if (entry.is_regular_file(ecFile) && !ecFile) {
            cb(entry.path());
        }
    };

    try {
        std::error_code ecIt;
        if (recursive) {
            std::filesystem::recursive_directory_iterator it(
                dir, std::filesystem::directory_options::skip_permission_denied, ecIt);
            std::filesystem::recursive_directory_iterator end;
            while (!ecIt && it != end) {
                processEntry(*it);
                it.increment(ecIt);
            }
        } else {
            std::filesystem::directory_iterator it(
                dir, std::filesystem::directory_options::skip_permission_denied, ecIt);
            std::filesystem::directory_iterator end;
            while (!ecIt && it != end) {
                processEntry(*it);
                it.increment(ecIt);
            }
        }
    } catch (...) {
        LOG_WARN(L"Exception while scanning directory: " + dir);
    }
}

/// Non-destructive metadata-only open: uses GetInfoOnly=TRUE + NO_PARENTS so broken parents never block inspection.
static HANDLE openVhdxForInfo(const std::wstring& filePath) {
    VIRTUAL_STORAGE_TYPE storageType = getStorageTypeForPath(filePath);

    OPEN_VIRTUAL_DISK_PARAMETERS openParams = {};
    openParams.Version = OPEN_VIRTUAL_DISK_VERSION_2;
    openParams.Version2.GetInfoOnly = TRUE;

    HANDLE hVhd = INVALID_HANDLE_VALUE;
    DWORD ret = OpenVirtualDisk(&storageType,
                                filePath.c_str(),
                                VIRTUAL_DISK_ACCESS_NONE,
                                OPEN_VIRTUAL_DISK_FLAG_NO_PARENTS,
                                &openParams,
                                &hVhd);

    if (ret != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        OPEN_VIRTUAL_DISK_PARAMETERS openParams1 = {};
        openParams1.Version = OPEN_VIRTUAL_DISK_VERSION_1;
        openParams1.Version1.RWDepth = 0; // Read-only metadata inspection (Win7 fallback)
        ret = OpenVirtualDisk(&storageType,
                              filePath.c_str(),
                              VIRTUAL_DISK_ACCESS_GET_INFO,
                              OPEN_VIRTUAL_DISK_FLAG_NO_PARENTS,
                              &openParams1,
                              &hVhd);
    }

    if (ret != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        OPEN_VIRTUAL_DISK_PARAMETERS openParams2 = {};
        openParams2.Version = OPEN_VIRTUAL_DISK_VERSION_1;
        openParams2.Version1.RWDepth = 0;
        ret = OpenVirtualDisk(&storageType,
                              filePath.c_str(),
                              VIRTUAL_DISK_ACCESS_GET_INFO,
                              OPEN_VIRTUAL_DISK_FLAG_NONE,
                              &openParams2,
                              &hVhd);
    }

    if (ret != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }
    return hVhd;
}

static std::wstring queryParentLocationPath(HANDLE hVhd,
                                            const std::wstring& childPath,
                                            bool& outHasParent,
                                            const GUID& expectedParentUniqueId = GUID_NULL) {
    outHasParent = false;
    ULONG parentBufSize = 4096;
    std::vector<BYTE> parentBuf(parentBufSize, 0);
    auto* parentInfo = reinterpret_cast<GET_VIRTUAL_DISK_INFO*>(parentBuf.data());
    parentInfo->Version = GET_VIRTUAL_DISK_INFO_PARENT_LOCATION;

    DWORD ret = GetVirtualDiskInformation(hVhd, &parentBufSize, parentInfo, nullptr);
    if (ret == ERROR_INSUFFICIENT_BUFFER && parentBufSize > parentBuf.size() && parentBufSize <= 1048576) {
        parentBuf.assign(parentBufSize, 0);
        parentInfo = reinterpret_cast<GET_VIRTUAL_DISK_INFO*>(parentBuf.data());
        parentInfo->Version = GET_VIRTUAL_DISK_INFO_PARENT_LOCATION;
        ret = GetVirtualDiskInformation(hVhd, &parentBufSize, parentInfo, nullptr);
    }

    if (ret != ERROR_SUCCESS) {
        return L"";
    }

    const size_t safeBufSize = (std::min)(static_cast<size_t>(parentBufSize), parentBuf.size());
    const size_t baseOffset = offsetof(GET_VIRTUAL_DISK_INFO, ParentLocation.ParentLocationBuffer);
    if (safeBufSize <= baseOffset) {
        return L"";
    }

    const wchar_t* buf = parentInfo->ParentLocation.ParentLocationBuffer;
    const size_t maxWchars = (safeBufSize - baseOffset) / sizeof(wchar_t);
    if (maxWchars == 0 || buf[0] == L'\0') {
        return L"";
    }

    outHasParent = true;
    std::wstring firstCandidate;
    auto tryMapVolumeGuidPath = [](const std::wstring& p) -> std::wstring {
        if (!core::startsWithIgnoreCase(p, L"\\\\?\\Volume{")) return p;
        auto closeBrace = p.find(L'}');
        if (closeBrace == std::wstring::npos) return p;
        std::wstring volRoot = p.substr(0, closeBrace + 1);
        std::wstring relPart = p.substr(closeBrace + 1);
        auto mountPaths = core::getVolumeMountPaths(volRoot);
        std::wstring chosen;
        for (const auto& mp : mountPaths) {
            if (mp.size() == 3 && core::isAsciiDriveLetter(mp[0]) && mp[1] == L':' && mp[2] == L'\\') {
                chosen = core::stripTrailingSlashes(mp);
                break;
            }
            if (chosen.empty()) chosen = core::stripTrailingSlashes(mp);
        }
        if (chosen.empty() && volRoot.size() > 4) {
            // WinPE fallback when GetVolumePathNamesForVolumeNameW omits a diskpart-assigned letter
            std::wstring devTarget = core::queryDosDeviceDynamic(volRoot.substr(4));
            if (!devTarget.empty()) {
                DWORD drives = GetLogicalDrives();
                for (int i = 0; i < 26; ++i) {
                    if (!(drives & (1u << i))) continue;
                    wchar_t drv[3] = { static_cast<wchar_t>(L'A' + i), L':', 0 };
                    std::wstring dTarget = core::queryDosDeviceDynamic(drv);
                    if (!dTarget.empty() && _wcsicmp(dTarget.c_str(), devTarget.c_str()) == 0) {
                        chosen = drv;
                        break;
                    }
                }
            }
        }
        if (chosen.empty()) return p;
        if (!relPart.empty() && relPart[0] != L'\\') relPart = L"\\" + relPart;
        return chosen + relPart;
    };

    std::wstring firstExisting;
    std::wstring idMatched;
    size_t pos = 0;
    while (pos < maxWchars && buf[pos] != L'\0') {
        size_t len = wcsnlen(buf + pos, maxWchars - pos);
        std::wstring candidate(buf + pos, len);
        if (firstCandidate.empty()) {
            firstCandidate = candidate;
        }
        // Under WinPE drive-letter drift, prefer the locator whose UniqueId matches expectedParentUniqueId
        std::wstring resolved = tryMapVolumeGuidPath(resolveParentPath(childPath, candidate));
        std::error_code ec;
        if (!resolved.empty() && std::filesystem::exists(resolved, ec) && !ec) {
            if (firstExisting.empty()) firstExisting = resolved;
            if (!IsEqualGUID(expectedParentUniqueId, GUID_NULL)) {
                HANDLE hParent = openVhdxForInfo(resolved);
                if (hParent != INVALID_HANDLE_VALUE) {
                    core::HandleGuard pg(hParent);
                    GET_VIRTUAL_DISK_INFO pid = {};
                    pid.Version = GET_VIRTUAL_DISK_INFO_IDENTIFIER;
                    ULONG sz = sizeof(pid);
                    if (GetVirtualDiskInformation(hParent, &sz, &pid, nullptr) == ERROR_SUCCESS &&
                        IsEqualGUID(pid.Identifier, expectedParentUniqueId)) {
                        idMatched = resolved;
                        break;
                    }
                }
            } else if (!parentInfo->ParentLocation.ParentResolved) {
                break;
            }
        }
        if (parentInfo->ParentLocation.ParentResolved && IsEqualGUID(expectedParentUniqueId, GUID_NULL)) {
            break;
        }
        pos += len;
        if (pos < maxWchars && buf[pos] == L'\0') {
            ++pos;
        }
    }
    if (!idMatched.empty()) return idMatched;
    if (!firstExisting.empty()) return firstExisting;
    return tryMapVolumeGuidPath(firstCandidate);
}

static void detectVhdxTypeFromHandle(HANDLE hVhd, VhdxNode& outNode) {
    if (outNode.type != VhdxType::UNKNOWN) return;

    GET_VIRTUAL_DISK_INFO subInfo = {};
    subInfo.Version = GET_VIRTUAL_DISK_INFO_PROVIDER_SUBTYPE;
    ULONG infoSize = sizeof(subInfo);
    if (GetVirtualDiskInformation(hVhd, &infoSize, &subInfo, nullptr) == ERROR_SUCCESS) {
        if (subInfo.ProviderSubtype == 2) {
            outNode.type = VhdxType::FIXED;
        } else if (subInfo.ProviderSubtype == 3) {
            outNode.type = VhdxType::DYNAMIC;
        } else if (subInfo.ProviderSubtype == 4) {
            outNode.type = VhdxType::DIFFERENCING;
        }
    }
    if (outNode.type == VhdxType::UNKNOWN) {
        if (outNode.virtualSizeBytes > 0 &&
            outNode.physicalSizeBytes >= outNode.virtualSizeBytes) {
            outNode.type = VhdxType::FIXED;
        } else {
            outNode.type = VhdxType::DYNAMIC;
        }
    }
}

static bool isActiveBootOsVhdx(const std::wstring& fullPath, const core::SystemInfo& sysInfo) {
    if (!sysInfo.isInsideVHDX || sysInfo.currentVHDXPath.empty()) return false;

    std::wstring rawCur = core::trim(sysInfo.currentVHDXPath);
    std::replace(rawCur.begin(), rawCur.end(), L'/', L'\\');
    // Inspect explicit drive/device prefix BEFORE canonicalizeExistingPathLower() so volume-relative
    // boot paths (\vhd\win11.vhdx) do not get CWD's drive letter prepended.
    bool hasExplicitLocation =
        (rawCur.size() >= 2 && core::isAsciiDriveLetter(rawCur[0]) && rawCur[1] == L':') ||
        rawCur.rfind(L"\\\\?\\", 0) == 0 ||
        rawCur.rfind(L"\\\\.\\", 0) == 0;
    std::wstring thisVhdCanon = core::canonicalizeExistingPathLower(fullPath);
    if (hasExplicitLocation) {
        std::wstring currentVhdCanon = core::canonicalizeExistingPathLower(rawCur);
        return !currentVhdCanon.empty() && thisVhdCanon == currentVhdCanon;
    }

    std::wstring relLower = core::toLower(rawCur);
    if (!relLower.empty() && relLower[0] != L'\\') {
        relLower = L"\\" + relLower;
    }
    return thisVhdCanon.size() == relLower.size() + 2 &&
           core::isAsciiDriveLetter(thisVhdCanon[0]) &&
           thisVhdCanon[1] == L':' &&
           thisVhdCanon.compare(2, relLower.size(), relLower) == 0;
}

static bool queryVhdxInfoImpl(const std::wstring& filePath,
                              VhdxNode& outNode,
                              const core::SystemInfo* cachedSysInfo,
                              std::vector<disk::PhysicalDiskInfo>* lazyDisksCache,
                              bool* disksLoaded)
{
    outNode = VhdxNode();
    bool isWin32Ns = (filePath.rfind(L"\\\\?\\", 0) == 0 || filePath.rfind(L"\\\\.\\", 0) == 0);
    std::error_code ecAbs;
    std::filesystem::path absPath = isWin32Ns ? std::filesystem::path(filePath)
                                              : std::filesystem::absolute(filePath, ecAbs);
    outNode.fullPath = (isWin32Ns || ecAbs) ? filePath : absPath.lexically_normal().wstring();
    outNode.fileName = std::filesystem::path(filePath).filename().wstring();

    DWORD fileAttrs = GetFileAttributesW(filePath.c_str());
    if (fileAttrs != INVALID_FILE_ATTRIBUTES) {
        outNode.isReadOnly = (fileAttrs & FILE_ATTRIBUTE_READONLY) != 0;
    }

    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (GetFileAttributesExW(filePath.c_str(), GetFileExInfoStandard, &fad)) {
        ULARGE_INTEGER uli = {};
        uli.HighPart = fad.nFileSizeHigh;
        uli.LowPart = fad.nFileSizeLow;
        outNode.physicalSizeBytes = uli.QuadPart;
    }

    HANDLE hVhd = openVhdxForInfo(filePath);
    if (hVhd == INVALID_HANDLE_VALUE) {
        LOG_WARN(L"OpenVirtualDisk failed for " + filePath);
        return false;
    }

    core::HandleGuard vhdGuard(hVhd);

    // 1. Query Size
    GET_VIRTUAL_DISK_INFO sizeInfo = {};
    sizeInfo.Version = GET_VIRTUAL_DISK_INFO_SIZE;
    ULONG infoSize = sizeof(sizeInfo);
    if (GetVirtualDiskInformation(hVhd, &infoSize, &sizeInfo, nullptr) == ERROR_SUCCESS) {
        outNode.virtualSizeBytes = sizeInfo.Size.VirtualSize;
    }

    // 2. Query Identifier (UniqueId)
    GET_VIRTUAL_DISK_INFO idInfo = {};
    idInfo.Version = GET_VIRTUAL_DISK_INFO_IDENTIFIER;
    infoSize = sizeof(idInfo);
    if (GetVirtualDiskInformation(hVhd, &infoSize, &idInfo, nullptr) == ERROR_SUCCESS) {
        outNode.uniqueId = idInfo.Identifier;
    }

    // 3. Query Parent Identifier & Location (Differencing check)
    GET_VIRTUAL_DISK_INFO parentIdInfo = {};
    parentIdInfo.Version = GET_VIRTUAL_DISK_INFO_PARENT_IDENTIFIER;
    infoSize = sizeof(parentIdInfo);
    if (GetVirtualDiskInformation(hVhd, &infoSize, &parentIdInfo, nullptr) == ERROR_SUCCESS) {
        outNode.parentUniqueId = parentIdInfo.ParentIdentifier;
        if (!IsEqualGUID(outNode.parentUniqueId, GUID_NULL)) {
            outNode.type = VhdxType::DIFFERENCING;
        }
    }

    bool hasParentLoc = false;
    std::wstring queriedParent = queryParentLocationPath(hVhd, outNode.fullPath, hasParentLoc, outNode.parentUniqueId);
    if (hasParentLoc) {
        outNode.type = VhdxType::DIFFERENCING;
        outNode.parentPath = queriedParent;
    }

    detectVhdxTypeFromHandle(hVhd, outNode);

    // 4. Check if currently attached to a physical drive & query drive letter
    std::vector<wchar_t> physPath(512, 0);
    ULONG physSize = static_cast<ULONG>(physPath.size() * sizeof(wchar_t));
    DWORD physRet = GetVirtualDiskPhysicalPath(hVhd, &physSize, physPath.data());
    if (physRet == ERROR_ACCESS_DENIED) {
        // Handle opened with GetInfoOnly=TRUE / ACCESS_NONE may lack access to query physical disk;
        // reopen read-only with GET_INFO | DETACH (required for permanently attached disks).
        HANDLE hPhys = INVALID_HANDLE_VALUE;
        DWORD openPhysRet = openVirtualDiskReadOnlyWithFallback(
            filePath,
            static_cast<VIRTUAL_DISK_ACCESS_MASK>(VIRTUAL_DISK_ACCESS_GET_INFO | VIRTUAL_DISK_ACCESS_DETACH),
            OPEN_VIRTUAL_DISK_FLAG_NO_PARENTS,
            hPhys);
        if (openPhysRet == ERROR_SUCCESS && hPhys != INVALID_HANDLE_VALUE) {
            core::HandleGuard pg(hPhys);
            physSize = static_cast<ULONG>(physPath.size() * sizeof(wchar_t));
            physRet = GetVirtualDiskPhysicalPath(hPhys, &physSize, physPath.data());
        }
    }

    if (physRet == ERROR_SUCCESS) {
        outNode.isAttached = true;
        uint32_t diskNum = 0;
        if (parsePhysicalDriveNumber(physPath.data(), diskNum)) {
            std::vector<disk::PhysicalDiskInfo> localDisks;
            const std::vector<disk::PhysicalDiskInfo>* disksPtr = nullptr;
            if (lazyDisksCache && disksLoaded) {
                if (!*disksLoaded) {
                    *lazyDisksCache = disk::enumerateDisks();
                    *disksLoaded = true;
                }
                disksPtr = lazyDisksCache;
            } else {
                localDisks = disk::enumerateDisks();
                disksPtr = &localDisks;
            }
            outNode.attachedDriveLetter = pickMountedDriveLetter(*disksPtr, diskNum);
        }
    }

    core::SystemInfo localSysInfo;
    const core::SystemInfo& sysInfo = cachedSysInfo ? *cachedSysInfo : (localSysInfo = core::detectEnvironment(), localSysInfo);
    if (isActiveBootOsVhdx(outNode.fullPath, sysInfo)) {
        outNode.linkStatus = LinkStatus::ACTIVE_BOOT_OS;
    }

    return true;
}

bool VhdxManager::queryVhdxInfo(const std::wstring& filePath, VhdxNode& outNode) {
    return queryVhdxInfoImpl(filePath, outNode, nullptr, nullptr, nullptr);
}

static void assignTreeDepths(const std::vector<std::shared_ptr<VhdxNode>>& nodes,
                             int depth,
                             std::set<const VhdxNode*>& visited) {
    for (const auto& n : nodes) {
        if (!n || !visited.insert(n.get()).second) continue;
        n->depth = depth;
        if (!n->children.empty()) {
            assignTreeDepths(n->children, depth + 1, visited);
        }
    }
}

static std::shared_ptr<VhdxNode> findDifferencingParentInPool(
    const VhdxNode& node,
    const std::wstring& parentSearch,
    const std::map<std::wstring, std::shared_ptr<VhdxNode>>& pathMap,
    const std::map<std::wstring, std::shared_ptr<VhdxNode>>& canonPathMap)
{
    std::wstring parentSearchLower = core::toLower(parentSearch);
    auto it = pathMap.find(parentSearchLower);
    std::shared_ptr<VhdxNode> parentMatch = (it != pathMap.end()) ? it->second : nullptr;

    bool extExists = isExistingLocalPath(parentSearch);
    if (!parentMatch && extExists) {
        std::wstring canonParent = core::canonicalizeExistingPathLower(parentSearch);
        auto canonIt = canonPathMap.find(canonParent);
        if (canonIt != canonPathMap.end() && canonIt->second.get() != &node) {
            parentMatch = canonIt->second;
        }
    }
    if (parentMatch || extExists || parentSearchLower.empty()) {
        return parentMatch;
    }

    std::wstring parentFilename = std::filesystem::path(parentSearchLower).filename().wstring();
    // Prefer non-sibling UniqueId match when recorded parent path is missing
    if (!IsEqualGUID(node.parentUniqueId, GUID_NULL)) {
        std::shared_ptr<VhdxNode> bestIdMatch;
        for (const auto& entry : pathMap) {
            const auto& cand = entry.second;
            if (cand.get() == &node || !IsEqualGUID(node.parentUniqueId, cand->uniqueId)) continue;
            std::wstring candName = core::toLower(std::filesystem::path(cand->fullPath).filename().wstring());
            if (candName == parentFilename) {
                return cand;
            }
            if (cand->type == VhdxType::DIFFERENCING &&
                IsEqualGUID(cand->parentUniqueId, node.parentUniqueId)) {
                continue;
            }
            if (!bestIdMatch) {
                bestIdMatch = cand;
            }
        }
        if (bestIdMatch) return bestIdMatch;
    }

    // Fallback to same-filename guess when parent file wasn't found at recorded path
    for (const auto& entry : pathMap) {
        if (entry.second.get() == &node) continue;
        std::wstring candidateName = core::toLower(std::filesystem::path(entry.second->fullPath).filename().wstring());
        if (candidateName == parentFilename) {
            return entry.second;
        }
    }
    return nullptr;
}

static LinkStatus resolveUnlinkedParentStatus(const VhdxNode& node,
                                              bool hadParentMatch,
                                              const std::wstring& parentSearch) {
    std::error_code ecParent;
    if (hadParentMatch || parentSearch.empty() ||
        !std::filesystem::exists(parentSearch, ecParent) || ecParent) {
        return LinkStatus::BROKEN_PARENT;
    }
    HANDLE hExt = openVhdxForInfo(parentSearch);
    if (hExt == INVALID_HANDLE_VALUE) {
        return LinkStatus::BROKEN_PARENT;
    }
    core::HandleGuard extGuard(hExt);
    GET_VIRTUAL_DISK_INFO extIdInfo = {};
    extIdInfo.Version = GET_VIRTUAL_DISK_INFO_IDENTIFIER;
    ULONG sz = sizeof(extIdInfo);
    if (!IsEqualGUID(node.parentUniqueId, GUID_NULL) &&
        GetVirtualDiskInformation(hExt, &sz, &extIdInfo, nullptr) == ERROR_SUCCESS &&
        !IsEqualGUID(extIdInfo.Identifier, GUID_NULL) &&
        !IsEqualGUID(node.parentUniqueId, extIdInfo.Identifier)) {
        return LinkStatus::ID_MISMATCH;
    }
    return LinkStatus::OK;
}

std::vector<std::shared_ptr<VhdxNode>> VhdxManager::scanAndBuildTree(const std::vector<std::wstring>& searchPaths) {
    core::SystemInfo cachedSysInfo = core::detectEnvironment();
    std::vector<disk::PhysicalDiskInfo> cachedDisks;
    bool disksLoaded = false;

    std::vector<std::wstring> dirsToScan = searchPaths;
    for (const auto& cd : m_customSearchDirs) {
        dirsToScan.push_back(cd);
    }

    core::ErrorModeGuard errGuard;
    std::vector<std::wstring> driveRoots;
    collectLocalDriveRoots(driveRoots, &dirsToScan);

    std::vector<std::shared_ptr<VhdxNode>> allNodes;
    std::set<std::wstring> seenPaths;

    auto processFile = [&](const std::filesystem::path& p) {
        if (!isVhdExtension(p.filename().wstring())) return;
        std::error_code ec;
        std::filesystem::path absP = std::filesystem::absolute(p, ec);
        if (ec) return;
        std::wstring norm = absP.lexically_normal().wstring();
        std::wstring canonKey = core::canonicalizeExistingPathLower(norm);
        if (seenPaths.insert(canonKey).second) {
            auto node = std::make_shared<VhdxNode>();
            if (queryVhdxInfoImpl(norm, *node, &cachedSysInfo, &cachedDisks, &disksLoaded)) {
                allNodes.push_back(node);
            }
        }
    };

    // 1. Scan drive roots directly (non-recursive, permission-safe)
    for (const auto& r : driveRoots) {
        scanDirectoryForVhdFiles(r, false, processFile);
    }

    // 2. Scan dedicated \vhd\ and custom directories recursively (permission-safe)
    for (const auto& dir : dirsToScan) {
        if (dir.size() == 2 && dir[1] == L':') continue;
        scanDirectoryForVhdFiles(dir, true, processFile);
    }

    // Build hierarchy
    std::vector<std::shared_ptr<VhdxNode>> roots;
    std::map<std::wstring, std::shared_ptr<VhdxNode>> pathMap;
    std::map<std::wstring, std::shared_ptr<VhdxNode>> canonPathMap;
    for (const auto& node : allNodes) {
        pathMap[core::toLower(node->fullPath)] = node;
        std::wstring canonNode = core::canonicalizeExistingPathLower(node->fullPath);
        if (!canonNode.empty()) {
            canonPathMap.emplace(std::move(canonNode), node);
        }
    }

    std::map<const VhdxNode*, const VhdxNode*> parentEdge;
    auto wouldCreateCycle = [&](const VhdxNode* childPtr, const VhdxNode* parentPtr) -> bool {
        const VhdxNode* cur = parentPtr;
        std::set<const VhdxNode*> seen;
        while (cur != nullptr) {
            if (cur == childPtr || !seen.insert(cur).second) return true;
            auto edgeIt = parentEdge.find(cur);
            cur = (edgeIt != parentEdge.end()) ? edgeIt->second : nullptr;
        }
        return false;
    };

    for (auto& node : allNodes) {
        if (node->type != VhdxType::DIFFERENCING) {
            roots.push_back(node);
            continue;
        }

        bool wasActiveBoot = (node->linkStatus == LinkStatus::ACTIVE_BOOT_OS);
        std::wstring parentSearch = resolveParentPath(node->fullPath, node->parentPath);
        std::shared_ptr<VhdxNode> parentMatch =
            findDifferencingParentInPool(*node, parentSearch, pathMap, canonPathMap);

        if (parentMatch && !wouldCreateCycle(node.get(), parentMatch.get())) {
            if (!wasActiveBoot) {
                std::wstring canonMatch = core::canonicalizeExistingPathLower(parentMatch->fullPath);
                std::wstring canonRecorded = isExistingLocalPath(parentSearch)
                    ? core::canonicalizeExistingPathLower(parentSearch)
                    : L"";
                bool recordedPathMatches = !canonRecorded.empty() && canonRecorded == canonMatch;
                if (!recordedPathMatches) {
                    node->linkStatus = LinkStatus::BROKEN_PARENT;
                    LOG_WARN(L"Sandbox child points to missing/moved parent path '" + parentSearch +
                             L"' (matched relocated file via ID/name: '" + parentMatch->fullPath + L"'); relink required.");
                } else {
                    bool idMismatch = !IsEqualGUID(node->parentUniqueId, GUID_NULL) &&
                                      !IsEqualGUID(parentMatch->uniqueId, GUID_NULL) &&
                                      !IsEqualGUID(node->parentUniqueId, parentMatch->uniqueId);
                    node->linkStatus = idMismatch ? LinkStatus::ID_MISMATCH : LinkStatus::OK;
                }
            }
            parentMatch->children.push_back(node);
            parentEdge[node.get()] = parentMatch.get();
            node->depth = parentMatch->depth + 1;
        } else {
            if (!wasActiveBoot) {
                node->linkStatus = resolveUnlinkedParentStatus(*node, parentMatch != nullptr, parentSearch);
            }
            roots.push_back(node);
        }
    }

    std::set<const VhdxNode*> depthVisited;
    assignTreeDepths(roots, 0, depthVisited);
    return roots;
}

static void assignDepthAndFlattenImpl(const std::vector<std::shared_ptr<VhdxNode>>& nodes,
                                      int depth,
                                      std::vector<std::shared_ptr<VhdxNode>>& outList,
                                      std::set<const VhdxNode*>& visited) {
    for (const auto& n : nodes) {
        if (!n || !visited.insert(n.get()).second) continue;
        n->depth = depth;
        outList.push_back(n);
        if (!n->children.empty()) {
            assignDepthAndFlattenImpl(n->children, depth + 1, outList, visited);
        }
    }
}

void VhdxManager::flattenNodes(const std::vector<std::shared_ptr<VhdxNode>>& roots,
                               std::vector<std::shared_ptr<VhdxNode>>& outList) {
    std::set<const VhdxNode*> visited;
    assignDepthAndFlattenImpl(roots, 0, outList, visited);
}

static HANDLE openVirtualDiskForAttach(const std::wstring& path, bool readOnly, DWORD& outRet);

static bool validateHostVolumeForVhdxCreation(const std::wstring& targetPath,
                                            uint64_t requiredMinFreeBytes,
                                            std::wstring* outError) {
    if (core::startsWithIgnoreCase(targetPath, L"\\\\?\\UNC\\") ||
        (targetPath.size() >= 2 && targetPath[0] == L'\\' && targetPath[1] == L'\\' &&
         !core::startsWithIgnoreCase(targetPath, L"\\\\?\\") &&
         !core::startsWithIgnoreCase(targetPath, L"\\\\.\\"))) {
        setErr(outError, L"Network paths are not supported for native-boot virtual disks. Choose a local NTFS drive.");
        return false;
    }

    // Canonicalize relative paths before walking ancestor directories so CWD on WinPE X: cannot bypass RAMDisk checks
    std::error_code ec;
    std::filesystem::path probe = std::filesystem::absolute(std::filesystem::path(targetPath), ec).lexically_normal();
    if (ec) probe = std::filesystem::path(targetPath);
    if (!probe.parent_path().empty()) probe = probe.parent_path();
    while (!probe.empty() && (!std::filesystem::exists(probe, ec) || ec)) {
        auto up = probe.parent_path();
        if (up == probe) break;
        probe = up;
    }
    std::wstring probeStr = probe.empty() ? std::filesystem::path(targetPath).root_path().wstring() : probe.wstring();
    wchar_t volRootBuf[MAX_PATH] = {};
    std::wstring volRoot = probe.root_path().wstring();
    if (!probeStr.empty() && GetVolumePathNameW(probeStr.c_str(), volRootBuf, ARRAYSIZE(volRootBuf))) {
        volRoot = core::ensureTrailingBackslash(volRootBuf);
    }
    if (!volRoot.empty()) {
        if (GetDriveTypeW(volRoot.c_str()) == DRIVE_REMOTE) {
            setErr(outError, L"Network drives cannot host native-boot virtual disks (" + volRoot + L"). Choose a local NTFS drive.");
            return false;
        }
        if (core::isWinPeEnvironment() && core::isWinPeRamdiskPath(volRoot)) {
            setErr(outError, L"Cannot create or host a native-boot virtual disk on the volatile WinPE RAMDisk (" + volRoot + L"). Choose a local NTFS drive.");
            return false;
        }
        if (core::isBitLockerProtected(volRoot)) {
            setErr(outError, L"Host drive " + volRoot + L" is BitLocker-encrypted. Disable or decrypt BitLocker before creating a native-boot virtual disk there.");
            return false;
        }
        if (!core::isVolumeNTFS(volRoot)) {
            setErr(outError, L"Host drive " + volRoot +
                             L" is NOT formatted as NTFS.\nWindows requires an NTFS drive for virtual disks (FAT32 fails at 4 GB and exFAT cannot boot).");
            LOG_ERR(L"Blocked VHDX creation on non-NTFS volume: " + volRoot + L" (" + targetPath + L")");
            return false;
        }
        if (requiredMinFreeBytes > 0) {
            uint64_t freeBytes = core::getFreeSpaceBytes(volRoot);
            if (freeBytes < requiredMinFreeBytes) {
                setErr(outError, L"Not enough free space on " + volRoot + L" (" + core::formatBytes(freeBytes) +
                                 L" free, need at least " + core::formatBytes(requiredMinFreeBytes) + L").");
                return false;
            }
        }
    }
    return true;
}

static bool initializeDiskGptNtfs(const std::wstring& path, bool isGpt = true, std::wstring* outError = nullptr) {
    if (outError) outError->clear();
    LOG_INFO(L"Formatting new VHD/VHDX with " + std::wstring(isGpt ? L"GPT" : L"MBR") + L" + NTFS: " + path);

    auto appendFormatCommands = [isGpt](std::wstringstream& ss) {
        ss << L"online disk noerr\n"
           << L"attributes disk clear readonly noerr\n"
           << L"clean\n";
        if (isGpt) {
            ss << L"convert gpt\n"
               << L"create partition primary\n";
        } else {
            ss << L"convert mbr\n"
               << L"create partition primary\n"
               << L"active\n";
        }
        ss << L"attributes volume clear readonly noerr\n"
           << L"attributes volume clear nodefaultdriveletter noerr\n"
           << L"format quick fs=ntfs label=\"VHD_OS\" override\n"
           << L"remove noerr\n";
    };
    auto reportFormatFailure = [&](const core::ProcessResult& res) {
        std::wstring detail = core::extractProcessDetail(res);
        if (outError) {
            *outError = L"diskpart formatting failed (exit " + std::to_wstring(res.exitCode) + L")" +
                        (detail.empty() ? L"" : (L": " + detail));
        }
        LOG_ERR(L"diskpart formatting failed (" + std::to_wstring(res.exitCode) + L"): " + res.stderrStr + L" " + res.stdoutStr);
    };

    bool formattedViaDiskNum = false;
    DWORD attachRet = ERROR_INVALID_PARAMETER;
    HANDLE hInitVhd = openVirtualDiskForAttach(path, false, attachRet);
    if (attachRet == ERROR_SUCCESS && hInitVhd != INVALID_HANDLE_VALUE) {
        core::VirtualDiskGuard initGuard(hInitVhd);
        initGuard.setVdiskPath(path);
        ATTACH_VIRTUAL_DISK_PARAMETERS ap = {};
        ap.Version = ATTACH_VIRTUAL_DISK_VERSION_1;
        attachRet = AttachVirtualDisk(hInitVhd, nullptr, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER, 0, &ap, nullptr);
        if (attachRet == ERROR_SUCCESS) {
            initGuard.setAttached(true);
            std::vector<wchar_t> physPath(1024, 0);
            DWORD physRet = ERROR_NOT_READY;
            for (int r = 0; r < 25; ++r) {
                ULONG physSz = static_cast<ULONG>(physPath.size() * sizeof(wchar_t));
                physRet = GetVirtualDiskPhysicalPath(hInitVhd, &physSz, physPath.data());
                if (physRet == ERROR_SUCCESS) break;
                Sleep(150);
            }
            uint32_t diskNum = 0;
            if (physRet == ERROR_SUCCESS && parsePhysicalDriveNumber(physPath.data(), diskNum)) {
                // ASCII-only diskpart script avoids ACP encoding failures on non-ANSI Unicode VHDX paths
                std::wstringstream dp;
                dp << L"select disk " << diskNum << L"\n";
                appendFormatCommands(dp);
                dp << L"exit\n";
                auto res = core::runDiskpartScript(dp.str(), L"vhdbootmgr_fmt");
                HANDLE hPhys = CreateFileW((L"\\\\.\\PhysicalDrive" + std::to_wstring(diskNum)).c_str(),
                                           GENERIC_READ | GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                                           nullptr, OPEN_EXISTING, 0, nullptr);
                if (hPhys != INVALID_HANDLE_VALUE) {
                    FlushFileBuffers(hPhys);
                    CloseHandle(hPhys);
                }
                initGuard.detach();
                if (res.exitCode != 0) {
                    reportFormatFailure(res);
                    return false;
                }
                formattedViaDiskNum = true;
            }
            if (!formattedViaDiskNum) {
                initGuard.detach();
            }
        }
    }

    if (!formattedViaDiskNum) {
        if (!core::isAnsiCodepageRepresentable(path)) {
            if (outError) {
                *outError = L"Cannot initialize virtual disk via diskpart because its path contains characters unsupported by the current Windows ANSI codepage: " + path;
            }
            return false;
        }
        std::wstringstream script;
        script << L"select vdisk file=\"" << path << L"\"\n";
        script << L"attach vdisk\n";
        appendFormatCommands(script);
        script << L"detach vdisk noerr\n";
        script << L"exit\n";

        auto res = core::runDiskpartScript(script.str(), L"vhdbootmgr_fmt");
        if (res.exitCode != 0) {
            reportFormatFailure(res);
            return false;
        }
    }

    // Verify virtual disk is completely detached before returning
    HANDLE hDet = INVALID_HANDLE_VALUE;
    DWORD openRet = openVirtualDiskReadOnlyWithFallback(
        path,
        static_cast<VIRTUAL_DISK_ACCESS_MASK>(VIRTUAL_DISK_ACCESS_DETACH | VIRTUAL_DISK_ACCESS_GET_INFO),
        OPEN_VIRTUAL_DISK_FLAG_NO_PARENTS,
        hDet);
    DWORD dr = openRet;
    if (openRet == ERROR_SUCCESS && hDet != INVALID_HANDLE_VALUE) {
        core::HandleGuard hg(hDet);
        dr = detachVirtualDiskHandleWithRetry(hDet, 12, 250);
    }

    if (dr != ERROR_SUCCESS && dr != ERROR_NOT_READY && dr != ERROR_DEV_NOT_EXIST) {
        LOG_WARN(L"VirtDisk detach after GPT/NTFS format returned error " + std::to_wstring(dr) + L"; retrying diskpart detach...");
        auto detRes = runDiskpartDetachVhd(path, L"vhdbootmgr_fmt_det");
        if (detRes.exitCode != 0) {
            VhdxNode checkNode;
            if (!VhdxManager::instance().queryVhdxInfo(path, checkNode) || checkNode.isAttached) {
                if (outError) {
                    *outError = L"Virtual disk remained attached after formatting (VirtDisk error " +
                                std::to_wstring(dr) + L", diskpart exit " + std::to_wstring(detRes.exitCode) + L").";
                }
                LOG_ERR(L"Virtual disk remained attached after formatting (VirtDisk error " + std::to_wstring(dr) +
                        L", diskpart exit " + std::to_wstring(detRes.exitCode) + L"): " + path);
                return false;
            }
        }
    }

    LOG_INFO(L"Diskpart formatted VHDX with " + std::wstring(isGpt ? L"GPT" : L"MBR") + L"+NTFS successfully: " + path);
    return true;
}

static bool createBaseVhdxImpl(const std::wstring& rawPath,
                               uint64_t sizeBytes,
                               bool isFixed,
                               bool formatGptNtfs,
                               bool isGpt,
                               std::vector<std::wstring>& customSearchDirs,
                               std::wstring* outError) {
    if (rawPath.empty()) {
        setErr(outError, L"Target VHDX path cannot be empty.");
        return false;
    }

    std::error_code ecAbsPath;
    std::filesystem::path absPathObj = std::filesystem::absolute(rawPath, ecAbsPath);
    std::wstring path = ecAbsPath ? rawPath : absPathObj.lexically_normal().wstring();

    if (core::isWinPeRamdiskPath(path)) {
        setErr(outError, L"Cannot create a virtual disk on the volatile WinPE RAMDisk (X:). Choose a physical drive instead.");
        LOG_ERR(L"CreateVHDX blocked on WinPE RAMDisk path: " + path);
        return false;
    }

    const uint64_t minBytes = 1024ULL * 1024ULL;
    const uint64_t minFormatBytes = 16ULL * 1024ULL * 1024ULL;
    const uint64_t maxVhdBytes = 2040ULL * 1024ULL * 1024ULL * 1024ULL;
    const uint64_t maxVhdxBytes = 65536ULL * 1024ULL * 1024ULL * 1024ULL;
    bool legacyVhd = core::hasExtensionIgnoreCase(path, L".vhd");
    if (sizeBytes < minBytes) {
        setErr(outError, L"Virtual disk size must be at least 1 MB.");
        return false;
    }
    if (formatGptNtfs && sizeBytes < minFormatBytes) {
        setErr(outError, L"Partitioning and NTFS formatting require at least 16 MB.");
        return false;
    }
    if (legacyVhd && sizeBytes > maxVhdBytes) {
        setErr(outError, L"Legacy .vhd format supports at most 2040 GB.");
        return false;
    }
    if (!legacyVhd && sizeBytes > maxVhdxBytes) {
        setErr(outError, L"VHDX format supports at most 64 TB (65536 GB).");
        return false;
    }

    if (!validateHostVolumeForVhdxCreation(path, isFixed ? sizeBytes : (16ULL * 1024 * 1024), outError)) {
        return false;
    }

    std::error_code ecExist;
    if (std::filesystem::exists(path, ecExist)) {
        setErr(outError, L"File already exists: " + path);
        LOG_ERR(L"CreateVirtualDisk aborted: file already exists: " + path);
        return false;
    }

    LOG_INFO(std::wstring(isFixed ? L"Creating Fixed " : L"Creating Dynamic ") +
             (legacyVhd ? L"VHD: " : L"VHDX: ") + path + L" (" + std::to_wstring(sizeBytes) + L" bytes)");

    auto parentDir = std::filesystem::path(path).parent_path();
    if (!parentDir.empty()) {
        std::error_code ecDir;
        std::filesystem::create_directories(parentDir, ecDir);
    }

    VIRTUAL_STORAGE_TYPE storageType = getStorageTypeForPath(path);
    CREATE_VIRTUAL_DISK_FLAG flags = isFixed
        ? CREATE_VIRTUAL_DISK_FLAG_FULL_PHYSICAL_ALLOCATION
        : CREATE_VIRTUAL_DISK_FLAG_NONE;

    CREATE_VIRTUAL_DISK_PARAMETERS params = {};
    params.Version = CREATE_VIRTUAL_DISK_VERSION_2;
    params.Version2.MaximumSize = sizeBytes;
    params.Version2.BlockSizeInBytes = 0;
    params.Version2.SectorSizeInBytes = 0;

    HANDLE hVhd = INVALID_HANDLE_VALUE;
    DWORD ret = CreateVirtualDisk(&storageType,
                                  path.c_str(),
                                  VIRTUAL_DISK_ACCESS_NONE,
                                  nullptr,
                                  flags,
                                  0,
                                  &params,
                                  nullptr,
                                  &hVhd);

    if (ret != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        CREATE_VIRTUAL_DISK_PARAMETERS params1 = {};
        params1.Version = CREATE_VIRTUAL_DISK_VERSION_1;
        params1.Version1.MaximumSize = sizeBytes;
        params1.Version1.BlockSizeInBytes = 0;
        params1.Version1.SectorSizeInBytes = 0;
        ret = CreateVirtualDisk(&storageType,
                                path.c_str(),
                                VIRTUAL_DISK_ACCESS_ALL,
                                nullptr,
                                flags,
                                0,
                                &params1,
                                nullptr,
                                &hVhd);
    }

    if (ret != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        setErr(outError, L"Could not create virtual disk: " + core::formatWin32ErrorSummary(ret));
        LOG_ERR(L"CreateVirtualDisk failed with error: " + std::to_wstring(ret));
        return false;
    }

    CloseHandle(hVhd);

    if (formatGptNtfs) {
        std::wstring initErr;
        if (!initializeDiskGptNtfs(path, isGpt, &initErr)) {
            // Ensure virtual disk is cleanly detached (with sharing-violation retries) before deleting partial file
            VhdxManager::instance().detachVhdx(path);
            bool deleted = (DeleteFileW(path.c_str()) != FALSE);
            std::wstring detail = initErr.empty() ? L"Partitioning/formatting via diskpart failed" : initErr;
            setErr(outError, deleted
                ? (detail + L"; incomplete virtual disk removed. See vhdbootmgr.log for details.")
                : (detail + L"; also failed removing incomplete file " + path));
            return false;
        }
    }
    if (!parentDir.empty()) {
        registerCustomSearchDir(customSearchDirs, parentDir.wstring());
    }

    LOG_INFO(std::wstring(isFixed ? L"Fixed" : L"Dynamic") + L" virtual disk created successfully: " + path);
    return true;
}

bool VhdxManager::createFixedVhdx(const std::wstring& path, uint64_t sizeBytes, bool formatGptNtfs, bool isGpt, std::wstring* outError) {
    return createBaseVhdxImpl(path, sizeBytes, true, formatGptNtfs, isGpt, m_customSearchDirs, outError);
}

bool VhdxManager::createDynamicVhdx(const std::wstring& path, uint64_t sizeBytes, bool formatGptNtfs, bool isGpt, std::wstring* outError) {
    return createBaseVhdxImpl(path, sizeBytes, false, formatGptNtfs, isGpt, m_customSearchDirs, outError);
}

static bool validateDifferencingParentSafety(const VhdxNode& parentNode,
                                           const std::wstring& actionVerb,
                                           std::wstring* outError) {
    if (parentNode.linkStatus == LinkStatus::ACTIVE_BOOT_OS) {
        if (outError) {
            *outError = L"Blocked for safety: cannot " + actionVerb +
                        L" the currently running Windows virtual disk as a sandbox base.";
        }
        return false;
    }
    if (parentNode.isAttached) {
        if (outError) {
            *outError = L"Blocked for safety: parent virtual disk is currently attached/mounted (" +
                        parentNode.fullPath +
                        L"). Detach ([U]) the parent before " + actionVerb + L" a differencing child.";
        }
        return false;
    }
    return true;
}

bool VhdxManager::createDifferencingChild(const std::wstring& parentPath, const std::wstring& childPath, std::wstring* outError) {
    LOG_INFO(L"Creating Differencing child: " + childPath + L" with parent: " + parentPath);

    if (parentPath.empty() || childPath.empty()) {
        setErr(outError, L"Parent or child path cannot be empty.");
        return false;
    }
    if (core::isWinPeRamdiskPath(childPath)) {
        setErr(outError, L"Cannot create a differencing sandbox on the volatile WinPE RAMDisk (X:). Choose a physical drive instead.");
        LOG_ERR(L"CreateDifferencing blocked on WinPE RAMDisk path: " + childPath);
        return false;
    }
    if (!validateHostVolumeForVhdxCreation(childPath, 16ULL * 1024 * 1024, outError)) {
        return false;
    }
    std::error_code ecParent;
    if (!std::filesystem::is_regular_file(parentPath, ecParent) || ecParent) {
        setErr(outError, L"Parent virtual disk does not exist or is not a regular file: " + parentPath);
        LOG_ERR(L"CreateDifferencing failed: parent invalid: " + parentPath);
        return false;
    }
    std::wstring absParent = std::filesystem::absolute(parentPath, ecParent).lexically_normal().wstring();
    if (ecParent || absParent.empty()) absParent = parentPath;

    if (core::canonicalizeExistingPathLower(absParent) == core::canonicalizeExistingPathLower(childPath)) {
        setErr(outError, L"Child path cannot be identical to parent path.");
        return false;
    }
    if (!sameDiskFormatFamily(absParent, childPath)) {
        setErr(outError, L"Format mismatch: parent and differencing child must share the same format (.vhdx with .vhdx, or .vhd with .vhd).");
        LOG_ERR(L"CreateDifferencing blocked: format mismatch between " + absParent + L" and " + childPath);
        return false;
    }
    std::error_code ecChildExist;
    if (std::filesystem::exists(childPath, ecChildExist)) {
        setErr(outError, L"Child file already exists: " + childPath);
        return false;
    }

    VhdxNode parentNode;
    if (!queryVhdxInfo(absParent, parentNode)) {
        setErr(outError, L"Parent file is not a valid/readable virtual disk: " + absParent);
        return false;
    }
    if (!validateDifferencingParentSafety(parentNode, L"lock", outError)) {
        return false;
    }

    auto childDir = std::filesystem::path(childPath).parent_path();
    if (!childDir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(childDir, ec);
    }

    // Ensure Parent has FILE_ATTRIBUTE_READONLY set to preserve integrity
    DWORD parentAttrs = GetFileAttributesW(absParent.c_str());
    bool parentWasRo = (parentAttrs != INVALID_FILE_ATTRIBUTES && (parentAttrs & FILE_ATTRIBUTE_READONLY));
    if (parentAttrs != INVALID_FILE_ATTRIBUTES && !parentWasRo) {
        SetFileAttributesW(absParent.c_str(), parentAttrs | FILE_ATTRIBUTE_READONLY);
        LOG_INFO(L"Marked parent VHDX as Read-Only: " + absParent);
    }

    VIRTUAL_STORAGE_TYPE storageType = getStorageTypeForPath(childPath);

    CREATE_VIRTUAL_DISK_PARAMETERS params = {};
    params.Version = CREATE_VIRTUAL_DISK_VERSION_2;
    params.Version2.ParentPath = absParent.c_str();

    HANDLE hVhd = INVALID_HANDLE_VALUE;
    DWORD ret = CreateVirtualDisk(&storageType,
                                  childPath.c_str(),
                                  VIRTUAL_DISK_ACCESS_NONE,
                                  nullptr,
                                  CREATE_VIRTUAL_DISK_FLAG_NONE,
                                  0,
                                  &params,
                                  nullptr,
                                  &hVhd);

    if (ret != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        CREATE_VIRTUAL_DISK_PARAMETERS params1 = {};
        params1.Version = CREATE_VIRTUAL_DISK_VERSION_1;
        params1.Version1.ParentPath = absParent.c_str();
        ret = CreateVirtualDisk(&storageType,
                                childPath.c_str(),
                                VIRTUAL_DISK_ACCESS_ALL,
                                nullptr,
                                CREATE_VIRTUAL_DISK_FLAG_NONE,
                                0,
                                &params1,
                                nullptr,
                                &hVhd);
    }

    if (ret != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        if (parentAttrs != INVALID_FILE_ATTRIBUTES && !parentWasRo) {
            SetFileAttributesW(absParent.c_str(), parentAttrs);
        }
        setErr(outError, L"Could not create sandbox copy: " + core::formatWin32ErrorSummary(ret));
        LOG_ERR(L"CreateVirtualDisk (Differencing) failed: " + std::to_wstring(ret));
        return false;
    }

    CloseHandle(hVhd);
    if (!childDir.empty()) {
        addSearchDir(childDir.wstring());
    }
    LOG_INFO(L"Differencing child created successfully: " + childPath);
    return true;
}

bool VhdxManager::resetDifferencingChild(const std::wstring& childPath, std::wstring* outError) {
    LOG_INFO(L"Resetting Differencing Sandbox: " + childPath);

    VhdxNode node;
    if (!queryVhdxInfo(childPath, node)) {
        setErr(outError, L"Failed to inspect VHDX info for " + childPath);
        LOG_ERR(L"Cannot reset: failed to query VHDX info for " + childPath);
        return false;
    }

    if (node.type != VhdxType::DIFFERENCING) {
        setErr(outError, L"Reset is only valid for Differencing child VHDXs.");
        LOG_ERR(L"Cannot reset: file is not a differencing child: " + childPath);
        return false;
    }

    if (node.linkStatus == LinkStatus::ACTIVE_BOOT_OS) {
        setErr(outError, L"Blocked for safety: cannot reset the virtual disk that Windows is currently running from.");
        LOG_ERR(L"SECURITY GUARD: Cannot reset VHDX that belongs to currently booted OS!");
        return false;
    }

    if (hasLocalChildren(childPath)) {
        setErr(outError, L"Blocked: other sandbox copies depend on this disk.\nResetting it would break every sandbox copy layered below it.");
        LOG_ERR(L"HARD BLOCK: Refused resetting intermediate node with children: " + childPath);
        return false;
    }

    std::wstring parentPath = resolveParentPath(childPath, node.parentPath);
    if (parentPath.empty()) {
        setErr(outError, L"Cannot reset: parent path metadata is empty.");
        LOG_ERR(L"Cannot reset: parent path unknown for " + childPath);
        return false;
    }

    // Verify parent exists, is detached/offline, and opens BEFORE deleting the child sandbox!
    std::error_code ecParent;
    if (!std::filesystem::exists(parentPath, ecParent) || ecParent) {
        setErr(outError, L"Cannot reset safely: parent VHDX is missing at " + parentPath +
                         L"\nRelink parent ([L]) first before resetting.");
        LOG_ERR(L"Aborted reset: missing parent " + parentPath + L" (preserving child " + childPath + L")");
        return false;
    }
    VhdxNode parentNode;
    if (!queryVhdxInfo(parentPath, parentNode)) {
        setErr(outError, L"Cannot reset safely: parent VHDX cannot be inspected: " + parentPath);
        LOG_ERR(L"Aborted reset: unreadable parent " + parentPath);
        return false;
    }
    if (parentNode.isAttached || parentNode.linkStatus == LinkStatus::ACTIVE_BOOT_OS) {
        setErr(outError, L"Cannot reset safely: parent VHDX is currently attached or booted (" + parentPath +
                         L"). Unmount the parent first.");
        LOG_ERR(L"Aborted reset: parent VHDX is currently attached/active: " + parentPath);
        return false;
    }

    if (node.isAttached && !detachVhdx(childPath, outError)) {
        return false;
    }

    // Stage fresh differencing disk beside childPath BEFORE deleting old child so CreateVirtualDisk failure never loses childPath
    std::filesystem::path cpFs(childPath);
    std::wstring tmpExt = cpFs.extension().wstring();
    std::wstring tmpChild = (cpFs.parent_path() /
        (cpFs.stem().wstring() + L".reset_tmp_" + std::to_wstring(GetCurrentProcessId()) + tmpExt)).wstring();
    SetFileAttributesW(tmpChild.c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(tmpChild.c_str());

    if (!createDifferencingChild(parentPath, tmpChild, outError)) {
        DeleteFileW(tmpChild.c_str());
        return false;
    }

    DWORD childOrigAttrs = INVALID_FILE_ATTRIBUTES;
    bool wasChildRo = false;
    clearReadOnlyAttr(childPath, childOrigAttrs, wasChildRo);

    if (!MoveFileExW(tmpChild.c_str(), childPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DWORD err = GetLastError();
        DeleteFileW(tmpChild.c_str());
        restoreAttributesIfNeeded(childPath, childOrigAttrs, wasChildRo);
        setErr(outError, L"Could not replace sandbox file during reset: " + core::formatWin32ErrorSummary(err));
        LOG_ERR(L"Failed replacing child VHDX for reset, error: " + std::to_wstring(err));
        return false;
    }
    LOG_INFO(L"Differencing sandbox reset safely: " + childPath);
    return true;
}

bool VhdxManager::relinkDifferencingParent(const std::wstring& childPath, const std::wstring& parentPath, std::wstring* outError) {
    LOG_INFO(L"Relinking differencing child: " + childPath + L" -> parent: " + parentPath);

    if (childPath.empty() || parentPath.empty()) {
        setErr(outError, L"Child or parent path cannot be empty.");
        LOG_ERR(L"Relink failed: empty child or parent path");
        return false;
    }
    std::wstring canonChild = core::canonicalizeExistingPathLower(childPath);
    std::wstring canonParent = core::canonicalizeExistingPathLower(parentPath);
    if (!canonChild.empty() && !canonParent.empty() && canonChild == canonParent) {
        setErr(outError, L"A differencing VHDX cannot be linked to itself as parent.");
        return false;
    }
    // Check up to 16 hops for ancestor cycle (childPath cannot appear in parentPath's parent chain)
    if (!canonChild.empty()) {
        std::wstring ancCur = parentPath;
        for (int hop = 0; hop < 16 && !ancCur.empty(); ++hop) {
            std::wstring canonAnc = core::canonicalizeExistingPathLower(ancCur);
            if (!canonAnc.empty() && canonAnc == canonChild) {
                setErr(outError, L"Circular link loop: selected parent already depends on this sandbox copy.");
                return false;
            }
            VhdxNode ancNode;
            if (!queryVhdxInfo(ancCur, ancNode) || ancNode.type != VhdxType::DIFFERENCING || ancNode.parentPath.empty()) {
                break;
            }
            ancCur = resolveParentPath(ancCur, ancNode.parentPath);
        }
    }
    if (!sameDiskFormatFamily(childPath, parentPath)) {
        setErr(outError, L"Format mismatch: child and parent must both be .vhdx or both .vhd.");
        return false;
    }

    std::error_code ecParent;
    if (!std::filesystem::is_regular_file(parentPath, ecParent) || ecParent) {
        setErr(outError, L"Parent path does not exist or is not a file: " + parentPath);
        LOG_ERR(L"Relink failed: invalid parent path on disk: " + parentPath);
        return false;
    }
    std::wstring absParent = std::filesystem::absolute(parentPath, ecParent).lexically_normal().wstring();
    if (ecParent || absParent.empty()) absParent = parentPath;

    VhdxNode parentNode;
    if (!queryVhdxInfo(absParent, parentNode)) {
        setErr(outError, L"Selected parent file is not a valid virtual disk: " + absParent);
        return false;
    }
    if (!validateDifferencingParentSafety(parentNode, L"link a sandbox copy onto", outError)) {
        return false;
    }

    VhdxNode childNode;
    if (!queryVhdxInfo(childPath, childNode)) {
        setErr(outError, L"Failed to inspect child virtual disk: " + childPath);
        return false;
    }
    if (childNode.type != VhdxType::DIFFERENCING) {
        setErr(outError, L"Relink applies only to Differencing sandboxes.");
        return false;
    }
    if (childNode.linkStatus == LinkStatus::ACTIVE_BOOT_OS) {
        setErr(outError, L"Blocked for safety: cannot relink the currently running Windows virtual disk.");
        return false;
    }
    if (childNode.isAttached && !detachVhdx(childPath, outError)) {
        return false;
    }

    DWORD childAttrs = INVALID_FILE_ATTRIBUTES;
    bool wasChildReadOnly = false;
    clearReadOnlyAttr(childPath, childAttrs, wasChildReadOnly);

    VIRTUAL_STORAGE_TYPE storageType = getStorageTypeForPath(childPath);

    OPEN_VIRTUAL_DISK_PARAMETERS openParams = {};
    openParams.Version = OPEN_VIRTUAL_DISK_VERSION_1;
    openParams.Version1.RWDepth = 1;

    HANDLE hChild = INVALID_HANDLE_VALUE;
    DWORD ret = OpenVirtualDisk(&storageType,
                                childPath.c_str(),
                                VIRTUAL_DISK_ACCESS_METAOPS,
                                OPEN_VIRTUAL_DISK_FLAG_NO_PARENTS,
                                &openParams,
                                &hChild);

    if (ret != ERROR_SUCCESS || hChild == INVALID_HANDLE_VALUE) {
        ret = OpenVirtualDisk(&storageType,
                              childPath.c_str(),
                              VIRTUAL_DISK_ACCESS_ALL,
                              OPEN_VIRTUAL_DISK_FLAG_NO_PARENTS,
                              &openParams,
                              &hChild);
    }

    if (ret != ERROR_SUCCESS || hChild == INVALID_HANDLE_VALUE) {
        restoreAttributesIfNeeded(childPath, childAttrs, wasChildReadOnly);
        setErr(outError, L"Could not open sandbox file to update link: " + core::formatWin32ErrorSummary(ret));
        LOG_ERR(L"OpenVirtualDisk failed for relink on " + childPath + L", error: " + std::to_wstring(ret));
        return false;
    }

    core::HandleGuard guard(hChild);

    SET_VIRTUAL_DISK_INFO setInfo = {};
    setInfo.Version = SET_VIRTUAL_DISK_INFO_PARENT_PATH;
    setInfo.ParentFilePath = absParent.c_str();

    DWORD setRes = SetVirtualDiskInformation(hChild, &setInfo);
    if (setRes != ERROR_SUCCESS) {
        restoreAttributesIfNeeded(childPath, childAttrs, wasChildReadOnly);
        std::wstring hint;
        if (setRes == static_cast<DWORD>(0xC03A000Eu)) {
            hint = L" (The base image changed after this sandbox was created; use [R] Reset to rebuild a fresh sandbox copy.)";
        }
        setErr(outError, L"Could not update link to base image: " + core::formatWin32ErrorSummary(setRes) + hint);
        LOG_ERR(L"SetVirtualDiskInformation(PARENT_PATH) failed: " + std::to_wstring(setRes));
        return false;
    }

    restoreAttributesIfNeeded(childPath, childAttrs, wasChildReadOnly);

    // Ensure parent is marked Read-Only to safeguard child differencing chains
    DWORD pAttrs = GetFileAttributesW(absParent.c_str());
    if (pAttrs != INVALID_FILE_ATTRIBUTES && !(pAttrs & FILE_ATTRIBUTE_READONLY)) {
        SetFileAttributesW(absParent.c_str(), pAttrs | FILE_ATTRIBUTE_READONLY);
        LOG_INFO(L"Ensured parent VHDX is marked Read-Only: " + absParent);
    }

    LOG_INFO(L"Successfully relinked differencing child " + childPath + L" to parent: " + absParent);
    return true;
}

bool VhdxManager::relinkChildrenOfParent(const std::wstring& parentPath, std::wstring* outError) {
    if (parentPath.empty()) return true;
    std::wstring canonParent = core::canonicalizeExistingPathLower(parentPath);

    VhdxNode parentInfo;
    bool hasParentInfo = queryVhdxInfo(parentPath, parentInfo);

    std::vector<std::wstring> searchDirs;
    std::wstring pDir = std::filesystem::path(parentPath).parent_path().wstring();
    if (!pDir.empty()) searchDirs.push_back(pDir);
    auto roots = scanAndBuildTree(searchDirs);
    std::vector<std::shared_ptr<VhdxNode>> flat;
    flattenNodes(roots, flat);

    bool allOk = true;
    std::wstring errs;
    for (const auto& node : flat) {
        if (node->type != VhdxType::DIFFERENCING) continue;

        std::wstring rawNodeParent = resolveParentPath(node->fullPath, node->parentPath);
        std::wstring nodeParent = core::canonicalizeExistingPathLower(rawNodeParent);
        bool pathMatch = (!canonParent.empty() && !nodeParent.empty() && nodeParent == canonParent);
        bool pointsElsewhere = (!pathMatch && isExistingLocalPath(rawNodeParent));
        bool sameSiblingChain = (hasParentInfo &&
                                 parentInfo.type == VhdxType::DIFFERENCING &&
                                 !IsEqualGUID(parentInfo.parentUniqueId, GUID_NULL) &&
                                 IsEqualGUID(node->parentUniqueId, parentInfo.parentUniqueId));
        bool idMatch = (hasParentInfo &&
                        !pointsElsewhere &&
                        !sameSiblingChain &&
                        !IsEqualGUID(parentInfo.uniqueId, GUID_NULL) &&
                        !IsEqualGUID(node->parentUniqueId, GUID_NULL) &&
                        IsEqualGUID(parentInfo.uniqueId, node->parentUniqueId));

        if (pathMatch || idMatch) {
            LOG_INFO(L"Auto-relinking child differencing sandbox after parent modification: " + node->fullPath);
            std::wstring relinkErr;
            if (!relinkDifferencingParent(node->fullPath, parentPath, &relinkErr)) {
                allOk = false;
                LOG_WARN(L"Auto-relink failed for " + node->fullPath + L": " + relinkErr);
                if (!errs.empty()) errs += L"\n";
                errs += node->fileName + L": " + (relinkErr.empty() ? L"relink failed" : relinkErr);
            }
        }
    }
    if (!allOk && outError) *outError = errs;
    return allOk;
}

bool VhdxManager::compactVhdx(const std::wstring& path, std::wstring* outError) {
    LOG_INFO(L"Compacting VHDX: " + path);

    VhdxNode node;
    if (!queryVhdxInfo(path, node)) {
        setErr(outError, L"Failed to inspect virtual disk: " + path);
        return false;
    }
    if (node.linkStatus == LinkStatus::ACTIVE_BOOT_OS) {
        setErr(outError, L"Blocked for safety: cannot compact the virtual disk that Windows is currently running from.");
        LOG_ERR(L"SECURITY GUARD: Cannot compact currently booted VHDX!");
        return false;
    }
    if (node.type == VhdxType::FIXED) {
        setErr(outError, L"Fixed-size virtual disks always reserve their full size and cannot be compacted.");
        return false;
    }
    if (hasLocalChildren(path)) {
        setErr(outError, L"Blocked: linked sandbox copies depend on this base image.\nCompacting updates internal disk IDs and would break those sandboxes.");
        LOG_ERR(L"Blocked compact on parent VHDX with active children: " + path);
        return false;
    }
    if (node.isAttached) {
        setErr(outError, L"Virtual disk is currently mounted. Press [U] to unmount it before compacting.");
        return false;
    }

    DWORD origAttrs = INVALID_FILE_ATTRIBUTES;
    bool wasRo = false;
    if (!clearReadOnlyAttr(path, origAttrs, wasRo)) {
        setErr(outError, L"Could not unlock Read-Only before compacting: " + core::formatWin32ErrorSummary(GetLastError()));
        return false;
    }

    VIRTUAL_STORAGE_TYPE storageType = getStorageTypeForPath(path);
    OPEN_VIRTUAL_DISK_PARAMETERS openParams = {};
    openParams.Version = OPEN_VIRTUAL_DISK_VERSION_1;
    openParams.Version1.RWDepth = 1;

    HANDLE hVhd = INVALID_HANDLE_VALUE;
    DWORD ret = OpenVirtualDisk(&storageType,
                                path.c_str(),
                                static_cast<VIRTUAL_DISK_ACCESS_MASK>(
                                    VIRTUAL_DISK_ACCESS_ATTACH_RO | VIRTUAL_DISK_ACCESS_DETACH |
                                    VIRTUAL_DISK_ACCESS_METAOPS | VIRTUAL_DISK_ACCESS_GET_INFO),
                                OPEN_VIRTUAL_DISK_FLAG_NONE,
                                &openParams,
                                &hVhd);

    if (ret != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        restoreAttributesIfNeeded(path, origAttrs, wasRo);
        setErr(outError, L"Could not open virtual disk to compact: " + core::formatWin32ErrorSummary(ret));
        LOG_ERR(L"OpenVirtualDisk failed for compact: " + std::to_wstring(ret));
        return false;
    }

    core::VirtualDiskGuard guard(hVhd);
    guard.setVdiskPath(path);
    if (wasRo) {
        guard.setRestoreAttributes(path, origAttrs);
    }

    // File-system-aware compact requires temporary Read-Only attach without a drive letter (avoids Explorer/AV locks)
    ATTACH_VIRTUAL_DISK_PARAMETERS attachParams = {};
    attachParams.Version = ATTACH_VIRTUAL_DISK_VERSION_1;
    ATTACH_VIRTUAL_DISK_FLAG roCompactFlags = static_cast<ATTACH_VIRTUAL_DISK_FLAG>(
        ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY | ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
    DWORD attachRet = AttachVirtualDisk(hVhd, nullptr, roCompactFlags, 0, &attachParams, nullptr);
    if (attachRet == ERROR_SUCCESS) {
        guard.setAttached(true);
        // WinPE OfflineAll SAN policy keeps newly attached disks Offline; online it for FS-aware trim
        std::vector<wchar_t> physPath(512, 0);
        for (int retry = 0; retry < 15; ++retry) {
            ULONG physSize = static_cast<ULONG>(physPath.size() * sizeof(wchar_t));
            if (GetVirtualDiskPhysicalPath(hVhd, &physSize, physPath.data()) == ERROR_SUCCESS) {
                uint32_t diskNum = 0;
                if (parsePhysicalDriveNumber(physPath.data(), diskNum)) {
                    std::wstringstream onScript;
                    onScript << L"select disk " << diskNum << L"\nonline disk noerr\nexit\n";
                    core::runDiskpartScript(onScript.str(), L"vhdbootmgr_compact_online");
                    disk::updateDiskProperties(diskNum);
                }
                break;
            }
            Sleep(100);
        }
    } else {
        LOG_WARN(L"AttachVirtualDisk(RO) unavailable during compact (" + std::to_wstring(attachRet) +
                 L"); attempting file-system-agnostic block compact.");
    }

    COMPACT_VIRTUAL_DISK_PARAMETERS compParams = {};
    compParams.Version = COMPACT_VIRTUAL_DISK_VERSION_1;

    ret = CompactVirtualDisk(hVhd, COMPACT_VIRTUAL_DISK_FLAG_NONE, &compParams, nullptr);
    guard.detach();

    // Legacy .vhd or non-NTFS/RAW containers can reject online FS-aware compact; retry pure offline compact
    if (ret != ERROR_SUCCESS && attachRet == ERROR_SUCCESS) {
        LOG_WARN(L"Online FS-aware CompactVirtualDisk failed (" + std::to_wstring(ret) +
                 L"); retrying offline block-level compact.");
        bool unlockedRoAgain = false;
        DWORD attrs2 = INVALID_FILE_ATTRIBUTES;
        clearReadOnlyAttr(path, attrs2, unlockedRoAgain);
        HANDLE hOff = INVALID_HANDLE_VALUE;
        OPEN_VIRTUAL_DISK_PARAMETERS opOff = {};
        opOff.Version = OPEN_VIRTUAL_DISK_VERSION_1;
        opOff.Version1.RWDepth = 1;
        DWORD openOffRet = OpenVirtualDisk(&storageType, path.c_str(),
                                           static_cast<VIRTUAL_DISK_ACCESS_MASK>(VIRTUAL_DISK_ACCESS_METAOPS | VIRTUAL_DISK_ACCESS_GET_INFO),
                                           OPEN_VIRTUAL_DISK_FLAG_NONE, &opOff, &hOff);
        if (openOffRet == ERROR_SUCCESS && hOff != INVALID_HANDLE_VALUE) {
            ret = CompactVirtualDisk(hOff, COMPACT_VIRTUAL_DISK_FLAG_NONE, &compParams, nullptr);
            CloseHandle(hOff);
        }
        restoreAttributesIfNeeded(path, origAttrs, wasRo);
    }

    if (ret != ERROR_SUCCESS) {
        setErr(outError, L"Could not compact virtual disk: " + core::formatWin32ErrorSummary(ret));
        LOG_ERR(L"CompactVirtualDisk failed with error: " + std::to_wstring(ret) +
                (attachRet != ERROR_SUCCESS ? L" (RO attach error=" + std::to_wstring(attachRet) + L")" : L""));
        return false;
    }

    LOG_INFO(L"VHDX compacted successfully: " + path);
    return true;
}

bool VhdxManager::expandVhdx(const std::wstring& path,
                             uint64_t newVirtualSizeBytes,
                             bool extendTrailingNtfs,
                             std::wstring* outError) {
    LOG_INFO(L"Expanding virtual disk: " + path + L" -> " + std::to_wstring(newVirtualSizeBytes) + L" bytes");

    VhdxNode node;
    if (!queryVhdxInfo(path, node)) {
        setErr(outError, L"Failed to inspect virtual disk: " + path);
        return false;
    }
    if (node.linkStatus == LinkStatus::ACTIVE_BOOT_OS) {
        setErr(outError, L"Blocked for safety: cannot expand the currently booted virtual disk.");
        return false;
    }
    if (node.type == VhdxType::DIFFERENCING) {
        setErr(outError, L"Differencing sandbox virtual disks cannot be resized directly.");
        return false;
    }
    if (hasLocalChildren(path)) {
        setErr(outError, L"Blocked: linked sandbox copies depend on this base image. Merge/delete sandboxes before expanding.");
        return false;
    }
    if (node.isAttached) {
        setErr(outError, L"Virtual disk is currently mounted. Press [U] to unmount it before expanding.");
        return false;
    }

    const bool isVhd = core::hasExtensionIgnoreCase(path, L".vhd");
    const uint64_t maxAllowedBytes = isVhd ? (2040ULL * 1024ULL * 1024ULL * 1024ULL)
                                           : (65536ULL * 1024ULL * 1024ULL * 1024ULL);
    if (newVirtualSizeBytes <= node.virtualSizeBytes || newVirtualSizeBytes > maxAllowedBytes) {
        setErr(outError, L"New size must be larger than current virtual size (" +
                         core::formatBytes(node.virtualSizeBytes) + L") and <= " +
                         core::formatBytes(maxAllowedBytes) + L".");
        return false;
    }
    constexpr uint64_t kAlign = 1048576ULL;
    newVirtualSizeBytes = ((newVirtualSizeBytes + kAlign - 1ULL) / kAlign) * kAlign;

    uint64_t reqFree = (node.type == VhdxType::FIXED)
        ? (newVirtualSizeBytes - node.virtualSizeBytes + 16ULL * kAlign)
        : (64ULL * kAlign);
    if (!validateHostVolumeForVhdxCreation(path, reqFree, outError)) {
        return false;
    }

    DWORD origAttrs = INVALID_FILE_ATTRIBUTES;
    bool wasRo = false;
    if (!clearReadOnlyAttr(path, origAttrs, wasRo)) {
        setErr(outError, L"Could not unlock Read-Only before expanding: " + core::formatWin32ErrorSummary(GetLastError()));
        return false;
    }

    VIRTUAL_STORAGE_TYPE storageType = getStorageTypeForPath(path);
    OPEN_VIRTUAL_DISK_PARAMETERS op = {};
    op.Version = OPEN_VIRTUAL_DISK_VERSION_1;
    op.Version1.RWDepth = 1;
    HANDLE hVhd = INVALID_HANDLE_VALUE;
    DWORD ret = OpenVirtualDisk(&storageType, path.c_str(),
                                static_cast<VIRTUAL_DISK_ACCESS_MASK>(
                                    VIRTUAL_DISK_ACCESS_METAOPS | VIRTUAL_DISK_ACCESS_GET_INFO |
                                    VIRTUAL_DISK_ACCESS_ATTACH_RW | VIRTUAL_DISK_ACCESS_DETACH),
                                OPEN_VIRTUAL_DISK_FLAG_NONE, &op, &hVhd);
    if (ret != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        restoreAttributesIfNeeded(path, origAttrs, wasRo);
        setErr(outError, L"Could not open virtual disk to expand: " + core::formatWin32ErrorSummary(ret));
        return false;
    }

    EXPAND_VIRTUAL_DISK_PARAMETERS ep = {};
    ep.Version = EXPAND_VIRTUAL_DISK_VERSION_1;
    ep.Version1.NewSize = newVirtualSizeBytes;
    ret = ExpandVirtualDisk(hVhd, EXPAND_VIRTUAL_DISK_FLAG_NONE, &ep, nullptr);
    if (ret != ERROR_SUCCESS) {
        CloseHandle(hVhd);
        restoreAttributesIfNeeded(path, origAttrs, wasRo);
        setErr(outError, L"ExpandVirtualDisk failed: " + core::formatWin32ErrorSummary(ret));
        return false;
    }

    if (extendTrailingNtfs) {
        core::VirtualDiskGuard exGuard(hVhd);
        exGuard.setVdiskPath(path);
        if (wasRo) exGuard.setRestoreAttributes(path, origAttrs);
        ATTACH_VIRTUAL_DISK_PARAMETERS ap = {};
        ap.Version = ATTACH_VIRTUAL_DISK_VERSION_1;
        DWORD attRet = AttachVirtualDisk(hVhd, nullptr, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER, 0, &ap, nullptr);
        if (attRet != ERROR_SUCCESS) {
            CloseHandle(exGuard.release());
            restoreAttributesIfNeeded(path, origAttrs, wasRo);
            setErr(outError, L"Virtual container expanded, but attaching to extend NTFS partition failed (" +
                             core::formatWin32ErrorSummary(attRet) + L"). Attach and extend via [5]->[C].");
            return false;
        }
        exGuard.setAttached(true);
        std::vector<wchar_t> physPath(512, 0);
        uint32_t diskNum = 0;
        bool gotDisk = false;
        for (int r = 0; r < 20; ++r) {
            ULONG physSz = static_cast<ULONG>(physPath.size() * sizeof(wchar_t));
            if (GetVirtualDiskPhysicalPath(hVhd, &physSz, physPath.data()) == ERROR_SUCCESS &&
                parsePhysicalDriveNumber(physPath.data(), diskNum)) {
                gotDisk = true;
                break;
            }
            Sleep(150);
        }
        std::wstring ntfsErr;
        bool ntfsOk = false;
        if (!gotDisk) {
            ntfsErr = L"Could not resolve attached virtual disk device to extend NTFS partition.";
        } else {
            disk::onlinePhysicalDisk(diskNum);
            auto disks = disk::enumerateDisks();
            bool foundDisk = false;
            for (const auto& dk : disks) {
                if (dk.diskNumber != diskNum) continue;
                foundDisk = true;
                if (dk.partitions.empty()) {
                    ntfsErr = L"Virtual disk has no partitions to extend.";
                    break;
                }
                const disk::PartitionInfo* lastPart = &dk.partitions[0];
                for (const auto& pt : dk.partitions) {
                    if (pt.startingOffset > lastPart->startingOffset) lastPart = &pt;
                }
                bool isNtfs = (lastPart->fsSig == core::FilesystemSignature::NTFS ||
                               core::equalsIgnoreCase(lastPart->fsLabel, L"NTFS"));
                if (!isNtfs) {
                    ntfsErr = L"Trailing partition is not NTFS (e.g. Recovery/Linux/FAT32 sits at the end of the disk).";
                    break;
                }
                uint64_t trailGap = disk::calculateContiguousTrailingGapBytes(dk, lastPart->partitionNumber);
                if (trailGap < 16ULL * kAlign) {
                    ntfsErr = L"Less than 16 MB of contiguous unallocated space follows the trailing NTFS partition.";
                    break;
                }
                std::wstringstream ss;
                ss << L"select disk " << diskNum << L"\n"
                   << L"online disk noerr\n"
                   << L"attributes disk clear readonly noerr\n"
                   << L"select partition " << lastPart->partitionNumber << L"\n"
                   << L"extend\n"
                   << L"exit\n";
                auto dpRes = core::runDiskpartScript(ss.str(), L"vhdbootmgr_expand_ext");
                if (dpRes.exitCode != 0) {
                    ntfsErr = L"diskpart extend failed (exit " + std::to_wstring(dpRes.exitCode) + L").";
                    break;
                }
                HANDLE hPhys = CreateFileW((L"\\\\.\\PhysicalDrive" + std::to_wstring(diskNum)).c_str(),
                                           GENERIC_READ | GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                                           nullptr, OPEN_EXISTING, 0, nullptr);
                if (hPhys != INVALID_HANDLE_VALUE) {
                    FlushFileBuffers(hPhys);
                    CloseHandle(hPhys);
                }
                ntfsOk = true;
                break;
            }
            if (!foundDisk) {
                ntfsErr = L"Attached disk was not enumerated after online.";
            }
        }
        bool detOk = exGuard.detachChecked();
        if (!detOk) restoreAttributesIfNeeded(path, origAttrs, wasRo);
        if (!ntfsOk) {
            setErr(outError, L"Virtual container was expanded cleanly, but trailing NTFS expansion was skipped/failed:\n" +
                             ntfsErr + L"\nUse [1]->[A] and [5]->[C] to resize manually.");
            return false;
        }
        LOG_INFO(L"Expanded virtual disk and trailing NTFS partition cleanly: " + path);
        return true;
    } else {
        CloseHandle(hVhd);
    }

    restoreAttributesIfNeeded(path, origAttrs, wasRo);
    LOG_INFO(L"Expanded virtual disk successfully: " + path);
    return true;
}

bool VhdxManager::mergeDifferencingChild(const std::wstring& childPath, std::wstring& outBlockReason, bool* outMergedIntoParent) {
    if (outMergedIntoParent) *outMergedIntoParent = false;
    LOG_INFO(L"Attempting Safe Merge of child: " + childPath);

    VhdxNode childNode;
    if (!queryVhdxInfo(childPath, childNode)) {
        outBlockReason = L"Failed to inspect child VHDX.";
        return false;
    }

    if (childNode.type != VhdxType::DIFFERENCING) {
        outBlockReason = L"File is not a differencing VHDX.";
        return false;
    }

    if (childNode.linkStatus == LinkStatus::ACTIVE_BOOT_OS) {
        outBlockReason = L"Blocked for safety: cannot merge the virtual disk that Windows is currently running from.";
        return false;
    }

    // CRITICAL SAFETY RULE: Scan once for direct dependent children AND sibling children sharing the base
    std::vector<std::wstring> extraSearchDirs;
    std::filesystem::path childDirPath = std::filesystem::path(childPath).parent_path();
    if (!childDirPath.empty()) extraSearchDirs.push_back(childDirPath.wstring());
    std::wstring resolvedParentRaw = resolveParentPath(childPath, childNode.parentPath);
    std::filesystem::path parentDirPath = std::filesystem::path(resolvedParentRaw).parent_path();
    if (!parentDirPath.empty()) extraSearchDirs.push_back(parentDirPath.wstring());

    auto roots = scanAndBuildTree(extraSearchDirs);
    std::vector<std::shared_ptr<VhdxNode>> allNodes;
    flattenNodes(roots, allNodes);

    std::wstring normalizedChild = core::canonicalizeExistingPathLower(childPath);
    std::wstring resolvedChildParentLower = core::canonicalizeExistingPathLower(resolvedParentRaw);

    for (const auto& node : allNodes) {
        if (node->type != VhdxType::DIFFERENCING) continue;
        std::wstring otherPath = core::canonicalizeExistingPathLower(node->fullPath);
        if (otherPath == normalizedChild) {
            continue;
        }

        std::wstring resolvedNodeParentRaw;
        std::wstring resolvedNodeParent;
        if (!node->parentPath.empty()) {
            resolvedNodeParentRaw = resolveParentPath(node->fullPath, node->parentPath);
            resolvedNodeParent = core::canonicalizeExistingPathLower(resolvedNodeParentRaw);
        }

        bool isDirectChild = (!normalizedChild.empty() && !resolvedNodeParent.empty() &&
                              resolvedNodeParent == normalizedChild) ||
                             (!isExistingLocalPath(resolvedNodeParentRaw) &&
                              !IsEqualGUID(childNode.uniqueId, GUID_NULL) &&
                              IsEqualGUID(node->parentUniqueId, childNode.uniqueId));
        if (isDirectChild) {
            outBlockReason = L"Blocked: other sandbox copies depend on this disk.\n"
                             L"Merging and resetting it would break those dependent sandboxes.";
            LOG_ERR(outBlockReason);
            return false;
        }

        // Never self-block on the child's immediate (possibly unwritten) differencing parent as a sibling
        if (!resolvedChildParentLower.empty() && otherPath == resolvedChildParentLower) {
            continue;
        }

        bool siblingMatch = (!resolvedNodeParent.empty() && !resolvedChildParentLower.empty() &&
                             resolvedNodeParent == resolvedChildParentLower);
        bool nodePointsElsewhere = (!resolvedChildParentLower.empty() &&
                                    resolvedNodeParent != resolvedChildParentLower &&
                                    isExistingLocalPath(resolvedNodeParentRaw));
        if (!siblingMatch && !nodePointsElsewhere &&
            !IsEqualGUID(childNode.parentUniqueId, GUID_NULL) &&
            IsEqualGUID(childNode.parentUniqueId, node->parentUniqueId)) {
            siblingMatch = true;
        }
        if (siblingMatch) {
            outBlockReason = L"Blocked: Sibling sandbox (" + node->fileName +
                             L") also shares this base image.\nMerging changes into the shared base would break that sibling copy.";
            LOG_ERR(outBlockReason);
            return false;
        }
    }

    std::wstring parentPath = resolveParentPath(childPath, childNode.parentPath);
    std::error_code ecParent;
    if (parentPath.empty() || !std::filesystem::exists(parentPath, ecParent) || ecParent) {
        outBlockReason = L"Parent VHDX could not be found at: " +
                         (parentPath.empty() ? L"(unknown)" : parentPath) +
                         L". Relink parent ([L]) first.";
        LOG_ERR(outBlockReason);
        return false;
    }

    VhdxNode parentNode;
    if (!queryVhdxInfo(parentPath, parentNode)) {
        outBlockReason = L"Failed to inspect parent VHDX: " + parentPath;
        return false;
    }
    if (parentNode.linkStatus == LinkStatus::ACTIVE_BOOT_OS) {
        outBlockReason = L"Blocked: Cannot merge changes into the currently running OS virtual disk.";
        return false;
    }

    // Detach child and parent cleanly before merge
    if (childNode.isAttached && !detachVhdx(childPath, &outBlockReason)) {
        if (outBlockReason.empty()) outBlockReason = L"Child VHDX is mounted and could not be detached before merge.";
        return false;
    }
    if (parentNode.isAttached && !detachVhdx(parentPath, &outBlockReason)) {
        if (outBlockReason.empty()) outBlockReason = L"Parent VHDX is mounted and could not be detached before merge.";
        return false;
    }

    DWORD parentAttrs = INVALID_FILE_ATTRIBUTES;
    bool parentWasRo = false;
    if (!clearReadOnlyAttr(parentPath, parentAttrs, parentWasRo)) {
        outBlockReason = L"Failed to clear Read-Only protection on parent VHDX before merge.";
        return false;
    }

    DWORD childAttrs = INVALID_FILE_ATTRIBUTES;
    bool childWasRo = false;
    if (!clearReadOnlyAttr(childPath, childAttrs, childWasRo)) {
        restoreAttributesIfNeeded(parentPath, parentAttrs, parentWasRo);
        outBlockReason = L"Failed to clear Read-Only attribute on child VHDX before merge.";
        return false;
    }

    VIRTUAL_STORAGE_TYPE storageType = getStorageTypeForPath(childPath);

    OPEN_VIRTUAL_DISK_PARAMETERS openParams = {};
    openParams.Version = OPEN_VIRTUAL_DISK_VERSION_1;
    // CRITICAL: RWDepth MUST be strictly greater than MergeDepth (1 + 1 = 2)
    openParams.Version1.RWDepth = 2;

    HANDLE hVhd = INVALID_HANDLE_VALUE;
    DWORD ret = OpenVirtualDisk(&storageType,
                                childPath.c_str(),
                                static_cast<VIRTUAL_DISK_ACCESS_MASK>(VIRTUAL_DISK_ACCESS_METAOPS | VIRTUAL_DISK_ACCESS_GET_INFO),
                                OPEN_VIRTUAL_DISK_FLAG_NONE,
                                &openParams,
                                &hVhd);

    if (ret != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        restoreAttributesIfNeeded(childPath, childAttrs, childWasRo);
        restoreAttributesIfNeeded(parentPath, parentAttrs, parentWasRo);
        outBlockReason = L"Could not open sandbox chain for merge: " + core::formatWin32ErrorSummary(ret);
        return false;
    }

    MERGE_VIRTUAL_DISK_PARAMETERS mergeParams = {};
    mergeParams.Version = MERGE_VIRTUAL_DISK_VERSION_1;
    mergeParams.Version1.MergeDepth = 1;

    ret = MergeVirtualDisk(hVhd, MERGE_VIRTUAL_DISK_FLAG_NONE, &mergeParams, nullptr);
    CloseHandle(hVhd);

    if (ret != ERROR_SUCCESS) {
        restoreAttributesIfNeeded(childPath, childAttrs, childWasRo);
        restoreAttributesIfNeeded(parentPath, parentAttrs, parentWasRo);
        outBlockReason = L"Merge failed: " + core::formatWin32ErrorSummary(ret);
        return false;
    }

    restoreAttributesIfNeeded(parentPath, parentAttrs, parentWasRo);
    if (parentWasRo) {
        LOG_INFO(L"Restored Read-Only protection on parent VHDX: " + parentPath);
    }
    if (outMergedIntoParent) *outMergedIntoParent = true;

    LOG_INFO(L"Differencing child merged into parent successfully: " + childPath);

    // Delete obsolete merged child and recreate a fresh sandbox on the updated parent
    if (!DeleteFileW(childPath.c_str())) {
        DWORD delErr = GetLastError();
        restoreAttributesIfNeeded(childPath, childAttrs, childWasRo);
        outBlockReason = L"Changes were saved into the base image, but removing the old sandbox copy failed (" +
                         core::formatWin32ErrorSummary(delErr) + L"). Reset or delete the sandbox manually before reusing it.";
        LOG_ERR(outBlockReason);
        return false;
    }

    std::wstring recreateErr;
    if (!createDifferencingChild(parentPath, childPath, &recreateErr)) {
        outBlockReason = L"Changes were merged into parent and old child was removed, but creating fresh sandbox failed: " +
                         recreateErr;
        LOG_ERR(outBlockReason);
        return false;
    }

    LOG_INFO(L"Reset child sandbox to clean state on updated parent: " + childPath);
    return true;
}

static HANDLE openVirtualDiskForAttach(const std::wstring& path, bool readOnly, DWORD& outRet) {
    VIRTUAL_DISK_ACCESS_MASK accessMask = static_cast<VIRTUAL_DISK_ACCESS_MASK>(
        (readOnly ? VIRTUAL_DISK_ACCESS_ATTACH_RO : VIRTUAL_DISK_ACCESS_ATTACH_RW) |
        VIRTUAL_DISK_ACCESS_DETACH |
        VIRTUAL_DISK_ACCESS_GET_INFO);
    HANDLE hVhd = INVALID_HANDLE_VALUE;
    if (readOnly) {
        outRet = openVirtualDiskReadOnlyWithFallback(path, accessMask, OPEN_VIRTUAL_DISK_FLAG_NONE, hVhd);
    } else {
        VIRTUAL_STORAGE_TYPE storageType = getStorageTypeForPath(path);
        OPEN_VIRTUAL_DISK_PARAMETERS openParams = {};
        openParams.Version = OPEN_VIRTUAL_DISK_VERSION_1;
        openParams.Version1.RWDepth = 1;
        outRet = OpenVirtualDisk(&storageType, path.c_str(), accessMask, OPEN_VIRTUAL_DISK_FLAG_NONE, &openParams, &hVhd);
        if (outRet != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
            hVhd = INVALID_HANDLE_VALUE;
        }
    }
    return hVhd;
}

static wchar_t resolveAttachedDriveLetter(HANDLE hVhd,
                                          bool readOnly,
                                          DWORD drivesBefore,
                                          bool& outHasDiskNum,
                                          bool& outHasPartitions,
                                          bool& outHasMountablePartitions) {
    outHasDiskNum = false;
    outHasPartitions = false;
    outHasMountablePartitions = false;

    // 1. Check PhysicalDrive first so we know whether the disk even contains partitions
    std::vector<wchar_t> physPath(1024, 0);
    ULONG physSize = static_cast<ULONG>(physPath.size() * sizeof(wchar_t));
    DWORD physRet = ERROR_NOT_READY;
    for (int retry = 0; retry < 25; ++retry) {
        physSize = static_cast<ULONG>(physPath.size() * sizeof(wchar_t));
        physRet = GetVirtualDiskPhysicalPath(hVhd, &physSize, physPath.data());
        if (physRet == ERROR_SUCCESS) break;
        Sleep(150);
    }
    if (physRet != ERROR_SUCCESS) {
        LOG_WARN(L"GetVirtualDiskPhysicalPath returned " + std::to_wstring(physRet));
    }

    uint32_t diskNum = 0;
    outHasDiskNum = parsePhysicalDriveNumber(physPath.data(), diskNum);
    auto disks = disk::enumerateDisks();
    if (outHasDiskNum) {
        // In WinPE builds with SAN Policy = OfflineAll, newly attached VHDXs start Offline
        // and expose no drive letters until brought online.
        struct VhdDiskAttributesInfo {
            DWORD Version;
            DWORD Reserved1;
            ULONGLONG Attributes;
        };
        constexpr DWORD kIoctlDiskGetDiskAttributes =
            CTL_CODE(IOCTL_DISK_BASE, 0x003c, METHOD_BUFFERED, FILE_ANY_ACCESS);
        constexpr ULONGLONG kDiskAttrOffline = 0x0000000000000001ULL;

        std::wstring physDev = L"\\\\.\\PhysicalDrive" + std::to_wstring(diskNum);
        HANDLE hDiskAttr = CreateFileW(physDev.c_str(), FILE_READ_ATTRIBUTES,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                       OPEN_EXISTING, 0, nullptr);
        if (hDiskAttr != INVALID_HANDLE_VALUE) {
            VhdDiskAttributesInfo attrInfo = {};
            DWORD bytesRetAttr = 0;
            BOOL gotAttr = DeviceIoControl(hDiskAttr, kIoctlDiskGetDiskAttributes,
                                           nullptr, 0, &attrInfo, sizeof(attrInfo),
                                           &bytesRetAttr, nullptr);
            CloseHandle(hDiskAttr);
            if (gotAttr && bytesRetAttr >= sizeof(attrInfo) && (attrInfo.Attributes & kDiskAttrOffline) != 0) {
                LOG_INFO(L"Attached virtual disk PhysicalDrive" + std::to_wstring(diskNum) +
                         L" is Offline (WinPE SAN Policy); bringing disk online...");
                std::wstringstream onSs;
                onSs << L"select disk " << diskNum << L"\n";
                onSs << L"online disk noerr\n";
                if (!readOnly) {
                    onSs << L"attributes disk clear readonly noerr\n";
                }
                onSs << L"exit\n";
                core::runDiskpartScript(onSs.str(), L"vhdbootmgr_vhd_online");
                disk::updateDiskProperties(diskNum);
                Sleep(150);
                disks = disk::enumerateDisks();
            }
        }

        for (const auto& d : disks) {
            if (d.diskNumber == diskNum) {
                outHasPartitions = !d.partitions.empty();
                break;
            }
        }
        wchar_t existingLetter = pickMountedDriveLetter(disks, diskNum);
        if (existingLetter != 0) {
            if (!readOnly) {
                std::wstringstream roClr;
                roClr << L"select disk " << diskNum << L"\n"
                      << L"attributes disk clear readonly noerr\n"
                      << L"select volume " << existingLetter << L"\n"
                      << L"attributes volume clear readonly noerr\n"
                      << L"exit\n";
                core::runDiskpartScript(roClr.str(), L"vhdbootmgr_vhd_clrro");
            }
            LOG_INFO(L"Attached VHDX found on drive: " + std::wstring(1, existingLetter) + L":");
            return existingLetter;
        }
    }

    // 2. Poll briefly for PnP partition arrival and automount volume letters
    wchar_t newDriveFallback = 0;
    const int maxPollRetries = outHasPartitions ? 12 : (outHasDiskNum ? 6 : 12);
    for (int retry = 0; retry < maxPollRetries; ++retry) {
        if (outHasDiskNum && (retry == 0 || retry == 3)) {
            disk::updateDiskProperties(diskNum);
        }
        Sleep(150);
        if (outHasDiskNum) {
            disks = disk::enumerateDisks();
            for (const auto& d : disks) {
                if (d.diskNumber == diskNum) {
                    if (!d.partitions.empty()) outHasPartitions = true;
                    break;
                }
            }
            wchar_t letter = pickMountedDriveLetter(disks, diskNum);
            if (letter != 0) {
                if (!readOnly) {
                    std::wstringstream roClr;
                    roClr << L"select disk " << diskNum << L"\n"
                          << L"attributes disk clear readonly noerr\n"
                          << L"select volume " << letter << L"\n"
                          << L"attributes volume clear readonly noerr\n"
                          << L"exit\n";
                    core::runDiskpartScript(roClr.str(), L"vhdbootmgr_vhd_clrro");
                }
                LOG_INFO(L"Attached VHDX mounted on drive: " + std::wstring(1, letter) + L":");
                return letter;
            }
        } else {
            DWORD newDrives = GetLogicalDrives() & ~drivesBefore;
            for (int i = 0; i < 26; ++i) {
                if (!(newDrives & (1u << i))) continue;
                wchar_t candidate = static_cast<wchar_t>(L'A' + i);
                std::wstring winPath = std::wstring(1, candidate) + L":\\Windows";
                if (GetFileAttributesW(winPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    return candidate;
                }
                if (newDriveFallback == 0) newDriveFallback = candidate;
            }
        }
    }
    if (newDriveFallback != 0) {
        return newDriveFallback;
    }

    // 3. Assign free drive letter when PnP/WinPE automount didn't auto-assign one
    if (outHasDiskNum && outHasPartitions) {
        std::vector<disk::PartitionInfo> candidates;
        for (const auto& d : disks) {
            if (d.diskNumber == diskNum) {
                for (const auto& p : d.partitions) {
                    if (p.isEsp) continue;
                    if (d.partStyle == disk::PartitionStyle::GPT &&
                        (IsEqualGUID(p.partitionTypeGuid, disk::MSR_GUID) ||
                         IsEqualGUID(p.partitionTypeGuid, disk::RECOVERY_GUID))) {
                        continue;
                    }
                    candidates.push_back(p);
                }
            }
        }
        outHasMountablePartitions = !candidates.empty();
        std::sort(candidates.begin(), candidates.end(),
                  [](const disk::PartitionInfo& a, const disk::PartitionInfo& b) {
                      return a.partitionLength > b.partitionLength;
                  });

        auto waitForDriveRootReady = [](wchar_t ltr) -> bool {
            core::ErrorModeGuard errGuard;
            std::wstring root = std::wstring(1, ltr) + L":\\";
            std::wstring devName = std::wstring(1, ltr) + L":";
            constexpr DWORD kFveLockedVolume = 0x80310000u;
            for (int w = 0; w < 15; ++w) {
                if (GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
                DWORD err = GetLastError();
                if (w >= 5 && (err == ERROR_ACCESS_DENIED || err == kFveLockedVolume ||
                               err == ERROR_UNRECOGNIZED_VOLUME || err == ERROR_FILE_CORRUPT ||
                               !core::queryDosDeviceDynamic(devName).empty())) {
                    return true;
                }
                Sleep(100);
            }
            return false;
        };

        uint32_t fallbackPartNum = 0;
        for (size_t ci = 0; ci < candidates.size(); ++ci) {
            uint32_t targetPartNum = candidates[ci].partitionNumber;
            wchar_t freeLetter = core::findFreeDriveLetter();
            if (freeLetter == 0) break;

            std::wstringstream script;
            script << L"select disk " << diskNum << L"\n";
            script << L"online disk noerr\n";
            if (!readOnly) {
                script << L"attributes disk clear readonly noerr\n";
            }
            script << L"select partition " << targetPartNum << L"\n";
            if (!readOnly) {
                script << L"attributes volume clear readonly noerr\n";
                script << L"attributes volume clear nodefaultdriveletter noerr\n";
            }
            script << L"remove noerr\n";
            script << L"assign letter=" << freeLetter << L"\n";
            script << L"exit\n";

            auto res = core::runDiskpartScript(script.str(), L"vhdbootmgr_assign_" + std::to_wstring(diskNum));
            if (res.exitCode == 0 && waitForDriveRootReady(freeLetter)) {
                std::wstring winPath = std::wstring(1, freeLetter) + L":\\Windows";
                if (GetFileAttributesW(winPath.c_str()) != INVALID_FILE_ATTRIBUTES || candidates.size() == 1) {
                    LOG_INFO(L"Assigned free drive letter " + std::wstring(1, freeLetter) + L": to Disk " +
                             std::to_wstring(diskNum) + L" Partition " + std::to_wstring(targetPartNum));
                    return freeLetter;
                }
                if (fallbackPartNum == 0) {
                    fallbackPartNum = targetPartNum;
                }
                // Remove temporary probe letter before checking next candidate partition
                std::wstringstream rmScript;
                rmScript << L"select disk " << diskNum << L"\n"
                         << L"select partition " << targetPartNum << L"\n"
                         << L"remove letter=" << freeLetter << L" noerr\n"
                         << L"exit\n";
                core::runDiskpartScript(rmScript.str(), L"vhdbootmgr_unassign_" + std::to_wstring(diskNum));
            }
        }
        if (fallbackPartNum != 0) {
            wchar_t freeLetter = core::findFreeDriveLetter();
            if (freeLetter != 0) {
                std::wstringstream script;
                script << L"select disk " << diskNum << L"\n"
                       << L"online disk noerr\n";
                if (!readOnly) {
                    script << L"attributes disk clear readonly noerr\n";
                }
                script << L"select partition " << fallbackPartNum << L"\n";
                if (!readOnly) {
                    script << L"attributes volume clear readonly noerr\n";
                    script << L"attributes volume clear nodefaultdriveletter noerr\n";
                }
                script << L"remove noerr\n"
                       << L"assign letter=" << freeLetter << L"\n"
                       << L"exit\n";
                auto res = core::runDiskpartScript(script.str(), L"vhdbootmgr_assign_" + std::to_wstring(diskNum));
                if (res.exitCode == 0 && waitForDriveRootReady(freeLetter)) {
                    LOG_INFO(L"Assigned free drive letter " + std::wstring(1, freeLetter) + L": to Disk " +
                             std::to_wstring(diskNum) + L" Partition " + std::to_wstring(fallbackPartNum));
                    return freeLetter;
                }
            }
        }
    }
    return 0;
}

wchar_t VhdxManager::attachVhdx(const std::wstring& path,
                                bool readOnly,
                                core::VirtualDiskGuard& outGuard,
                                std::wstring* outError,
                                bool allowUnlettered) {
    LOG_INFO(L"Attaching VHDX: " + path + (readOnly ? L" [ReadOnly]" : L" [ReadWrite]"));

    std::error_code ecExist;
    if (path.empty() || !std::filesystem::is_regular_file(path, ecExist) || ecExist) {
        setErr(outError, L"Virtual disk file not found or is not a regular file: " + path);
        return 0;
    }

    DWORD fileAttrs = INVALID_FILE_ATTRIBUTES;
    bool wasUnlocked = false;
    if (!readOnly) {
        if (!clearReadOnlyAttr(path, fileAttrs, wasUnlocked)) {
            setErr(outError, L"Could not unlock Read-Only for write access: " + core::formatWin32ErrorSummary(GetLastError()));
            return 0;
        }
        if (wasUnlocked) {
            LOG_INFO(L"Temporarily cleared FILE_ATTRIBUTE_READONLY to attach for write access: " + path);
        }
    }

    DWORD ret = ERROR_INVALID_PARAMETER;
    HANDLE hVhd = openVirtualDiskForAttach(path, readOnly, ret);
    if (ret != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        restoreAttributesIfNeeded(path, fileAttrs, wasUnlocked);
        std::wstring hint;
        if (ret == ERROR_ACCESS_DENIED && !readOnly) {
            hint = L" (Write access denied — verify Administrator rights or open in View-Only mode.)";
        } else if (ret == ERROR_FILE_NOT_FOUND || ret == ERROR_PATH_NOT_FOUND) {
            hint = L" (The virtual disk or its base image could not be found.)";
        }
        setErr(outError, L"Could not open virtual disk: " + core::formatWin32ErrorSummary(ret) + hint);
        LOG_ERR(L"OpenVirtualDisk failed for attach: " + std::to_wstring(ret));
        return 0;
    }

    DWORD drivesBefore = GetLogicalDrives();

    ATTACH_VIRTUAL_DISK_PARAMETERS attachParams = {};
    attachParams.Version = ATTACH_VIRTUAL_DISK_VERSION_1;

    ATTACH_VIRTUAL_DISK_FLAG flags = readOnly ? ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY : ATTACH_VIRTUAL_DISK_FLAG_NONE;
    flags = static_cast<ATTACH_VIRTUAL_DISK_FLAG>(flags | ATTACH_VIRTUAL_DISK_FLAG_PERMANENT_LIFETIME);

    ret = AttachVirtualDisk(hVhd, nullptr, flags, 0, &attachParams, nullptr);
    if (ret != ERROR_SUCCESS) {
        CloseHandle(hVhd);
        restoreAttributesIfNeeded(path, fileAttrs, wasUnlocked);
        setErr(outError, L"Could not mount virtual disk: " + core::formatWin32ErrorSummary(ret));
        LOG_ERR(L"AttachVirtualDisk failed: " + std::to_wstring(ret));
        return 0;
    }

    outGuard = core::VirtualDiskGuard(hVhd);
    outGuard.setVdiskPath(path);
    outGuard.setAttached(true);
    if (wasUnlocked) {
        outGuard.setRestoreAttributes(path, fileAttrs);
    }

    bool hasDiskNum = false;
    bool hasPartitions = false;
    bool hasMountablePartitions = false;
    wchar_t mountedLetter = resolveAttachedDriveLetter(hVhd, readOnly, drivesBefore, hasDiskNum, hasPartitions, hasMountablePartitions);
    if (mountedLetter != 0) {
        outGuard.setMountedDrive(mountedLetter);
        return mountedLetter;
    }
    if (allowUnlettered && hasDiskNum && (!hasPartitions || !hasMountablePartitions)) {
        LOG_INFO(std::wstring(L"Attached VHDX cleanly without volume letter (") +
                 (!hasPartitions ? L"RAW/unpartitioned disk" : L"no mountable data partitions") + L"): " + path);
        return 0;
    }

    if (outGuard.isAttached()) {
        outGuard.detach();
    }

    if (!hasDiskNum) {
        setErr(outError, L"Virtual disk attached, but its physical disk device could not be queried to assign a drive letter.");
    } else if (!hasPartitions) {
        setErr(outError, L"Virtual disk attached, but it contains no initialized partitions to mount.");
    } else {
        setErr(outError, L"Virtual disk attached, but assigning a drive letter failed (no free drive letters or volume locked).");
    }
    return 0;
}

bool VhdxManager::validateHostVolumeForPath(const std::wstring& targetPath,
                                             uint64_t requiredMinFreeBytes,
                                             std::wstring* outError) {
    return validateHostVolumeForVhdxCreation(targetPath, requiredMinFreeBytes, outError);
}

void VhdxManager::recordPendingReadOnlyRestore(const std::wstring& path, DWORD originalAttrs) {
    if (path.empty() || originalAttrs == 0) return;
    std::wstring key = roMapKey(path);
    std::lock_guard<std::mutex> lk(m_roMutex);
    m_pendingRoRestore[key] = originalAttrs;
}

void VhdxManager::retainPersistentMount(const std::wstring& path, core::VirtualDiskGuard&& guard) {
    if (path.empty()) return;
    std::wstring key = roMapKey(path);
    DWORD roAttrs = guard.restoreAttrs();
    std::wstring roPath = guard.restorePath();
    if (!roPath.empty() && roAttrs != 0) {
        recordPendingReadOnlyRestore(roPath, roAttrs);
    }
    std::lock_guard<std::mutex> lk(m_roMutex);
    auto it = m_persistentGuards.find(key);
    if (it != m_persistentGuards.end()) {
        HANDLE oldH = it->second.release();
        if (oldH != INVALID_HANDLE_VALUE && oldH != nullptr) {
            CloseHandle(oldH);
        }
        m_persistentGuards.erase(it);
    }
    m_persistentGuards.emplace(std::move(key), std::move(guard));
}

void VhdxManager::releasePersistentMountsOnExit() {
    std::lock_guard<std::mutex> lk(m_roMutex);
    for (auto& kv : m_persistentGuards) {
        HANDLE hRaw = kv.second.release();
        if (hRaw != INVALID_HANDLE_VALUE && hRaw != nullptr) {
            CloseHandle(hRaw);
        }
    }
    m_persistentGuards.clear();
    m_pendingRoRestore.clear();
}

std::vector<std::wstring> VhdxManager::getPendingReadOnlyRestorePaths() {
    std::vector<std::wstring> paths;
    std::lock_guard<std::mutex> lk(m_roMutex);
    for (const auto& kv : m_pendingRoRestore) {
        paths.push_back(kv.first);
    }
    return paths;
}

bool VhdxManager::detachVhdx(const std::wstring& path, std::wstring* outError) {
    LOG_INFO(L"Detaching VHDX: " + path);

    std::error_code ecExist;
    if (path.empty() || !std::filesystem::is_regular_file(path, ecExist) || ecExist) {
        setErr(outError, L"Virtual disk file not found or is not a regular file: " + path);
        return false;
    }

    auto restorePendingRo = [&]() {
        DWORD restoreAttrs = 0;
        {
            std::wstring key = roMapKey(path);
            std::lock_guard<std::mutex> lk(m_roMutex);
            auto it = m_pendingRoRestore.find(key);
            if (it != m_pendingRoRestore.end()) {
                restoreAttrs = it->second;
                m_pendingRoRestore.erase(it);
            }
        }
        if (restoreAttrs != 0) {
            if (SetFileAttributesW(path.c_str(), restoreAttrs)) {
                LOG_INFO(L"Restored Read-Only protection on detached VHDX: " + path);
            }
        }
    };

    {
        std::wstring guardKey = roMapKey(path);
        core::VirtualDiskGuard ownedGuard;
        bool hadGuard = false;
        {
            std::lock_guard<std::mutex> lk(m_roMutex);
            auto itG = m_persistentGuards.find(guardKey);
            if (itG != m_persistentGuards.end()) {
                ownedGuard = std::move(itG->second);
                m_persistentGuards.erase(itG);
                hadGuard = true;
            }
        }
        if (hadGuard) {
            if (ownedGuard.detachChecked()) {
                restorePendingRo();
                LOG_INFO(L"Detached retained persistent mount cleanly: " + path);
                return true;
            }
            // If detach failed (e.g. sharing violation), continue with fallback/re-check cleanly
        }
    }

    VIRTUAL_DISK_ACCESS_MASK detMask = static_cast<VIRTUAL_DISK_ACCESS_MASK>(
        VIRTUAL_DISK_ACCESS_DETACH | VIRTUAL_DISK_ACCESS_GET_INFO);
    HANDLE hVhd = INVALID_HANDLE_VALUE;
    DWORD ret = openVirtualDiskReadOnlyWithFallback(path, detMask, OPEN_VIRTUAL_DISK_FLAG_NONE, hVhd);

    if (ret == ERROR_SUCCESS && hVhd != INVALID_HANDLE_VALUE) {
        ret = detachVirtualDiskHandleWithRetry(hVhd, 5, 200);
        CloseHandle(hVhd);
        if (ret == ERROR_SUCCESS) {
            restorePendingRo();
            LOG_INFO(L"DetachVirtualDisk succeeded for: " + path);
            return true;
        }
        if (ret == ERROR_NOT_READY || ret == ERROR_DEV_NOT_EXIST) {
            restorePendingRo();
            LOG_INFO(L"Virtual disk is not attached (already detached): " + path);
            return true;
        }
        LOG_WARN(L"DetachVirtualDisk returned error: " + std::to_wstring(ret) + L", falling back to diskpart detach");
    } else {
        if (ret == ERROR_NOT_READY || ret == ERROR_DEV_NOT_EXIST) {
            restorePendingRo();
            LOG_INFO(L"Virtual disk is not attached (already detached): " + path);
            return true;
        }
        // An unattached differencing VHDX with a missing parent fails OpenVirtualDisk with ERROR_FILE_NOT_FOUND/PATH_NOT_FOUND
        if (ret == ERROR_FILE_NOT_FOUND || ret == ERROR_PATH_NOT_FOUND) {
            VhdxNode checkNode;
            if (queryVhdxInfo(path, checkNode) && !checkNode.isAttached) {
                restorePendingRo();
                LOG_INFO(L"Differencing virtual disk is already detached (missing parent on unattached disk): " + path);
                return true;
            }
        }
        LOG_WARN(L"OpenVirtualDisk for detach returned: " + std::to_wstring(ret) + L", falling back to diskpart detach");
    }

    auto res = runDiskpartDetachVhd(path, L"vhdbootmgr_detach");
    if (res.exitCode == 0) {
        restorePendingRo();
        LOG_INFO(L"diskpart detach vdisk succeeded for: " + path);
        return true;
    }

    std::wstring combinedLower = core::toLower(res.stdoutStr + L"\n" + res.stderrStr);
    bool explicitNotAttached = (static_cast<DWORD>(res.exitCode) == 0x80070015 ||
                                combinedLower.find(L"not attached") != std::wstring::npos);
    if (!explicitNotAttached && res.exitCode == -2147024809) {
        VhdxNode checkNode;
        if (queryVhdxInfo(path, checkNode) && !checkNode.isAttached) {
            explicitNotAttached = true;
        }
    }
    if (explicitNotAttached) {
        restorePendingRo();
        LOG_INFO(L"diskpart confirmed virtual disk was not attached: " + path);
        return true;
    }

    setErr(outError, L"Could not unmount virtual disk: " + core::formatWin32ErrorSummary(ret));
    LOG_ERR(L"Both DetachVirtualDisk and diskpart detach failed for: " + path);
    return false;
}

bool VhdxManager::deleteVhdx(const std::wstring& path, bool& hadChildrenWarning, std::wstring* outError) {
    hadChildrenWarning = false;
    setErr(outError, L"");

    std::error_code ecExist;
    if (path.empty() || !std::filesystem::is_regular_file(path, ecExist) || ecExist) {
        setErr(outError, L"Virtual disk file not found or is not a regular file: " + path);
        return false;
    }

    VhdxNode node;
    if (queryVhdxInfo(path, node) && node.linkStatus == LinkStatus::ACTIVE_BOOT_OS) {
        setErr(outError, L"Cannot delete the currently booted active Windows OS VHDX.");
        LOG_ERR(L"HARD BLOCK: Cannot delete active boot VHDX: " + path);
        return false;
    }

    // Check if any local differencing child depends on this VHDX
    hadChildrenWarning = hasLocalChildren(path);

    // Detach first if currently attached so DeleteFileW does not fail with ERROR_SHARING_VIOLATION
    if (node.isAttached) {
        LOG_INFO(L"Target VHDX is attached; detaching before deletion: " + path);
        if (!detachVhdx(path)) {
            setErr(outError, L"Failed to unmount attached VHDX before deletion. Try [U] Unmount or close open handles in Explorer first.\nThe file was NOT deleted.");
            LOG_ERR(L"Failed to detach attached VHDX before deletion: " + path);
            return false;
        }
    }

    DWORD attrs = INVALID_FILE_ATTRIBUTES;
    bool wasRo = false;
    clearReadOnlyAttr(path, attrs, wasRo);

    if (!DeleteFileW(path.c_str())) {
        DWORD err = GetLastError();
        restoreAttributesIfNeeded(path, attrs, wasRo);
        if (err == ERROR_SHARING_VIOLATION) {
            setErr(outError, L"File is still in use or mounted by another program.\nUnmount it ([U]) or close any open folders using it; the file was NOT deleted.");
        } else {
            setErr(outError, L"Could not delete virtual disk: " + core::formatWin32ErrorSummary(err));
        }
        LOG_ERR(L"DeleteFileW failed for " + path + L", error: " + std::to_wstring(err));
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(m_roMutex);
        m_pendingRoRestore.erase(roMapKey(path));
    }
    return true;
}

bool VhdxManager::hasLocalChildren(const std::wstring& path) {
    std::error_code ec;
    std::filesystem::path targetP = std::filesystem::absolute(path, ec).lexically_normal();
    if (ec) return false;
    std::wstring targetNorm = targetP.wstring();

    GUID targetId = GUID_NULL;
    GUID targetParentId = GUID_NULL;
    bool targetIsDiff = false;
    {
        HANDLE hTarget = openVhdxForInfo(targetNorm);
        if (hTarget != INVALID_HANDLE_VALUE) {
            core::HandleGuard g(hTarget);
            GET_VIRTUAL_DISK_INFO idInfo = {};
            idInfo.Version = GET_VIRTUAL_DISK_INFO_IDENTIFIER;
            ULONG sz = sizeof(idInfo);
            if (GetVirtualDiskInformation(hTarget, &sz, &idInfo, nullptr) == ERROR_SUCCESS) {
                targetId = idInfo.Identifier;
            }
            GET_VIRTUAL_DISK_INFO pidInfo = {};
            pidInfo.Version = GET_VIRTUAL_DISK_INFO_PARENT_IDENTIFIER;
            sz = sizeof(pidInfo);
            if (GetVirtualDiskInformation(hTarget, &sz, &pidInfo, nullptr) == ERROR_SUCCESS &&
                !IsEqualGUID(pidInfo.ParentIdentifier, GUID_NULL)) {
                targetParentId = pidInfo.ParentIdentifier;
                targetIsDiff = true;
            }
        }
    }

    core::ErrorModeGuard errGuard;
    std::vector<std::wstring> driveRoots;
    std::vector<std::wstring> recursiveDirs = m_customSearchDirs;
    collectLocalDriveRoots(driveRoots, &recursiveDirs);

    std::vector<std::wstring> flatDirs = driveRoots;
    if (!targetP.parent_path().empty()) {
        flatDirs.push_back(targetP.parent_path().wstring());
    }

    const std::wstring targetCanonical = core::canonicalizeExistingPathLower(targetNorm);

    std::set<std::wstring> seen;
    seen.insert(core::normalizePathLower(targetNorm));

    bool foundChild = false;
    auto checkCandidate = [&](const std::filesystem::path& p) {
        if (foundChild) return;
        if (!isVhdExtension(p.filename().wstring())) return;

        std::error_code ecAbs;
        std::filesystem::path absP = std::filesystem::absolute(p, ecAbs);
        if (ecAbs) return;
        std::wstring norm = absP.lexically_normal().wstring();
        if (!seen.insert(core::toLower(norm)).second) return;
        // Skip alias of target itself (e.g., SUBST drive Z:\base.vhdx vs C:\dir\base.vhdx)
        std::wstring candCanonical = core::canonicalizeExistingPathLower(norm);
        if (!targetCanonical.empty() && candCanonical == targetCanonical) return;

        HANDLE hCand = openVhdxForInfo(norm);
        if (hCand == INVALID_HANDLE_VALUE) return;
        core::HandleGuard g(hCand);

        bool hasParent = false;
        std::wstring parentLoc = queryParentLocationPath(hCand, norm, hasParent);
        if (!hasParent || parentLoc.empty()) return;

        std::wstring resolvedParent = resolveParentPath(norm, parentLoc);
        if (!resolvedParent.empty() &&
            (_wcsicmp(resolvedParent.c_str(), targetNorm.c_str()) == 0 ||
             (!targetCanonical.empty() && core::canonicalizeExistingPathLower(resolvedParent) == targetCanonical))) {
            foundChild = true;
            return;
        }

        // Unmodified VHDX differencing disks share DataWriteGuid with their parent & siblings;
        // if candidate already resolves to a different existing local file (drive or Volume GUID), it is not our child.
        if (isExistingLocalPath(resolvedParent)) {
            return;
        }

        if (!IsEqualGUID(targetId, GUID_NULL)) {
            GET_VIRTUAL_DISK_INFO pidInfo = {};
            pidInfo.Version = GET_VIRTUAL_DISK_INFO_PARENT_IDENTIFIER;
            ULONG sz = sizeof(pidInfo);
            if (GetVirtualDiskInformation(hCand, &sz, &pidInfo, nullptr) == ERROR_SUCCESS &&
                !IsEqualGUID(pidInfo.ParentIdentifier, GUID_NULL) &&
                IsEqualGUID(pidInfo.ParentIdentifier, targetId)) {
                // Guard against sibling differencing disks matching when recorded parent was moved
                if (targetIsDiff && !IsEqualGUID(targetParentId, GUID_NULL) &&
                    IsEqualGUID(pidInfo.ParentIdentifier, targetParentId)) {
                    std::wstring candParentName = std::filesystem::path(resolvedParent).filename().wstring();
                    std::wstring targetName = targetP.filename().wstring();
                    if (_wcsicmp(candParentName.c_str(), targetName.c_str()) != 0) {
                        return;
                    }
                }
                foundChild = true;
                return;
            }
        }
    };

    for (const auto& dir : flatDirs) {
        if (foundChild) break;
        scanDirectoryForVhdFiles(dir, false, checkCandidate);
    }

    for (const auto& dir : recursiveDirs) {
        if (foundChild) break;
        if (dir.size() == 2 && dir[1] == L':') continue;
        scanDirectoryForVhdFiles(dir, true, checkCandidate);
    }

    return foundChild;
}

bool VhdxManager::setReadOnlyAttribute(const std::wstring& path, bool readOnly, std::wstring& outReason) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        outReason = L"File not found or not a regular file: " + path;
        return false;
    }

    if (!readOnly && hasLocalChildren(path)) {
        outReason = L"Blocked for safety: Sandbox copies depend on this Base Image.\n"
                    L"Unlocking Read-Only on an active Base Image could corrupt those sandboxes.\n"
                    L"Boot one of its Sandbox Copies instead, or copy this file to another drive first.";
        LOG_WARN(L"Blocked clearing Read-Only on parent with active children: " + path);
        return false;
    }

    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        outReason = L"Could not read file attributes: " + core::formatWin32ErrorSummary(GetLastError());
        return false;
    }

    DWORD newAttrs = readOnly ? (attrs | FILE_ATTRIBUTE_READONLY)
                              : (attrs & static_cast<DWORD>(~FILE_ATTRIBUTE_READONLY));
    if (!SetFileAttributesW(path.c_str(), newAttrs)) {
        DWORD err = GetLastError();
        outReason = L"Could not update file lock attribute: " + core::formatWin32ErrorSummary(err);
        LOG_ERR(L"SetFileAttributesW failed for " + path + L": " + std::to_wstring(err));
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(m_roMutex);
        m_pendingRoRestore.erase(roMapKey(path));
    }
    LOG_INFO(std::wstring(readOnly ? L"Set" : L"Cleared") + L" Read-Only attribute on: " + path);
    outReason = readOnly ? L"Read-Only lock enabled." : L"Read-Only lock removed (Windows can now write to and boot from this disk).";
    return true;
}

} // namespace vhdx
