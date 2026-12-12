#include "core/validator.hpp"
#include "core/guards.hpp"
#include "core/utils.hpp"
#include "vhdx/vhdx_mgr.hpp"
#include "core/sysinfo.hpp"

#include <windows.h>
#include <cguid.h>
#include <filesystem>
#include <algorithm>
#include <vector>

namespace core {

namespace {

void appendCheck(PreFlightReport& report, ValidationItem item) {
    if (!item.passed && item.isCritical) {
        report.overallPass = false;
    }
    report.items.push_back(std::move(item));
}

ValidationItem makeFailItem(const std::wstring& checkName, bool isCritical, const std::wstring& details) {
    ValidationItem item;
    item.checkName = checkName;
    item.passed = false;
    item.isCritical = isCritical;
    item.details = details;
    return item;
}

bool isUncNetworkPath(const std::wstring& p) {
    if (startsWithIgnoreCase(p, L"\\\\?\\UNC\\")) return true;
    if (p.rfind(L"\\\\?\\", 0) == 0 || p.rfind(L"\\\\.\\", 0) == 0) return false;
    return p.rfind(L"\\\\", 0) == 0;
}

void resolveRootAndNetworkStatus(const std::wstring& absStr,
                                 const std::filesystem::path& absP,
                                 bool alreadyWin32DeviceNs,
                                 std::wstring& outRootPath,
                                 std::wstring& outProbeRoot,
                                 bool& outIsRemotePath) {
    if (startsWithIgnoreCase(absStr, L"\\\\?\\UNC\\")) {
        // \\?\UNC\server\share\... -> stop at server\share
        std::wstring rest = absStr.substr(8);
        size_t s1 = rest.find(L'\\');
        size_t s2 = (s1 != std::wstring::npos) ? rest.find(L'\\', s1 + 1) : std::wstring::npos;
        outRootPath = (s2 != std::wstring::npos) ? absStr.substr(0, 8 + s2 + 1) : absStr;
    } else if (alreadyWin32DeviceNs && absStr.size() >= 6 &&
               isAsciiDriveLetter(absStr[4]) && absStr[5] == L':') {
        outRootPath = std::wstring(1, absStr[4]) + L":\\";
    } else {
        outRootPath = absP.root_path().wstring();
    }

    std::vector<wchar_t> volMountBuf(absStr.size() + MAX_PATH, L'\0');
    const wchar_t* volMountPtr = volMountBuf.data();
    if (volMountPtr && !volMountBuf.empty() &&
        GetVolumePathNameW(absStr.c_str(), volMountBuf.data(), static_cast<DWORD>(volMountBuf.size())) &&
        volMountPtr[0] != L'\0') {
        std::wstring candRoot = ensureTrailingBackslash(volMountPtr);
        wchar_t volGuidBuf[128] = {};
        if (GetVolumeNameForVolumeMountPointW(candRoot.c_str(), volGuidBuf, ARRAYSIZE(volGuidBuf))) {
            outRootPath = candRoot;
        }
    }

    outProbeRoot = outRootPath;
    if (outProbeRoot.size() >= 6 &&
        (outProbeRoot.rfind(L"\\\\?\\", 0) == 0 || outProbeRoot.rfind(L"\\\\.\\", 0) == 0) &&
        isAsciiDriveLetter(outProbeRoot[4]) && outProbeRoot[5] == L':') {
        outProbeRoot = ensureTrailingBackslash(outProbeRoot.substr(4));
    } else if (startsWithIgnoreCase(outProbeRoot, L"\\\\?\\Volume{")) {
        auto mps = getVolumeMountPaths(outProbeRoot);
        for (const auto& mp : mps) {
            if (!mp.empty()) {
                outProbeRoot = ensureTrailingBackslash(mp);
                break;
            }
        }
    }

    outIsRemotePath = isUncNetworkPath(outRootPath) ||
                      (GetDriveTypeW(outProbeRoot.c_str()) == DRIVE_REMOTE);
}

ValidationItem checkHostFilesystem(const std::wstring& absStr,
                                     const std::wstring& rootPath,
                                     const std::wstring& probeRoot,
                                     bool isRemotePath) {
    ValidationItem item;
    item.checkName = L"Host Drive Format (NTFS Filesystem)";
    item.isCritical = true;
    if (isRemotePath) {
        item.passed = false;
        item.details = L"FAIL: This file is on a network location (" + rootPath +
                       L"). Windows can only boot virtual disks stored on a local internal or USB NTFS drive.";
        return item;
    }
    if (isWinPeRamdiskPath(absStr)) {
        item.passed = false;
        item.details = L"FAIL: This file is stored on the temporary WinPE RAMDisk (" + rootPath +
                       L"), which vanishes on reboot. Move it to a physical NTFS drive.";
        return item;
    }
    bool ntfsOk = isVolumeNTFS(rootPath);
    if (!ntfsOk && isBitLockerProtected(probeRoot)) {
        item.passed = false;
        item.details = L"FAIL: Host drive " + rootPath +
                       L" is locked by BitLocker (cannot verify NTFS filesystem until unlocked).";
        return item;
    }
    item.passed = ntfsOk;
    item.details = item.passed
        ? (L"Host drive " + rootPath + L" uses NTFS (supported for native boot).")
        : (L"FAIL: Host drive " + rootPath + L" is NOT formatted as NTFS. Windows requires an NTFS drive to boot virtual disks.");
    return item;
}

ValidationItem checkWritableAttributes(const std::wstring& absStr, const vhdx::VhdxNode& node) {
    ValidationItem item;
    item.checkName = L"Writable Boot File (Read-Only Check)";
    item.isCritical = true;

    DWORD attrs = GetFileAttributesW(absStr.c_str());
    bool isCompressed = (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_COMPRESSED) != 0);
    bool isEncrypted  = (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_ENCRYPTED) != 0);

    if (!node.isReadOnly && !isCompressed && !isEncrypted) {
        item.passed = true;
        item.details = L"File is writable, uncompressed, and unencrypted (ready for startup).";
        return item;
    }

    item.passed = false;
    if (node.isReadOnly) {
        item.details = L"FAIL: File has the Read-Only attribute set. Windows cannot boot directly from a Read-Only virtual disk. If this is a Base Image with Sandbox Copies, boot one of its Sandbox Copies instead; otherwise press [F] to unlock Read-Only.";
    } else if (isEncrypted) {
        item.details = L"FAIL: File uses Windows EFS encryption, which prevents Windows Boot Manager from starting a virtual disk.";
    } else {
        item.details = L"FAIL: File uses NTFS compression, which prevents Windows Boot Manager from starting a virtual disk.";
    }
    return item;
}

ValidationItem checkFreeSpaceForExpansion(const vhdx::VhdxNode& node,
                                          const std::wstring& rootPath,
                                          const std::wstring& probeRoot,
                                          bool isRemotePath) {
    ValidationItem item;
    item.checkName = L"Free Space for Full Disk Size";
    item.isCritical = true;

    if (isRemotePath) {
        item.passed = false;
        item.details = L"FAIL: Cannot verify local free disk space on a network share.";
        return item;
    }
    if (node.virtualSizeBytes == 0) {
        item.passed = false;
        item.details = L"FAIL: Virtual disk reports a maximum size of 0 bytes (file may be damaged).";
        return item;
    }

    if (node.type != vhdx::VhdxType::DYNAMIC && node.type != vhdx::VhdxType::DIFFERENCING) {
        item.passed = true;
        item.details = L"Fixed-size disk already reserves its full " + formatBytes(node.physicalSizeBytes) + L".";
        return item;
    }

    ULARGE_INTEGER avail = {}, total = {}, freeB = {};
    std::wstring normRoot = ensureTrailingBackslash(rootPath);
    if (!GetDiskFreeSpaceExW(normRoot.c_str(), &avail, &total, &freeB)) {
        item.passed = false;
        if (isBitLockerProtected(probeRoot)) {
            item.details = L"FAIL: Host drive " + rootPath +
                           L" is locked by BitLocker; free space cannot be queried until unlocked.";
        } else {
            item.details = L"FAIL: Could not query available free space on " + rootPath + L".";
        }
        return item;
    }
    uint64_t freeBytes = avail.QuadPart;

    // Native boot expands dynamic / differencing VHDX to full Virtual Maximum Size
    uint64_t expansionNeeded = (node.virtualSizeBytes > node.physicalSizeBytes)
        ? (node.virtualSizeBytes - node.physicalSizeBytes)
        : 0;
    if (freeBytes >= expansionNeeded) {
        item.passed = true;
        item.details = L"Available space (" + formatBytes(freeBytes) + L") meets the maximum needed (" +
                       formatBytes(expansionNeeded) + L" to reach full " + formatBytes(node.virtualSizeBytes) + L").";
    } else {
        item.passed = false;
        item.details = L"FAIL: Not enough free space on this drive (" + formatBytes(freeBytes) +
                       L" free, need at least " + formatBytes(expansionNeeded) +
                       L") for this virtual disk to expand to its full " + formatBytes(node.virtualSizeBytes) +
                       L" size at startup (booting will crash). Free up host space or use a smaller disk.";
    }
    return item;
}

ValidationItem checkHostBitLocker(const std::wstring& rootPath,
                                  const std::wstring& probeRoot,
                                  bool isRemotePath) {
    ValidationItem item;
    item.checkName = L"Host Drive BitLocker Encryption";
    item.isCritical = false; // Warning only
    bool isLocked = !isRemotePath && isBitLockerProtected(probeRoot);
    if (!isLocked) {
        item.passed = true;
        item.details = isRemotePath
            ? L"Skipped BitLocker check on network path."
            : L"Host drive is not locked or encrypted by BitLocker.";
    } else {
        item.passed = false;
        item.details = L"WARNING: BitLocker encryption is active on host drive (" + rootPath +
                       L"). Windows Boot Manager may not be able to unlock a BitLocker-encrypted drive before Windows starts.";
    }
    return item;
}

ValidationItem checkParentChainIntegrity(const std::wstring& absStr, const vhdx::VhdxNode& node) {
    ValidationItem item;
    item.checkName = L"Parent Chain Integrity";
    item.isCritical = true;

    if (node.type != vhdx::VhdxType::DIFFERENCING) {
        item.passed = true;
        item.details = L"Standalone virtual disk (no base image dependencies).";
        return item;
    }

    std::wstring currentChild = absStr;
    bool chainOk = true;
    int depth = 0;
    std::wstring failureReason;
    std::vector<std::wstring> visited;

    bool hasCachedNode = true;
    vhdx::VhdxNode cachedNode = node;

    while (true) {
        depth++;
        if (depth > 16) {
            chainOk = false;
            failureReason = L"Too many chained sandbox layers (>16 layers deep).";
            break;
        }

        // Check for cyclic dependency using canonical paths (folds case, .., \\?\, SUBST, and symlinks)
        std::wstring normCurrent = canonicalizeExistingPathLower(currentChild);
        if (std::find(visited.begin(), visited.end(), normCurrent) != visited.end()) {
            chainOk = false;
            failureReason = L"Circular link loop detected in sandbox chain: " + currentChild;
            break;
        }
        visited.push_back(normCurrent);

        vhdx::VhdxNode curNode;
        if (hasCachedNode) {
            curNode = std::move(cachedNode);
            hasCachedNode = false;
        } else if (!vhdx::VhdxManager::instance().queryVhdxInfo(currentChild, curNode)) {
            chainOk = false;
            failureReason = L"Cannot read sandbox file details: " + currentChild;
            break;
        }

        if (curNode.type != vhdx::VhdxType::DIFFERENCING) {
            break;
        }

        std::wstring parentPath = curNode.parentPath;
        if (parentPath.empty()) {
            chainOk = false;
            failureReason = L"Sandbox copy is missing the path to its base image: " + currentChild;
            break;
        }

        if (!std::filesystem::path(parentPath).is_absolute()) {
            auto parentDir = std::filesystem::path(currentChild).parent_path();
            parentPath = (parentDir / parentPath).lexically_normal().wstring();
        } else {
            parentPath = std::filesystem::path(parentPath).lexically_normal().wstring();
        }

        std::error_code ecCheck;
        if (!std::filesystem::exists(parentPath, ecCheck) || !std::filesystem::is_regular_file(parentPath, ecCheck)) {
            chainOk = false;
            failureReason = L"Base image file is missing on disk: " + parentPath;
            break;
        }

        vhdx::VhdxNode parentNode;
        if (!vhdx::VhdxManager::instance().queryVhdxInfo(parentPath, parentNode)) {
            chainOk = false;
            failureReason = L"Cannot read base image file header: " + parentPath;
            break;
        }

        if (!IsEqualGUID(curNode.parentUniqueId, GUID_NULL) &&
            !IsEqualGUID(parentNode.uniqueId, GUID_NULL) &&
            !IsEqualGUID(curNode.parentUniqueId, parentNode.uniqueId)) {
            chainOk = false;
            failureReason = L"Base image was modified after this sandbox was created (ID mismatch): " + parentPath;
            break;
        }

        // Audit ancestor file/host integrity (NTFS, non-RAMDisk, non-network, non-compressed/encrypted, BitLocker)
        std::wstring pRoot, pProbe;
        bool pRemote = false;
        bool pDevNs = (parentPath.rfind(L"\\\\?\\", 0) == 0 || parentPath.rfind(L"\\\\.\\", 0) == 0);
        resolveRootAndNetworkStatus(parentPath, std::filesystem::path(parentPath), pDevNs, pRoot, pProbe, pRemote);
        if (pRemote) {
            chainOk = false;
            failureReason = L"Ancestor base image resides on a network location: " + parentPath;
            break;
        }
        if (isWinPeRamdiskPath(parentPath)) {
            chainOk = false;
            failureReason = L"Ancestor base image resides on the volatile WinPE RAMDisk: " + parentPath;
            break;
        }
        bool pBitLocker = isBitLockerProtected(pProbe);
        if (!isVolumeNTFS(pRoot)) {
            chainOk = false;
            failureReason = pBitLocker
                ? (L"Ancestor base image drive is locked by BitLocker: " + pRoot)
                : (L"Ancestor base image drive is NOT NTFS: " + pRoot + L" (" + parentPath + L")");
            break;
        }
        DWORD pAttrs = GetFileAttributesW(parentPath.c_str());
        if (pAttrs != INVALID_FILE_ATTRIBUTES &&
            ((pAttrs & FILE_ATTRIBUTE_COMPRESSED) != 0 || (pAttrs & FILE_ATTRIBUTE_ENCRYPTED) != 0)) {
            chainOk = false;
            failureReason = L"Ancestor base image uses NTFS compression or EFS encryption (unsupported for boot): " + parentPath;
            break;
        }
        if (pBitLocker) {
            item.details += L"[Note: BitLocker active on ancestor drive " + pRoot + L"] ";
        }

        if (!parentNode.isReadOnly) {
            item.details += L"[Note: Base image " + parentNode.fileName + L" is not marked Read-Only] ";
        }

        currentChild = parentPath;
        cachedNode = std::move(parentNode);
        hasCachedNode = true;
    }

    if (depth > 3) {
        item.details += L"[Note: Sandbox chain has " + std::to_wstring(depth) + L" layers (deeper than 3 may be slower)] ";
    }

    item.passed = chainOk;
    if (chainOk) {
        item.details += L"Base image link chain is healthy (depth=" + std::to_wstring(depth) + L").";
    } else {
        item.details = L"FAIL: " + failureReason;
    }
    return item;
}

ValidationItem checkDuplicateBootPathCollision(const std::wstring& absStr,
                                               const std::wstring& rootPath,
                                               bool isRemotePath) {
    ValidationItem item;
    item.checkName = L"Duplicate Boot Path Collision Check";
    item.isCritical = false; // Warning only

    std::wstring rootWithSlash = ensureTrailingBackslash(rootPath);
    wchar_t targetVolGuidBuf[128] = {};
    std::wstring targetVolGuid;
    std::wstring substRealDriveShort;
    if (!rootWithSlash.empty()) {
        if (GetVolumeNameForVolumeMountPointW(rootWithSlash.c_str(), targetVolGuidBuf, ARRAYSIZE(targetVolGuidBuf))) {
            targetVolGuid = targetVolGuidBuf;
        } else if (startsWithIgnoreCase(rootWithSlash, L"\\\\?\\Volume{")) {
            targetVolGuid = rootWithSlash;
        } else if (rootWithSlash.size() >= 2 && isAsciiDriveLetter(rootWithSlash[0]) && rootWithSlash[1] == L':') {
            // Handle SUBST / DefineDosDevice drives so we resolve their real backing volume GUID
            std::wstring dosTarget = queryDosDeviceDynamic(rootWithSlash.substr(0, 2));
            if (dosTarget.rfind(L"\\??\\", 0) == 0 && dosTarget.size() >= 6 &&
                isAsciiDriveLetter(dosTarget[4]) && dosTarget[5] == L':') {
                std::wstring realRoot = std::wstring(1, dosTarget[4]) + L":\\";
                substRealDriveShort = std::wstring(1, dosTarget[4]) + L":";
                if (GetVolumeNameForVolumeMountPointW(realRoot.c_str(), targetVolGuidBuf, ARRAYSIZE(targetVolGuidBuf))) {
                    targetVolGuid = targetVolGuidBuf;
                }
            }
        }
    }

    auto stripDosDeviceNs = [](std::wstring& p) {
        if ((p.rfind(L"\\\\?\\", 0) == 0 || p.rfind(L"\\\\.\\", 0) == 0) &&
            !startsWithIgnoreCase(p, L"\\\\?\\Volume{") &&
            !startsWithIgnoreCase(p, L"\\\\?\\UNC\\")) {
            p.erase(0, 4);
        }
    };
    std::wstring volPrefix = stripTrailingSlashes(rootPath);
    std::wstring normAbsStr = absStr;
    stripDosDeviceNs(volPrefix);
    stripDosDeviceNs(normAbsStr);

    if (startsWithIgnoreCase(normAbsStr, L"\\\\?\\Volume{") &&
        !startsWithIgnoreCase(volPrefix, L"\\\\?\\Volume{") &&
        !volPrefix.empty() && !targetVolGuid.empty()) {
        std::wstring cleanGuidPrefix = stripTrailingSlashes(targetVolGuid);
        if (startsWithIgnoreCase(normAbsStr, cleanGuidPrefix) &&
            (normAbsStr.size() == cleanGuidPrefix.size() || normAbsStr[cleanGuidPrefix.size()] == L'\\')) {
            normAbsStr = volPrefix + normAbsStr.substr(cleanGuidPrefix.size());
        }
    }

    bool isLocalVolumeRoot = !isRemotePath && !volPrefix.empty() && !targetVolGuid.empty();
    bool hasLocalDriveRoot = (volPrefix.size() >= 2 && isAsciiDriveLetter(volPrefix[0]) && volPrefix[1] == L':');

    if ((!isLocalVolumeRoot && !hasLocalDriveRoot) ||
        normAbsStr.size() <= volPrefix.size() ||
        !startsWithIgnoreCase(normAbsStr, volPrefix)) {
        item.passed = true;
        item.details = L"File is not on a local drive; skipped duplicate path check.";
        return item;
    }

    // Extract path relative to volume mount root (handles C:\, C:\mnt\data\ mount points, and \\?\Volume{...}\ roots)
    std::wstring relToDrive = normAbsStr.substr(volPrefix.size());
    if (!relToDrive.empty() && relToDrive[0] != L'\\') {
        relToDrive = L"\\" + relToDrive;
    }

    std::vector<std::wstring> collisionDrives;
    ErrorModeGuard errGuard;

    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        wchar_t driveLetter = static_cast<wchar_t>(L'A' + i);
        std::wstring driveRoot = std::wstring(1, driveLetter) + L":\\";
        std::wstring driveShort = std::wstring(1, driveLetter) + L":";

        // Skip only the target's actual hosting volume (compare Volume GUID when available so
        // NTFS folder mount points like C:\mnt\usb\ still check C:\ itself for collisions).
        wchar_t candVolBuf[128] = {};
        if (!targetVolGuid.empty() &&
            GetVolumeNameForVolumeMountPointW(driveRoot.c_str(), candVolBuf, ARRAYSIZE(candVolBuf))) {
            if (_wcsicmp(candVolBuf, targetVolGuid.c_str()) == 0) {
                continue;
            }
        } else if (_wcsicmp(volPrefix.c_str(), driveShort.c_str()) == 0 ||
                   (!substRealDriveShort.empty() && _wcsicmp(substRealDriveShort.c_str(), driveShort.c_str()) == 0)) {
            continue;
        }

        UINT driveType = GetDriveTypeW(driveRoot.c_str());
        if (driveType != DRIVE_FIXED && driveType != DRIVE_REMOVABLE) {
            continue;
        }

        std::wstring testPath = driveShort + relToDrive;
        std::error_code ecDrive;
        if (std::filesystem::is_regular_file(testPath, ecDrive) && !ecDrive) {
            collisionDrives.push_back(driveShort);
        }
    }

    // Also inspect unlettered fixed/removable volumes (common in WinPE when automount is disabled)
    wchar_t volBuf[MAX_PATH] = {};
    HANDLE hVolFind = FindFirstVolumeW(volBuf, ARRAYSIZE(volBuf));
    if (hVolFind != INVALID_HANDLE_VALUE) {
        std::wstring relNoLead = (!relToDrive.empty() && relToDrive[0] == L'\\') ? relToDrive.substr(1) : relToDrive;
        do {
            std::wstring volName = volBuf;
            if (!targetVolGuid.empty() && _wcsicmp(volName.c_str(), targetVolGuid.c_str()) == 0) {
                continue;
            }
            auto mountPaths = getVolumeMountPaths(volName);
            bool hasDriveLetterMount = false;
            for (const auto& mp : mountPaths) {
                if (mp.size() == 3 && isAsciiDriveLetter(mp[0]) && mp[1] == L':' && mp[2] == L'\\') {
                    hasDriveLetterMount = true;
                    break;
                }
            }
            if (hasDriveLetterMount) {
                continue; // Already checked above via A:\..Z:\ loop
            }
            UINT dt = GetDriveTypeW(volName.c_str());
            if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE) {
                continue;
            }
            std::wstring testVolPath = ensureTrailingBackslash(volName) + relNoLead;
            std::error_code ecVol;
            if (std::filesystem::is_regular_file(testVolPath, ecVol) && !ecVol) {
                std::wstring shortVol = stripTrailingSlashes(volName);
                if (shortVol.rfind(L"\\\\?\\", 0) == 0) shortVol.erase(0, 4);
                collisionDrives.push_back(L"[Hidden " + shortVol + L"]");
            }
        } while (FindNextVolumeW(hVolFind, volBuf, ARRAYSIZE(volBuf)));
        FindVolumeClose(hVolFind);
    }

    if (collisionDrives.empty()) {
        item.passed = true;
        item.details = L"No duplicate files with the same path found on other drives.";
    } else {
        item.passed = false;
        std::wstring driveList;
        for (const auto& d : collisionDrives) driveList += d + L" ";
        item.details = L"WARNING: Another drive (" + driveList + L") also has a file at " + relToDrive +
                       L". Auto-Find startup entries search drives automatically and might pick the wrong copy.";
    }
    return item;
}

} // namespace

PreFlightReport PreFlightValidator::validateVhdx(const std::wstring& vhdxPath) {
    PreFlightReport report;
    report.overallPass = true;

    const std::wstring cleanPath = stripQuotesAndTrim(vhdxPath);
    report.targetVhdxPath = cleanPath;

    if (cleanPath.empty()) {
        appendCheck(report, makeFailItem(L"VHDX File Accessibility", true, L"No VHDX file path specified."));
        return report;
    }

    std::error_code ec;
    const bool alreadyWin32DeviceNs = (cleanPath.rfind(L"\\\\?\\", 0) == 0 || cleanPath.rfind(L"\\\\.\\", 0) == 0);
    std::wstring absStr = cleanPath;
    std::filesystem::path absP;
    if (alreadyWin32DeviceNs) {
        absP = std::filesystem::path(cleanPath);
    } else {
        absP = std::filesystem::absolute(cleanPath, ec).lexically_normal();
        if (ec) {
            appendCheck(report, makeFailItem(L"VHDX File Accessibility", true, L"Invalid file path syntax: " + cleanPath));
            return report;
        }
        absStr = absP.wstring();
    }

    DWORD fileAttrCheck = GetFileAttributesW(absStr.c_str());
    bool fileExistsAndRegular = (fileAttrCheck != INVALID_FILE_ATTRIBUTES) &&
                                ((fileAttrCheck & FILE_ATTRIBUTE_DIRECTORY) == 0);
    if (!fileExistsAndRegular) {
        appendCheck(report, makeFailItem(L"VHDX File Accessibility", true, L"Target VHDX file does not exist on disk: " + absStr));
        return report;
    }

    vhdx::VhdxNode node;
    if (!vhdx::VhdxManager::instance().queryVhdxInfo(absStr, node)) {
        appendCheck(report, makeFailItem(L"VHDX File Accessibility", true,
            L"Failed to inspect VHDX header via virtdisk.dll (file locked or corrupt)"));
        return report;
    }

    std::wstring rootPath;
    std::wstring probeRoot;
    bool isRemotePath = false;
    resolveRootAndNetworkStatus(absStr, absP, alreadyWin32DeviceNs, rootPath, probeRoot, isRemotePath);

    appendCheck(report, checkHostFilesystem(absStr, rootPath, probeRoot, isRemotePath));
    appendCheck(report, checkWritableAttributes(absStr, node));
    appendCheck(report, checkFreeSpaceForExpansion(node, rootPath, probeRoot, isRemotePath));
    appendCheck(report, checkHostBitLocker(rootPath, probeRoot, isRemotePath));
    appendCheck(report, checkParentChainIntegrity(absStr, node));
    appendCheck(report, checkDuplicateBootPathCollision(absStr, rootPath, isRemotePath));

    return report;
}

} // namespace core
