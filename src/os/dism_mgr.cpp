#include "os/dism_mgr.hpp"
#include "core/guards.hpp"
#include "core/logger.hpp"
#include "core/proc.hpp"
#include "core/sysinfo.hpp"
#include "core/utils.hpp"

#include <windows.h>
#include <virtdisk.h>
#include <filesystem>
#include <sstream>
#include <algorithm>
#include <initializer_list>
#include <regex>
#include <vector>
#include <cerrno>
#include <cwctype>

namespace dism {

static void setDismErr(std::wstring* outError, const std::wstring& msg) {
    if (outError) {
        *outError = msg;
    }
}

static bool hasWimExtension(const std::filesystem::path& p) {
    std::wstring ext = p.extension().wstring();
    return core::equalsIgnoreCase(ext, L".wim") ||
           core::equalsIgnoreCase(ext, L".esd") ||
           core::equalsIgnoreCase(ext, L".swm");
}

static bool isWin8OrNewerHost() {
    using PFN_RtlGetVersion = LONG (WINAPI*)(PRTL_OSVERSIONINFOW);
    HMODULE hNt = GetModuleHandleW(L"ntdll.dll");
    if (!hNt) return true;
    auto pRtl = reinterpret_cast<PFN_RtlGetVersion>(
        reinterpret_cast<void*>(GetProcAddress(hNt, "RtlGetVersion")));
    RTL_OSVERSIONINFOW vi = {};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (pRtl && pRtl(&vi) == 0) {
        return vi.dwMajorVersion > 6 || (vi.dwMajorVersion == 6 && vi.dwMinorVersion >= 2);
    }
    return true;
}

static std::wstring formatDismFailureMessage(const wchar_t* opName, const core::ProcessResult& res) {
    std::wstring errDetail = core::extractProcessDetail(res);
    std::wstring prefix = std::wstring(L"DISM ") + opName + L" failed (exit " + std::to_wstring(res.exitCode) + L")";
    if (res.exitCode == ERROR_FILE_NOT_FOUND) {
        return prefix + L": DISM executable or target file missing (" + errDetail + L").";
    }
    if (res.exitCode == ERROR_BAD_FORMAT) {
        return prefix + L": architecture mismatch (32-bit/64-bit) or corrupted image file (" + errDetail + L").";
    }
    if (res.exitCode == ERROR_NOT_SUPPORTED) {
        return prefix + L": operation or image compression (e.g. ESD/Windows 11) is not supported by this DISM build (" + errDetail + L").";
    }
    if (res.exitCode == 87) {
        return prefix + L": invalid option or Windows 7 inbox DISM lacks this command; run on Windows 8+ or modern WinPE (" + errDetail + L").";
    }
    if (res.exitCode == ERROR_DISK_FULL) {
        return prefix + L": insufficient disk or scratch space; free space on the target/host drive (" + errDetail + L").";
    }
    if (res.exitCode == 740) {
        return L"DISM requires Administrator privileges (Error 740). Run as Administrator.";
    }
    return prefix + L": " + errDetail;
}

static core::ProcessResult runDismCommand(const std::wstring& argsWithoutEnglish,
                                          core::OutputCallback cb = nullptr,
                                          const std::wstring& tempDirOverride = L"",
                                          const std::wstring& logDirOverride = L"") {
    bool tryEnglish = isWin8OrNewerHost();
    std::wstring dismExe;
    std::wstring workDir;

    auto fileExists = [](const std::wstring& p) -> bool {
        if (p.empty()) return false;
        DWORD a = GetFileAttributesW(p.c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    };

    const bool inWinPE = core::isWinPeEnvironment();
    std::vector<std::wstring> extraDirs;
    if (inWinPE) {
        std::wstring winSources = core::getWindowsDriveRoot() + L"sources";
        extraDirs.push_back(winSources);
        if (!core::equalsIgnoreCase(winSources, L"X:\\sources")) {
            extraDirs.push_back(L"X:\\sources");
        }
        // In WinPE / Setup media, prefer <winRoot>\sources\dism.exe (ADK setup engine) over stripped WinRE System32
        for (const auto& dir : extraDirs) {
            std::wstring cand = core::ensureTrailingBackslash(dir) + L"dism.exe";
            if (fileExists(cand) && core::isPeExecutableCompatibleWithHost(cand)) {
                dismExe = L"\"" + cand + L"\"";
                workDir = dir;
                break;
            }
        }
    }

    if (dismExe.empty()) {
        std::wstring probed = core::probeSystemToolPath(L"dism.exe", extraDirs);
        std::wstring cleanProbed = core::stripQuotesAndTrim(probed);
        if (fileExists(cleanProbed) && core::isPeExecutableCompatibleWithHost(cleanProbed)) {
            dismExe = probed;
            std::filesystem::path dp(cleanProbed);
            if (core::equalsIgnoreCase(dp.parent_path().filename().wstring(), L"sources")) {
                workDir = dp.parent_path().wstring();
            }
        }
    }

    if (dismExe.empty()) {
        core::ProcessResult missing;
        missing.exitCode = ERROR_FILE_NOT_FOUND;
        missing.stderrStr = L"dism.exe not found in WinPE sources, System32, or system PATH.";
        LOG_ERR(missing.stderrStr);
        return missing;
    }

    std::wstring effectiveTemp = tempDirOverride;
    if (effectiveTemp.empty() && inWinPE) {
        effectiveTemp = core::getOffRamdiskTempDirectory(2ULL * 1024 * 1024);
    }
    std::wstring logArg;
    if (!logDirOverride.empty()) {
        std::wstring logFile = core::ensureTrailingBackslash(logDirOverride) + L"dism.log";
        logArg = L" /LogPath:\"" + logFile + L"\"";
    }

    std::wstring cmd = dismExe + (tryEnglish ? L" /English " : L" ") + argsWithoutEnglish + logArg;
    auto res = core::runProcess(cmd, workDir, cb, 0, effectiveTemp);
    if (res.exitCode == 87 && (!logArg.empty() || tryEnglish)) {
        if (tryEnglish) {
            std::wstring cmdNoEngWithLog = dismExe + L" " + argsWithoutEnglish + logArg;
            auto rNoEng = core::runProcess(cmdNoEngWithLog, workDir, cb, 0, effectiveTemp);
            if (rNoEng.exitCode != 87) return rNoEng;
        }
        if (!logArg.empty() && tryEnglish) {
            std::wstring cmdNoLog = dismExe + L" /English " + argsWithoutEnglish;
            auto r1 = core::runProcess(cmdNoLog, workDir, cb, 0, effectiveTemp);
            if (r1.exitCode != 87) return r1;
        }
        std::wstring fallbackCmd = dismExe + L" " + argsWithoutEnglish;
        auto retryRes = core::runProcess(fallbackCmd, workDir, cb, 0, effectiveTemp);
        if (retryRes.exitCode == 0 || retryRes.exitCode != 87) {
            return retryRes;
        }
    }
    return res;
}

std::wstring DismManager::buildSwmArg(const std::wstring& imagePath) {
    std::wstring cleanImg = core::stripQuotesAndTrim(imagePath);
    if (cleanImg.empty()) {
        return L"";
    }
    std::filesystem::path p(cleanImg);
    if (!core::equalsIgnoreCase(p.extension().wstring(), L".swm")) {
        return L"";
    }

    std::wstring origStem = p.stem().wstring();
    std::wstring digitPrefix = origStem;
    while (!digitPrefix.empty() && iswdigit(static_cast<wint_t>(digitPrefix.back()))) {
        digitPrefix.pop_back();
    }
    std::wstring digitSuffix = origStem.substr(digitPrefix.size());
    bool isPartOneSuffix = !digitPrefix.empty() && !digitSuffix.empty() &&
        digitSuffix.back() == L'1' &&
        std::all_of(digitSuffix.begin(), digitSuffix.end() - 1, [](wchar_t ch) { return ch == L'0'; });

    std::error_code ec;
    if (std::filesystem::exists(p, ec) && !ec) {
        if (std::filesystem::exists(p.parent_path() / (origStem + L"2.swm"), ec) && !ec) {
            return L" /SWMFile:\"" + (p.parent_path() / (origStem + L"*.swm")).wstring() + L"\"";
        }
        // Only treat the full trailing digit suffix as a split-archive part index when it
        // represents part 1 ("1", "01", "001", ...), so unrelated stems like win11.swm + win12.swm
        // or build25.swm are not grouped while zero-padded part01..part10 match <prefix>*.swm.
        if (isPartOneSuffix) {
            std::wstring twoSuffix = digitSuffix;
            twoSuffix.back() = L'2';
            if (std::filesystem::exists(p.parent_path() / (digitPrefix + twoSuffix + L".swm"), ec) && !ec) {
                return L" /SWMFile:\"" + (p.parent_path() / (digitPrefix + L"*.swm")).wstring() + L"\"";
            }
        }
        return L" /SWMFile:\"" + cleanImg + L"\"";
    }

    if (isPartOneSuffix) {
        std::wstring swmPattern = (p.parent_path() / (digitPrefix + L"*.swm")).wstring();
        return L" /SWMFile:\"" + swmPattern + L"\"";
    }
    return L" /SWMFile:\"" + cleanImg + L"\"";
}

std::wstring WimImageInfo::getFormattedSize() const {
    return core::formatBytes(sizeBytes);
}

WindowsVersionFamily WimImageInfo::getVersionFamily() const {
    std::wstring lowerName = core::toLower(name);

    if (majorVersion >= 11) {
        return WindowsVersionFamily::WINDOWS_FUTURE;
    }
    if (majorVersion == 6 && minorVersion == 1) return WindowsVersionFamily::WINDOWS_7;
    if (majorVersion == 6 && (minorVersion == 2 || minorVersion == 3)) return WindowsVersionFamily::WINDOWS_8;
    if (majorVersion == 10 && buildNumber > 0 && buildNumber < 22000) return WindowsVersionFamily::WINDOWS_10;
    if (majorVersion == 10 && buildNumber >= 22000) return WindowsVersionFamily::WINDOWS_11;

    // Fallback parsing based on image Name
    if (lowerName.find(L"windows 7") != std::wstring::npos || lowerName.find(L"server 2008") != std::wstring::npos) {
        return WindowsVersionFamily::WINDOWS_7;
    }
    if (lowerName.find(L"windows 8") != std::wstring::npos || lowerName.find(L"server 2012") != std::wstring::npos) {
        return WindowsVersionFamily::WINDOWS_8;
    }
    if (lowerName.find(L"windows 11") != std::wstring::npos || lowerName.find(L"server 2025") != std::wstring::npos) {
        return WindowsVersionFamily::WINDOWS_11;
    }
    if (lowerName.find(L"windows 10") != std::wstring::npos || lowerName.find(L"server 2016") != std::wstring::npos ||
        lowerName.find(L"server 2019") != std::wstring::npos || lowerName.find(L"server 2022") != std::wstring::npos) {
        return WindowsVersionFamily::WINDOWS_10;
    }
    return WindowsVersionFamily::UNKNOWN;
}

std::wstring WimImageInfo::getVersionFamilyName() const {
    switch (getVersionFamily()) {
    case WindowsVersionFamily::WINDOWS_7:      return L"Windows 7 (NT 6.1)";
    case WindowsVersionFamily::WINDOWS_8:      return L"Windows 8 / 8.1";
    case WindowsVersionFamily::WINDOWS_10:     return L"Windows 10";
    case WindowsVersionFamily::WINDOWS_11:     return L"Windows 11";
    case WindowsVersionFamily::WINDOWS_FUTURE: return L"Newer Windows (NT 11+)";
    default:                                   return L"Windows (Unknown Version)";
    }
}

DismManager& DismManager::instance() {
    static DismManager mgr;
    return mgr;
}

static core::OutputCallback makeDismProgressCallback(const ProgressCallback& onProgress) {
    return [onProgress](const std::wstring& line) {
        double pct = DismManager::parseProgressPercent(line);
        if (pct >= 0.0 && onProgress) {
            onProgress(std::clamp(pct / 100.0, 0.0, 1.0), line);
        }
    };
}

static bool splitColonKeyValue(const std::wstring& line, std::wstring& outKey, std::wstring& outVal) {
    std::wstring trimmed = core::trim(line);
    if (trimmed.empty()) return false;
    auto colonPos = trimmed.find(L':');
    if (colonPos == std::wstring::npos) return false;
    outKey = core::trim(trimmed.substr(0, colonPos));
    outVal = core::trim(trimmed.substr(colonPos + 1));
    return true;
}

static uint32_t parseVersionToken(const std::wstring& token) {
    if (token.empty()) return 0;
    errno = 0;
    wchar_t* endP = nullptr;
    unsigned long pv = std::wcstoul(token.c_str(), &endP, 10);
    return (errno == ERANGE || endP != token.c_str() + token.size()) ? 0 : static_cast<uint32_t>(pv);
}

static bool looksLikeIsoMediaRoot(DismManager& mgr, const std::wstring& rootSlash) {
    if (GetFileAttributesW((rootSlash + L"sources").c_str()) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    return !mgr.findInstallImage(rootSlash).empty();
}

static bool resolveExactIsoDeviceTarget(HANDLE hIso, std::wstring& outTarget) {
    outTarget.clear();
    std::vector<wchar_t> physPath(1024, 0);
    ULONG physSize = static_cast<ULONG>(physPath.size() * sizeof(wchar_t));
    if (GetVirtualDiskPhysicalPath(hIso, &physSize, physPath.data()) != ERROR_SUCCESS) {
        return false;
    }
    std::wstring devPath(physPath.data());
    if (devPath.rfind(L"\\\\.\\", 0) == 0) {
        outTarget = core::queryDosDeviceDynamic(devPath.substr(4));
        return !outTarget.empty();
    }
    return false;
}

static wchar_t matchDriveForDeviceTarget(const std::wstring& deviceTarget) {
    if (deviceTarget.empty()) return 0;
    for (int i = 0; i < 26; ++i) {
        wchar_t drv[3] = { static_cast<wchar_t>(L'A' + i), L':', 0 };
        std::wstring existingTarget = core::queryDosDeviceDynamic(drv);
        if (!existingTarget.empty() && _wcsicmp(existingTarget.c_str(), deviceTarget.c_str()) == 0) {
            return static_cast<wchar_t>(L'A' + i);
        }
    }
    return 0;
}

static wchar_t tryAssignIsoDriveLetter(DismManager& mgr,
                                       const std::wstring& exactDevTarget,
                                       core::IsoMountGuard& localGuard) {
    if (exactDevTarget.empty()) return 0;

    wchar_t assignedLetter = matchDriveForDeviceTarget(exactDevTarget);
    if (assignedLetter != 0) return assignedLetter;

    wchar_t freeCandidate = core::findFreeDriveLetter();
    if (freeCandidate == 0) return 0;

    std::wstring driveStr = std::wstring(1, freeCandidate) + L":";
    std::wstring mountPoint = driveStr + L"\\";
    auto isReadableIsoRoot = [&]() -> bool {
        return looksLikeIsoMediaRoot(mgr, mountPoint) ||
               GetVolumeInformationW(mountPoint.c_str(), nullptr, 0, nullptr, nullptr, nullptr, nullptr, 0);
    };

    auto isReadableIsoRootWithWait = [&]() -> bool {
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (isReadableIsoRoot()) return true;
            Sleep(150);
        }
        return false;
    };

    std::wstring matchedVol = core::findVolumeGuidByDosTarget(exactDevTarget);
    if (!matchedVol.empty() && SetVolumeMountPointW(mountPoint.c_str(), matchedVol.c_str())) {
        localGuard.setDriveLetter(freeCandidate, true);
        if (isReadableIsoRootWithWait()) {
            LOG_INFO(L"Assigned drive letter " + driveStr + L" to ISO via SetVolumeMountPoint");
            return freeCandidate;
        }
        localGuard.setDriveLetter(0, false);
    }

    if (DefineDosDeviceW(DDD_RAW_TARGET_PATH, driveStr.c_str(), exactDevTarget.c_str())) {
        localGuard.setDriveLetter(freeCandidate, true);
        if (isReadableIsoRootWithWait()) {
            LOG_INFO(L"Assigned drive letter " + driveStr + L" to ISO via DefineDosDeviceW");
            return freeCandidate;
        }
        localGuard.setDriveLetter(0, false);
    }
    return 0;
}

wchar_t DismManager::mountIso(const std::wstring& rawIsoPath, core::IsoMountGuard& outGuard, std::wstring* outError) {
    core::ErrorModeGuard errMode;
    std::wstring isoPath = core::stripQuotesAndTrim(rawIsoPath);
    LOG_INFO(L"Mounting ISO: " + isoPath);

    std::error_code ecIso;
    if (isoPath.empty() || !std::filesystem::is_regular_file(isoPath, ecIso) || ecIso) {
        setDismErr(outError, L"ISO file not found or is not a regular file: " + isoPath);
        LOG_ERR(L"mountIso failed: invalid file path: " + isoPath);
        return 0;
    }

    VIRTUAL_STORAGE_TYPE storageType = {};
    storageType.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_ISO;
    storageType.VendorId = VIRTUAL_STORAGE_TYPE_VENDOR_MICROSOFT;

    OPEN_VIRTUAL_DISK_PARAMETERS openParams = {};
    openParams.Version = OPEN_VIRTUAL_DISK_VERSION_1;

    HANDLE hIso = INVALID_HANDLE_VALUE;
    DWORD ret = OpenVirtualDisk(&storageType,
                                isoPath.c_str(),
                                static_cast<VIRTUAL_DISK_ACCESS_MASK>(VIRTUAL_DISK_ACCESS_ATTACH_RO | VIRTUAL_DISK_ACCESS_DETACH | VIRTUAL_DISK_ACCESS_GET_INFO),
                                OPEN_VIRTUAL_DISK_FLAG_NONE,
                                &openParams,
                                &hIso);

    if (ret != ERROR_SUCCESS || hIso == INVALID_HANDLE_VALUE) {
        if (ret == ERROR_NOT_SUPPORTED || ret == ERROR_INVALID_PARAMETER ||
            ret == ERROR_FILE_NOT_FOUND || ret == ERROR_INVALID_FUNCTION ||
            core::detectEnvironment().isWinPE) {
            setDismErr(outError, L"Could not mount ISO natively (" + core::formatWin32ErrorSummary(ret) +
                                 L"). WinPE recovery media and Windows 7 may lack virtual-DVD ISO mounting; "
                                 L"mount/insert the ISO in your VM or PC drive (e.g. D:\\) or extract it and select sources\\install.wim directly.");
        } else {
            setDismErr(outError, L"Could not open ISO file: " + core::formatWin32ErrorSummary(ret));
        }
        LOG_ERR(L"OpenVirtualDisk failed for ISO: " + std::to_wstring(ret));
        return 0;
    }

    ATTACH_VIRTUAL_DISK_PARAMETERS attachParams = {};
    attachParams.Version = ATTACH_VIRTUAL_DISK_VERSION_1;

    DWORD drivesBefore = GetLogicalDrives();

    DWORD attachRet = AttachVirtualDisk(hIso, nullptr, ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY, 0, &attachParams, nullptr);
    if (attachRet != ERROR_SUCCESS && attachRet != ERROR_ALREADY_EXISTS) {
        CloseHandle(hIso);
        if (attachRet == ERROR_NOT_SUPPORTED || attachRet == ERROR_INVALID_FUNCTION ||
            attachRet == ERROR_DEV_NOT_EXIST || core::detectEnvironment().isWinPE) {
            setDismErr(outError, L"Could not attach ISO image (" + core::formatWin32ErrorSummary(attachRet) +
                                 L"). In WinPE, mount the ISO via your VM/USB drive (e.g. D:\\) or extract it and select sources\\install.wim directly.");
        } else {
            setDismErr(outError, L"Could not mount ISO image: " + core::formatWin32ErrorSummary(attachRet));
        }
        LOG_ERR(L"AttachVirtualDisk failed for ISO: " + std::to_wstring(attachRet));
        return 0;
    }

    // Protect ISO handle and any custom drive letter immediately with RAII + EmergencyRegistry
    core::IsoMountGuard localGuard(hIso);
    localGuard.setOwnsAttachment(attachRet == ERROR_SUCCESS);
    localGuard.setAttached(true);

    bool ownsAttachment = localGuard.ownsAttachment();
    wchar_t assignedLetter = 0;

    // Fast path: match the exact physical device for hIso first so concurrent unrelated CD mounts cannot be hijacked
    std::wstring exactDevTarget;
    if (ownsAttachment) {
        for (int retry = 0; retry < 15; ++retry) {
            Sleep(200);
            if (resolveExactIsoDeviceTarget(hIso, exactDevTarget)) {
                assignedLetter = matchDriveForDeviceTarget(exactDevTarget);
                if (assignedLetter != 0) break;
            }
        }
    }

    if (assignedLetter == 0) {
        // Fallback 1: poll GetVirtualDiskPhysicalPath if still spinning up, then bind matched volume
        if (exactDevTarget.empty()) {
            for (int retry = 0; retry < 10; ++retry) {
                if (resolveExactIsoDeviceTarget(hIso, exactDevTarget)) {
                    break;
                }
                Sleep(100);
            }
        }
        assignedLetter = tryAssignIsoDriveLetter(*this, exactDevTarget, localGuard);
    }

    if (assignedLetter == 0 && ownsAttachment) {
        // Fallback 2: check ONLY newly appeared CD-ROM drives (never hijack an unrelated pre-existing CD/ISO drive)
        DWORD newDrives = GetLogicalDrives() & ~drivesBefore;
        for (int i = 0; i < 26; ++i) {
            if (!(newDrives & (1u << i))) continue;
            wchar_t root[4] = { static_cast<wchar_t>(L'A' + i), L':', L'\\', 0 };
            if (GetDriveTypeW(root) == DRIVE_CDROM && looksLikeIsoMediaRoot(*this, root)) {
                assignedLetter = static_cast<wchar_t>(L'A' + i);
                break;
            }
        }
    }

    if (assignedLetter != 0) {
        localGuard.setDriveLetter(assignedLetter, localGuard.driveLetter() == assignedLetter);
        outGuard = std::move(localGuard);
        LOG_INFO(L"ISO mounted at " + std::wstring(1, assignedLetter) + L":");
        return assignedLetter;
    }

    setDismErr(outError, L"ISO mounted at driver level, but no readable drive letter could be assigned.");
    LOG_ERR(L"Failed to discover or assign drive letter for mounted ISO: " + isoPath);
    localGuard.detach();
    return 0;
}

std::vector<std::wstring> DismManager::findInstallImages(const std::wstring& searchRoot) {
    std::vector<std::wstring> results;
    std::wstring normalizedRoot = core::normalizeDriveRootInput(core::stripQuotesAndTrim(searchRoot));
    if (normalizedRoot.empty()) return results;

    std::filesystem::path root(normalizedRoot);
    std::error_code ec;
    if (std::filesystem::is_regular_file(root, ec) && !ec) {
        if (hasWimExtension(root)) {
            results.push_back(root.wstring());
        }
        return results;
    }

    auto addUnique = [&](const std::wstring& p) {
        if (p.empty()) return;
        std::wstring lowP = core::toLower(p);
        for (const auto& existing : results) {
            if (core::toLower(existing) == lowP) return;
        }
        results.push_back(p);
    };

    const std::wstring hostArch = core::getHostArchitecture();
    std::vector<std::wstring> searchDirs;
    searchDirs.push_back(L"sources");
    searchDirs.push_back(L"");
    if (hostArch == L"arm64") {
        searchDirs.push_back(L"arm64\\sources");
        searchDirs.push_back(L"x64\\sources");
        searchDirs.push_back(L"amd64\\sources");
        searchDirs.push_back(L"x86\\sources");
    } else if (hostArch == L"x86") {
        searchDirs.push_back(L"x86\\sources");
        searchDirs.push_back(L"x64\\sources");
        searchDirs.push_back(L"amd64\\sources");
        searchDirs.push_back(L"arm64\\sources");
    } else {
        searchDirs.push_back(L"x64\\sources");
        searchDirs.push_back(L"amd64\\sources");
        searchDirs.push_back(L"x86\\sources");
        searchDirs.push_back(L"arm64\\sources");
    }

    static constexpr const wchar_t* kStdNames[] = {
        L"install.wim", L"install.esd", L"install.swm", L"install1.swm"
    };
    for (const auto& sub : searchDirs) {
        std::filesystem::path baseDir = sub.empty() ? root : (root / sub);
        for (const wchar_t* fname : kStdNames) {
            std::filesystem::path p = baseDir / fname;
            if (std::filesystem::is_regular_file(p, ec) && !ec) {
                addUnique(p.wstring());
            }
        }
    }

    // Fallback: check each candidate directory for custom-named .wim/.esd/.swm images (skip boot.wim)
    for (const auto& sub : searchDirs) {
        std::filesystem::path dir = sub.empty() ? root : (root / sub);
        std::error_code ecDir;
        if (!std::filesystem::is_directory(dir, ecDir) || ecDir) continue;
        std::vector<std::filesystem::path> found;
        std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ecDir);
        std::filesystem::directory_iterator end;
        while (!ecDir && it != end) {
            std::error_code ecFile;
            if (it->is_regular_file(ecFile) && !ecFile && hasWimExtension(it->path())) {
                std::wstring fname = it->path().filename().wstring();
                if (!core::equalsIgnoreCase(fname, L"boot.wim")) {
                    bool skipSwmContinuation = false;
                    if (core::equalsIgnoreCase(it->path().extension().wstring(), L".swm")) {
                        std::wstring stem = it->path().stem().wstring();
                        size_t digPos = stem.size();
                        while (digPos > 0 && iswdigit(static_cast<wint_t>(stem[digPos - 1]))) {
                            --digPos;
                        }
                        if (digPos > 0 && digPos < stem.size()) {
                            uint64_t partNum = std::wcstoull(stem.substr(digPos).c_str(), nullptr, 10);
                            std::wstring baseStem = stem.substr(0, digPos);
                            if (partNum >= 2 &&
                                (core::equalsIgnoreCase(baseStem, L"install") ||
                                 std::filesystem::is_regular_file(dir / (baseStem + L".swm"), ecFile) ||
                                 std::filesystem::is_regular_file(dir / (baseStem + L"1.swm"), ecFile))) {
                                skipSwmContinuation = true;
                            }
                        }
                    }
                    if (!skipSwmContinuation) {
                        found.push_back(it->path());
                    }
                }
            }
            it.increment(ecDir);
        }
        std::sort(found.begin(), found.end(), [](const std::filesystem::path& a, const std::filesystem::path& b) {
            return core::toLower(a.filename().wstring()) < core::toLower(b.filename().wstring());
        });
        for (const auto& fp : found) {
            addUnique(fp.wstring());
        }
    }
    return results;
}

std::wstring DismManager::findInstallImage(const std::wstring& searchRoot) {
    auto found = findInstallImages(searchRoot);
    if (!found.empty()) {
        LOG_INFO(L"Found Windows installation image: " + found[0]);
        return found[0];
    }
    return L"";
}

static uint64_t parseDigitsOnlyU64(const std::wstring& s) {
    std::wstring digits;
    bool started = false;
    for (wchar_t ch : s) {
        if (ch >= L'0' && ch <= L'9') {
            digits += ch;
            started = true;
        } else if (started && ch != L',' && ch != L'.' && ch != L' ' && ch != L'\x00A0' && ch != L'\'') {
            // Stop at unit/trailing tokens like "bytes (Index 2)" after the size number ends
            break;
        }
    }
    if (digits.empty()) return 0;
    errno = 0;
    unsigned long long val = std::wcstoull(digits.c_str(), nullptr, 10);
    return (errno == ERANGE) ? 0 : static_cast<uint64_t>(val);
}

static bool matchesAnyKey(const std::wstring& key, std::initializer_list<const wchar_t*> candidates) {
    for (const wchar_t* c : candidates) {
        if (_wcsicmp(key.c_str(), c) == 0) return true;
    }
    return false;
}

static bool isDismIndexKey(const std::wstring& key) {
    return matchesAnyKey(key, {
        L"Index", L"Dizin", L"\x00CDndice", L"\x00CEndice", L"Indeks", L"Indice", L"Indeksi",
        L"\x0418\x043D\x0434\x0435\x043A\x0441", L"\x0406\x043D\x0434\x0435\x043A\x0441",
        L"\x0395\x03C5\x03C1\x03B5\x03C4\x03AE\x03C1\x03B9\x03BF",
        L"\x0641\x0647\x0631\x0633", L"\x0627\x0644\x0641\x0647\x0631\x0633",
        L"\x05D0\x05D9\x05E0\x05D3\x05E7\x05E1",
        L"\x30A4\x30F3\x30C7\x30C3\x30AF\x30B9",
        L"\x7D22\x5F15", L"\xC778\xB371\xC2A4"
    });
}

static void parseWimKeyValue(const std::wstring& key, const std::wstring& val, WimImageInfo& info, bool overwriteText) {
    if (matchesAnyKey(key, { L"Name", L"Ad", L"Nombre", L"Nom", L"Nome", L"Nazwa", L"Naam", L"Namn", L"Navn", L"N\x00E1zev", L"N\x00E9v", L"Nimi", L"\x0418\x043C\x044F", L"\x0406\x043C'\x044F", L"\x038C\x03BD\x03BF\x03BC\x03B1", L"\x0627\x0644\x0627\x0633\x0645", L"\x05E9\x05DD", L"\x540D\x524D", L"\x540D\x79F0", L"\x540D\x7A31", L"\xC774\xB984" })) {
        if (overwriteText || info.name.empty()) info.name = val;
    } else if (matchesAnyKey(key, { L"Description", L"A\x00E7\x0131klama", L"Descripci\x00F3n", L"Descri\x00E7\x00E3o", L"Descrizione", L"Beschreibung", L"Beskrivning", L"Beskrivelse", L"Opis", L"Beschrijving", L"Popis", L"Le\x00EDr\x00E1s", L"Kuvaus", L"\x041E\x043F\x0438\x0441\x0430\x043D\x0438\x0435", L"\x041E\x043F\x0438\x0441", L"\x03A0\x03B5\x03C1\x03B9\x03B3\x03C1\x03B1\x03C6\x03AE", L"\x0627\x0644\x0648\x0635\x0641", L"\x05EA\x05D9\x05D0\x05D5\x05E8", L"\x8AAC\x660E", L"\x63CF\x8FF0", L"\x8AAA\x660E", L"\xC124\xBA85" })) {
        if (overwriteText || info.description.empty()) info.description = val;
    } else if (matchesAnyKey(key, { L"Size", L"Boyut", L"Gr\u00F6\u00DFe", L"Taille", L"Tama\x00F1o", L"Tamanho", L"Dimensione", L"Dimensioni", L"Rozmiar", L"Grootte", L"Storlek", L"St\x00F8rrelse", L"Velikost", L"M\x00E9ret", L"Koko", L"\x0420\x0430\x0437\x043C\x0435\x0440", L"\x0420\x043E\x0437\x043C\x0456\x0440", L"\x039C\x03AD\x03B3\x03B5\x03B8\x03BF\x03C2", L"\x0627\x0644\x062D\x062C\x0645", L"\x05D2\x05D5\x05D3\x05DC", L"\x30B5\x30A4\x30BA", L"\x5927\x5C0F", L"\xD06C\xAE30" })) {
        uint64_t sz = parseDigitsOnlyU64(val);
        if (sz > 0) info.sizeBytes = sz;
    } else if (matchesAnyKey(key, { L"Architecture", L"Mimari", L"Architektur", L"Arquitectura", L"Arquitetura", L"Architettura", L"Architektura", L"Architectuur", L"Arkitektur", L"Arkkitehtuuri", L"\x0410\x0440\x0445\x0438\x0442\x0435\x043A\x0442\x0443\x0440\x0430", L"\x0410\x0440\x0445\x0456\x0442\x0435\x043A\x0442\x0443\x0440\x0430", L"\x0391\x03C1\x03C7\x03B9\x03C4\x03B5\x03BA\x03C4\x03BF\x03BD\x03B9\x03BA\x03AE", L"\x0627\x0644\x0628\x0646\x064A\x0629", L"\x05D0\x05E8\x05DB\x05D9\x05D8\x05E7\x05D8\x05D5\x05E8\x05D4", L"\x30A2\x30FC\x30AD\x30C6\x30AF\x30C1\x30E3", L"\x4F53\x7CFB\x7ED3\x6784", L"\x67B6\x69CB", L"\xC544\xD0A4\xD14D\xCC98" })) {
        info.architecture = val;
    } else if (matchesAnyKey(key, { L"Version", L"S\x00FCr\x00FCm", L"Versi\x00F3n", L"Vers\x00E3o", L"Versione", L"Wersja", L"Versie", L"Verze", L"Verzi\x00F3", L"Versio", L"Versjon", L"\x0412\x0435\x0440\x0441\x0438\x044F", L"\x0412\x0435\x0440\x0441\x0456\x044F", L"\x0388\x03BA\x03B4\x03BF\x03C3\x03B7", L"\x0627\x0644\x0625\x0635\x062F\x0627\x0631", L"\x05D2\x05D9\x05E8\x05E1\x05D4", L"\x05D2\x05E8\x05E1\x05D4", L"\x30D0\x30FC\x30B8\x30E7\x30F3", L"\x7248\x672C", L"\xBC84\xC804" })) {
        info.versionStr = val;
        // Parse dot-separated version tokens (e.g. 10.0.26300 or 10.0.26300.9457)
        std::vector<uint32_t> parts;
        std::wstring curNum;
        for (wchar_t ch : val) {
            if (ch >= L'0' && ch <= L'9') {
                curNum += ch;
            } else if (ch == L'.') {
                parts.push_back(parseVersionToken(curNum));
                curNum.clear();
            }
        }
        if (!curNum.empty()) {
            parts.push_back(parseVersionToken(curNum));
        }
        if (parts.size() >= 1) info.majorVersion = parts[0];
        if (parts.size() >= 2) info.minorVersion = parts[1];
        if (parts.size() >= 3) info.buildNumber = parts[2];
    } else if (matchesAnyKey(key, { L"Major Version", L"Ana S\x00FCr\x00FCm", L"Hauptversion", L"Version principale", L"Versi\x00F3n principal", L"Vers\x00E3o Principal", L"Versione principale", L"F\x0151verzi\x00F3", L"Huvudversion", L"Hovedversjon", L"Overordnet version", L"\x041E\x0441\x043D\x043E\x0432\x043D\x0430\x044F \x0432\x0435\x0440\x0441\x0438\x044F", L"\x041E\x0441\x043D\x043E\x0432\x043D\x0430 \x0432\x0435\x0440\x0441\x0456\x044F", L"\x0627\x0644\x0625\x0635\x062F\x0627\x0631 \x0627\x0644\x0631\x0626\x064A\x0633\x064A", L"\x05D2\x05D9\x05E8\x05E1\x05D4 \x05E8\x05D0\x05E9\x05D9\x05EA", L"\x05D2\x05E8\x05E1\x05D4 \x05E8\x05D0\x05E9\x05D9\x05EA", L"\x4E3B\x7248\x672C", L"\x4E3B\x8981\x7248\x672C", L"\x30E1\x30B8\x30E3\x30FC \x30D0\x30FC\x30B8\x30E7\x30F3" })) {
        info.majorVersion = static_cast<uint32_t>(parseDigitsOnlyU64(val));
    } else if (matchesAnyKey(key, { L"Minor Version", L"\x0130kincil S\x00FCr\x00FCm", L"Nebenversion", L"Version secondaire", L"Versi\x00F3n secundaria", L"Vers\x00E3o Secund\x00E1ria", L"Versione secondaria", L"Alverzi\x00F3", L"Delversion", L"Delversjon", L"Underordnet version", L"\x0414\x043E\x043F\x043E\x043B\x043D\x0438\x0442\x0435\x043B\x044C\x043D\x0430\x044F \x0432\x0435\x0440\x0441\x0438\x044F", L"\x0414\x043E\x0434\x0430\x0442\x043A\x043E\x0432\x0430 \x0432\x0435\x0440\x0441\x0456\x044F", L"\x0627\x0644\x0625\x0635\x062F\x0627\x0631 \x0627\x0644\x062B\x0627\x0646\x0648\x064A", L"\x05D2\x05D9\x05E8\x05E1\x05D4 \x05DE\x05E9\x05E0\x05D9\x05EA", L"\x05D2\x05E8\x05E1\x05D4 \x05DE\x05E9\x05E0\x05D9\x05EA", L"\x6B21\x7248\x672C", L"\x6B21\x8981\x7248\x672C", L"\x30DE\x30A4\x30CA\x30FC \x30D0\x30FC\x30B8\x30E7\x30F3" })) {
        info.minorVersion = static_cast<uint32_t>(parseDigitsOnlyU64(val));
    } else if (matchesAnyKey(key, { L"Build", L"Yap\x0131", L"Derleme", L"Compilaci\x00F3n", L"Compila\x00E7\x00E3o", L"Compilazione", L"Kompilacja", L"Bygg", L"\x0421\x0431\x043E\x0440\x043A\x0430", L"\x0417\x0431\x0456\x0440\x043A\x0430", L"\x0627\x0644\x0628\x0646\x0627\x0621", L"\x05D2\x05D9\x05E8\x05E1\x05EA Build", L"\x30D3\x30EB\x30C9", L"\x5185\x90E8\x7248\x672C", L"\x7D44\x5EFA", L"\xBE4C\xB4DC" })) {
        info.buildNumber = static_cast<uint32_t>(parseDigitsOnlyU64(val));
    }
    // Note: DISM "ServicePack Build" reports the servicing UBR revision (not OS buildNumber), so never assign it to buildNumber.
}

struct TempInfoLogGuard {
    std::wstring dir;
    TempInfoLogGuard() {
        if (core::isWinPeEnvironment()) {
            std::wstring offBase = core::getOffRamdiskTempDirectory(2ULL * 1024 * 1024);
            if (!offBase.empty()) {
                std::wstring cand = core::ensureTrailingBackslash(offBase) +
                                    L"dism_info_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                                    std::to_wstring(GetTickCount64());
                std::error_code ec;
                if (std::filesystem::create_directories(cand, ec) && !ec) {
                    dir = cand;
                    core::EmergencyRegistry::instance().registerMount(
                        { core::MountRecord::Type::TEMP_DIR, dir, INVALID_HANDLE_VALUE, L"", 0, 0, L"" });
                }
            }
        }
    }
    ~TempInfoLogGuard() {
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
            core::EmergencyRegistry::instance().unregister(dir);
        }
    }
};

std::vector<WimImageInfo> DismManager::getWimInfo(const std::wstring& rawImagePath, std::wstring* outError) {
    std::vector<WimImageInfo> list;
    std::wstring imagePath = core::stripQuotesAndTrim(rawImagePath);

    std::error_code ec;
    if (imagePath.empty() || !std::filesystem::is_regular_file(imagePath, ec) || ec) {
        setDismErr(outError, L"Image file not found: " + imagePath);
        return list;
    }

    TempInfoLogGuard logGuard;
    auto res = runDismCommand(L"/Get-WimInfo /WimFile:\"" + imagePath + L"\"", nullptr, logGuard.dir, logGuard.dir);

    if (res.exitCode != 0) {
        std::wstring msg = formatDismFailureMessage(L"/Get-WimInfo", res);
        setDismErr(outError, msg);
        LOG_ERR(msg);
        return list;
    }

    std::wstringstream ss(res.stdoutStr);
    std::wstring line;

    WimImageInfo cur;
    bool inImage = false;

    auto finishCur = [&]() {
        if (inImage && cur.index > 0) {
            list.push_back(cur);
        }
        cur = WimImageInfo();
        inImage = false;
    };

    while (std::getline(ss, line)) {
        std::wstring key;
        std::wstring val;
        if (!splitColonKeyValue(line, key, val)) continue;

        if (isDismIndexKey(key)) {
            finishCur();
            inImage = true;
            cur.index = static_cast<uint32_t>(parseDigitsOnlyU64(val));
        } else if (inImage) {
            parseWimKeyValue(key, val, cur, true);
        }
    }
    finishCur();

    if (list.empty()) {
        setDismErr(outError, L"No OS images found inside " + imagePath);
    }
    LOG_INFO(L"Found " + std::to_wstring(list.size()) + L" editions in " + imagePath);
    return list;
}

bool DismManager::getEditionDetail(const std::wstring& rawImagePath, uint32_t index, WimImageInfo& outInfo) {
    outInfo = WimImageInfo{};
    std::wstring imagePath = core::stripQuotesAndTrim(rawImagePath);
    if (imagePath.empty() || index == 0) return false;
    TempInfoLogGuard logGuard;
    auto res = runDismCommand(L"/Get-WimInfo /WimFile:\"" + imagePath + L"\" /Index:" + std::to_wstring(index),
                              nullptr, logGuard.dir, logGuard.dir);
    if (res.exitCode != 0) {
        LOG_WARN(L"dism /Get-WimInfo /Index failed: " + core::extractProcessDetail(res));
        return false;
    }

    std::wstringstream ss(res.stdoutStr);
    std::wstring line;
    outInfo.index = index;
    bool inImage = false;

    while (std::getline(ss, line)) {
        std::wstring key;
        std::wstring val;
        if (!splitColonKeyValue(line, key, val)) continue;
        if (isDismIndexKey(key)) {
            inImage = true;
            continue;
        }
        if (!inImage) continue; // Ignore DISM tool banner ("Version : 10.0.22621...") before Index
        parseWimKeyValue(key, val, outInfo, false);
    }

    if (!inImage) return false;
    LOG_INFO(L"Edition " + std::to_wstring(index) + L" resolved to family: " + outInfo.getVersionFamilyName() +
             L" (Architecture: " + outInfo.architecture + L", Build: " + std::to_wstring(outInfo.buildNumber) + L")");
    return true;
}

// Progress extractor: matches decimal percentages with '.' or locale ',' without CRT locale dependency
double DismManager::parseProgressPercent(const std::wstring& line) {
    try {
        static const std::wregex pctRegex(L"([0-9]+(?:[\\.,][0-9]+)?)\\s*\\%");
        std::wsmatch match;
        if (!std::regex_search(line, match, pctRegex)) {
            return -1.0;
        }
        std::wstring num = match[1].str();
        double val = 0.0;
        bool inFrac = false;
        double fracDiv = 10.0;
        for (wchar_t ch : num) {
            if (ch == L'.' || ch == L',') {
                if (inFrac) break;
                inFrac = true;
                continue;
            }
            if (ch < L'0' || ch > L'9') break;
            double digit = static_cast<double>(ch - L'0');
            if (!inFrac) {
                if (val > 1000.0) break;
                val = val * 10.0 + digit;
            } else {
                val += digit / fracDiv;
                fracDiv *= 10.0;
            }
        }
        return (val < 0.0) ? 0.0 : ((val > 100.0) ? 100.0 : val);
    } catch (...) {
        return -1.0;
    }
}

std::wstring DismManager::buildScratchArg(wchar_t targetDriveLetter,
                                          bool isWinPE,
                                          std::wstring& outScratchDir,
                                          const std::vector<wchar_t>& excludedDrives,
                                          const std::vector<uint32_t>& excludedDisks)
{
    outScratchDir.clear();
    if (!isWinPE) {
        return L"";
    }
    const bool hasPreferred = core::isAsciiDriveLetter(targetDriveLetter);
    wchar_t upperDrive = hasPreferred ? static_cast<wchar_t>(towupper(static_cast<wint_t>(targetDriveLetter))) : 0;

    auto isExcludedDrive = [&](wchar_t dl) -> bool {
        if (!core::isAsciiDriveLetter(dl)) return true;
        wchar_t up = static_cast<wchar_t>(towupper(static_cast<wint_t>(dl)));
        for (wchar_t ex : excludedDrives) {
            if (ex != 0 && static_cast<wchar_t>(towupper(static_cast<wint_t>(ex))) == up) return true;
        }
        if (!excludedDisks.empty()) {
            for (uint32_t dn : core::getVolumePhysicalDiskNumbers(up)) {
                if (std::find(excludedDisks.begin(), excludedDisks.end(), dn) != excludedDisks.end()) return true;
            }
        }
        return false;
    };

    auto isWritableScratchRoot = [&](wchar_t candLetter, uint64_t minFreeBytes) -> bool {
        if (!core::isAsciiDriveLetter(candLetter) || isExcludedDrive(candLetter)) return false;
        wchar_t upC = static_cast<wchar_t>(towupper(static_cast<wint_t>(candLetter)));
        std::wstring root = std::wstring(1, upC) + L":\\";
        if (core::isWinPeRamdiskPath(root)) return false;
        UINT dt = GetDriveTypeW(root.c_str());
        if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE) return false;
        if (core::getFreeSpaceBytes(root) < minFreeBytes) return false;
        std::wstring probe = root + L".vhdbootmgr_scratch_probe_" + std::to_wstring(GetCurrentProcessId());
        HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        CloseHandle(h);
        return true;
    };

    constexpr uint64_t kMinScratchFreeBytes = 256ULL * 1024ULL * 1024ULL;
    const std::wstring scratchFolderName = L"$vhdbootmgr_scratch_" + std::to_wstring(GetCurrentProcessId()) + L"$";
    auto vhdInfo = hasPreferred ? core::inspectAttachedVhdVolume(upperDrive) : core::AttachedVhdVolumeInfo{};
    if (!hasPreferred || vhdInfo.isVirtualDisk) {
        // Prefer backing host NTFS / non-VHD volume over allocating DISM scratch inside the virtual disk
        if (vhdInfo.hostDriveLetter != 0 &&
            !core::inspectAttachedVhdVolume(vhdInfo.hostDriveLetter).isVirtualDisk &&
            !core::isDriveHibernatedVolume(std::wstring(1, vhdInfo.hostDriveLetter) + L":\\") &&
            isWritableScratchRoot(vhdInfo.hostDriveLetter, kMinScratchFreeBytes)) {
            outScratchDir = std::wstring(1, vhdInfo.hostDriveLetter) + L":\\" + scratchFolderName;
            return L" /ScratchDir:" + outScratchDir;
        }
        std::wstring exeDir = core::getExecutableDirectory();
        if (exeDir.size() >= 2 && core::isAsciiDriveLetter(exeDir[0]) && exeDir[1] == L':') {
            wchar_t exeDrv = static_cast<wchar_t>(towupper(static_cast<wint_t>(exeDir[0])));
            if (exeDrv != upperDrive &&
                !core::inspectAttachedVhdVolume(exeDrv).isVirtualDisk &&
                !core::isDriveHibernatedVolume(std::wstring(1, exeDrv) + L":\\") &&
                isWritableScratchRoot(exeDrv, kMinScratchFreeBytes)) {
                outScratchDir = std::wstring(1, exeDrv) + L":\\" + scratchFolderName;
                return L" /ScratchDir:" + outScratchDir;
            }
        }
        DWORD drives = GetLogicalDrives();
        for (int pass = 0; pass < 2; ++pass) {
            for (int i = 0; i < 26; ++i) {
                if (!(drives & (1u << i))) continue;
                wchar_t dl = static_cast<wchar_t>(L'A' + i);
                if (upperDrive != 0 && dl == upperDrive) continue;
                std::wstring root = std::wstring(1, dl) + L":\\";
                if (pass == 0 && !core::isVolumeNTFS(root)) continue;
                if (!core::inspectAttachedVhdVolume(dl).isVirtualDisk &&
                    !core::isDriveHibernatedVolume(root) &&
                    isWritableScratchRoot(dl, kMinScratchFreeBytes)) {
                    outScratchDir = root + scratchFolderName;
                    return L" /ScratchDir:" + outScratchDir;
                }
            }
        }
        if (vhdInfo.isDynamicOrDiff) {
            LOG_WARN(L"Blocked placing DISM ScratchDir inside Dynamic/Differencing VHDX (" +
                     std::wstring(1, upperDrive) + L":) with no external host scratch volume available.");
            return L"";
        }
    }

    if (hasPreferred) {
        std::wstring targetRoot = std::wstring(1, upperDrive) + L":\\";
        if (!core::isWinPeRamdiskPath(targetRoot) &&
            !core::isDriveHibernatedVolume(targetRoot) &&
            isWritableScratchRoot(upperDrive, kMinScratchFreeBytes)) {
            outScratchDir = targetRoot + scratchFolderName;
            return L" /ScratchDir:" + outScratchDir;
        }
    }
    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        wchar_t dl = static_cast<wchar_t>(L'A' + i);
        if (upperDrive != 0 && dl == upperDrive) continue;
        std::wstring root = std::wstring(1, dl) + L":\\";
        if (!core::inspectAttachedVhdVolume(dl).isVirtualDisk &&
            !core::isDriveHibernatedVolume(root) &&
            isWritableScratchRoot(dl, kMinScratchFreeBytes)) {
            outScratchDir = root + scratchFolderName;
            return L" /ScratchDir:" + outScratchDir;
        }
    }
    LOG_WARN(L"Blocked DISM ScratchDir: no non-RAMDisk volume has 256 MiB writable free space.");
    return L"";
}

struct ScratchDirGuard {
    std::wstring path;
    std::wstring scratchArg;

    explicit ScratchDirGuard(wchar_t targetDriveLetter,
                             bool isWinPE,
                             const std::vector<wchar_t>& excludedDrives = {},
                             const std::vector<uint32_t>& excludedDisks = {}) {
        std::wstring candidateArg = DismManager::buildScratchArg(targetDriveLetter, isWinPE, path, excludedDrives, excludedDisks);
        if (path.empty()) return;

        std::error_code ec;
        std::filesystem::create_directories(path, ec);
        bool writable = (!ec && std::filesystem::is_directory(path, ec));
        if (writable) {
            std::wstring probe = path + L"\\.probe_" + std::to_wstring(GetCurrentProcessId());
            HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                writable = false;
            } else {
                CloseHandle(h);
            }
        }
        if (writable) {
            scratchArg = std::move(candidateArg);
            core::MountRecord rec;
            rec.type = core::MountRecord::Type::TEMP_DIR;
            rec.name = path;
            core::EmergencyRegistry::instance().registerMount(rec);
            LOG_INFO(L"Created DISM scratch folder off X:\\ RAMDisk: " + path);
        } else {
            LOG_WARN(L"Could not create writable DISM scratch folder at " + path + L".");
            std::filesystem::remove(path, ec);
            path.clear();
        }
    }

    ~ScratchDirGuard() {
        if (!path.empty()) {
            try {
                std::lock_guard<std::mutex> tlk(core::EmergencyRegistry::instance().teardownMutex());
                std::error_code ec;
                std::filesystem::remove_all(path, ec);
                core::EmergencyRegistry::instance().unregister(path);
            } catch (...) {}
        }
    }

    const std::wstring& arg() const noexcept { return scratchArg; }

    ScratchDirGuard(const ScratchDirGuard&) = delete;
    ScratchDirGuard& operator=(const ScratchDirGuard&) = delete;
};

bool DismManager::applyImage(const std::wstring& rawImagePath,
                             uint32_t imageIndex,
                             wchar_t targetDriveLetter,
                             ProgressCallback onProgress,
                             std::wstring* outError)
{
    std::wstring imagePath = core::stripQuotesAndTrim(rawImagePath);
    std::error_code ec;
    if (imagePath.empty() || !std::filesystem::is_regular_file(imagePath, ec) || ec) {
        setDismErr(outError, L"Source WIM/ESD/SWM image file not found: " + imagePath);
        LOG_ERR(L"applyImage aborted: missing source file: " + imagePath);
        return false;
    }
    if (imageIndex == 0) {
        setDismErr(outError, L"Invalid Windows image index (must be >= 1).");
        return false;
    }
    if (!core::isAsciiDriveLetter(targetDriveLetter)) {
        setDismErr(outError, L"Invalid target volume drive letter.");
        return false;
    }

    wchar_t upperDrive = static_cast<wchar_t>(towupper(targetDriveLetter));
    std::wstring targetDir = std::wstring(1, upperDrive) + L":\\";
    if (core::isWinPeRamdiskPath(targetDir)) {
        setDismErr(outError, L"Cannot apply a Windows image onto the volatile WinPE RAMDisk (X:).");
        LOG_ERR(L"applyImage blocked on WinPE RAMDisk target: " + targetDir);
        return false;
    }
    if (!std::filesystem::exists(targetDir, ec) || ec) {
        setDismErr(outError, L"Target volume " + targetDir + L" is not accessible.");
        LOG_ERR(L"applyImage aborted: inaccessible target volume " + targetDir);
        return false;
    }

    LOG_INFO(L"Applying Image [" + std::to_wstring(imageIndex) + L"] from " + imagePath +
             L" to " + targetDir);

    std::wstring swmArg = buildSwmArg(imagePath);
    if (!swmArg.empty()) {
        LOG_INFO(L"Detected split WIM (.swm), appending " + swmArg);
    }

    const bool inWinPE = core::isWinPeEnvironment();
    ScratchDirGuard scratchGuard(upperDrive, inWinPE);
    if (inWinPE && scratchGuard.arg().empty()) {
        setDismErr(outError, L"Could not create an external DISM scratch directory off WinPE X: RAMDisk (>= 256 MiB free required, and Dynamic/Differencing VHDXs require external scratch).");
        LOG_ERR(L"applyImage aborted: failed creating safe off-RAMDisk scratch directory for " + targetDir);
        return false;
    }

    // CRITICAL WIN32 FIX: Pass targetDir without quotes (e.g. /ApplyDir:X:\)
    // Quoting as "X:\" causes \" to escape the closing quote in standard CRT/Win32
    // argument parsing, resulting in ERROR_INVALID_NAME (123).
    std::wstring args = L"/Apply-Image /ImageFile:\"" + imagePath +
                        L"\"" + swmArg +
                        L" /Index:" + std::to_wstring(imageIndex) +
                        L" /ApplyDir:" + targetDir +
                        scratchGuard.arg();

    auto res = runDismCommand(args, makeDismProgressCallback(onProgress),
                              scratchGuard.path, scratchGuard.path);
    if (res.exitCode != 0) {
        std::wstring msg = formatDismFailureMessage(L"/Apply-Image", res);
        setDismErr(outError, msg);
        LOG_ERR(msg);
        return false;
    }

    if (onProgress) {
        onProgress(1.0, L"Image applied successfully.");
    }
    LOG_INFO(L"dism /Apply-Image completed successfully.");
    return true;
}

static std::wstring normalizeAndQuoteDismPathArg(const std::wstring& rawPath, std::wstring& outCleanPath) {
    std::wstring clean = core::normalizeDriveRootInput(
        core::stripTrailingSlashes(core::stripQuotesAndTrim(rawPath)));
    bool isBareWin32Drive = (clean.size() == 6 &&
                             (clean.rfind(L"\\\\?\\", 0) == 0 || clean.rfind(L"\\\\.\\", 0) == 0) &&
                             core::isAsciiDriveLetter(clean[4]) && clean[5] == L':');
    bool isBareVolGuid = (core::startsWithIgnoreCase(clean, L"\\\\?\\Volume{") &&
                          !clean.empty() && clean.back() == L'}' &&
                          clean.find(L'\\', 10) == std::wstring::npos);
    if (isBareWin32Drive || isBareVolGuid) {
        clean += L'\\';
    }
    outCleanPath = clean;
    bool isDriveRoot = (clean.size() == 3 && core::isAsciiDriveLetter(clean[0]) && clean[1] == L':' && clean[2] == L'\\') ||
                       (clean.size() == 7 &&
                        (clean.rfind(L"\\\\?\\", 0) == 0 || clean.rfind(L"\\\\.\\", 0) == 0) &&
                        core::isAsciiDriveLetter(clean[4]) && clean[5] == L':' && clean[6] == L'\\') ||
                       (!clean.empty() && clean.back() == L'\\' &&
                        core::startsWithIgnoreCase(clean, L"\\\\?\\Volume{") &&
                        clean.size() >= 13 && clean[clean.size() - 2] == L'}' &&
                        clean.find(L'\\', 10) == clean.size() - 1);
    return isDriveRoot ? clean : (L"\"" + clean + L"\"");
}

bool DismManager::addDrivers(wchar_t targetDriveLetter,
                             const std::wstring& driverFolder,
                             bool recurse,
                             ProgressCallback onProgress,
                             std::wstring* outError)
{
    if (!core::isAsciiDriveLetter(targetDriveLetter)) {
        setDismErr(outError, L"Invalid target volume drive letter.");
        return false;
    }
    std::wstring cleanDriverFolder;
    std::wstring driverArg = normalizeAndQuoteDismPathArg(driverFolder, cleanDriverFolder);
    std::error_code ec;
    bool isDir = !cleanDriverFolder.empty() && std::filesystem::is_directory(cleanDriverFolder, ec) && !ec;
    std::error_code ecFile;
    bool isInfFile = !cleanDriverFolder.empty() &&
                     std::filesystem::is_regular_file(cleanDriverFolder, ecFile) && !ecFile &&
                     core::hasExtensionIgnoreCase(cleanDriverFolder, L".inf");
    if (!isDir && !isInfFile) {
        setDismErr(outError, L"Driver folder or .inf file not found: " + cleanDriverFolder);
        LOG_ERR(L"addDrivers aborted: driver folder/.inf does not exist: " + cleanDriverFolder);
        return false;
    }

    std::wstring targetDir = std::wstring(1, static_cast<wchar_t>(towupper(targetDriveLetter))) + L":\\";
    if (core::isWinPeRamdiskPath(targetDir)) {
        setDismErr(outError, L"Cannot inject offline drivers into the live WinPE RAMDisk (X:).");
        return false;
    }
    if (!std::filesystem::exists(targetDir, ec) || ec) {
        setDismErr(outError, L"Target offline Windows drive " + targetDir + L" is not accessible.");
        return false;
    }

    LOG_INFO(L"Injecting drivers from " + cleanDriverFolder + L" into " + targetDir);

    const bool inWinPE = core::isWinPeEnvironment();
    ScratchDirGuard scratchGuard(targetDriveLetter, inWinPE);
    if (inWinPE && scratchGuard.arg().empty()) {
        setDismErr(outError, L"Could not create an external DISM scratch directory (refusing to use WinPE X: RAMDisk or allocate inside a Dynamic VHDX).");
        LOG_ERR(L"addDrivers aborted: no safe non-RAMDisk / non-Dynamic-VHDX scratch directory.");
        return false;
    }

    std::wstring args = L"/Image:" + targetDir +
                        L" /Add-Driver /Driver:" + driverArg +
                        scratchGuard.arg();
    // DISM /Add-Driver rejects /Recurse when targeting an individual .inf file
    if (recurse && isDir) {
        args += L" /Recurse";
    }

    auto res = runDismCommand(args, makeDismProgressCallback(onProgress),
                              scratchGuard.path, scratchGuard.path);
    if (res.exitCode != 0) {
        std::wstring msg = formatDismFailureMessage(L"/Add-Driver", res);
        setDismErr(outError, msg);
        LOG_WARN(msg);
        return false;
    }

    if (onProgress) onProgress(1.0, L"Drivers injected successfully.");
    LOG_INFO(L"Driver injection completed successfully.");
    return true;
}

static bool exportDriversImpl(const std::wstring& targetScopeArg,
                              const std::wstring& opLabel,
                              wchar_t scratchHintDrive,
                              bool useWinPeScratch,
                              const std::wstring& destinationFolder,
                              ProgressCallback onProgress,
                              std::wstring* outError,
                              const std::vector<wchar_t>& excludedScratchDrives = {},
                              const std::vector<uint32_t>& excludedScratchDisks = {})
{
    std::wstring cleanDest;
    std::wstring destArg = normalizeAndQuoteDismPathArg(destinationFolder, cleanDest);
    if (cleanDest.empty()) {
        setDismErr(outError, L"Destination folder path cannot be empty.");
        return false;
    }

    LOG_INFO(L"Exporting drivers (" + opLabel + L") to " + cleanDest);

    std::error_code ec;
    std::filesystem::create_directories(cleanDest, ec);
    if (ec || !std::filesystem::is_directory(cleanDest, ec)) {
        setDismErr(outError, L"Failed to create driver export folder: " + cleanDest);
        return false;
    }

    ScratchDirGuard scratchGuard(scratchHintDrive, useWinPeScratch, excludedScratchDrives, excludedScratchDisks);
    if (useWinPeScratch && scratchGuard.arg().empty()) {
        setDismErr(outError, L"Could not create an external DISM scratch directory off WinPE X: RAMDisk (>= 256 MiB free required).");
        LOG_ERR(opLabel + L" aborted: no safe off-RAMDisk scratch directory.");
        return false;
    }
    std::wstring args = targetScopeArg + L" /Export-Driver /Destination:" + destArg + scratchGuard.arg();

    auto res = runDismCommand(args, makeDismProgressCallback(onProgress),
                              scratchGuard.path, scratchGuard.path);
    if (res.exitCode != 0) {
        std::wstring msg = formatDismFailureMessage(opLabel.c_str(), res);
        setDismErr(outError, msg);
        LOG_ERR(msg);
        return false;
    }

    if (onProgress) onProgress(1.0, L"Drivers exported successfully.");
    LOG_INFO(L"Driver export completed successfully.");
    return true;
}

bool DismManager::exportHostDrivers(const std::wstring& destinationFolder,
                                    ProgressCallback onProgress,
                                    std::wstring* outError)
{
    if (core::isWinPeEnvironment()) {
        setDismErr(outError, L"Host driver export (/Online /Export-Driver) is not supported while running in Windows PE.");
        LOG_WARN(L"exportHostDrivers blocked in WinPE.");
        return false;
    }
    return exportDriversImpl(L"/Online", L"/Online /Export-Driver", 0, false,
                             destinationFolder, std::move(onProgress), outError);
}

bool DismManager::exportOfflineDrivers(wchar_t sourceDriveLetter,
                                       const std::wstring& destinationFolder,
                                       ProgressCallback onProgress,
                                       std::wstring* outError)
{
    if (!core::isAsciiDriveLetter(sourceDriveLetter)) {
        setDismErr(outError, L"Invalid offline Windows drive letter.");
        return false;
    }
    wchar_t upSrc = static_cast<wchar_t>(towupper(static_cast<wint_t>(sourceDriveLetter)));
    std::wstring srcRoot = std::wstring(1, upSrc) + L":\\";
    if (core::isWinPeRamdiskPath(srcRoot)) {
        setDismErr(outError, L"Cannot harvest drivers offline from the WinPE RAMDisk (" + srcRoot + L").");
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(srcRoot + L"Windows\\System32\\ntoskrnl.exe", ec) || ec) {
        setDismErr(outError, L"Target volume " + srcRoot + L" does not contain a valid offline Windows installation.");
        return false;
    }

    std::wstring targetArg = L"/Image:" + srcRoot;
    if (core::isDriveHibernatedVolume(srcRoot)) {
        setDismErr(outError, L"Blocked offline driver export from hibernated / Fast-Startup volume " + srcRoot +
                             L" (DISM /Image can trigger NTFS/hive recovery writes on a suspended Windows volume).");
        LOG_WARN(L"exportOfflineDrivers blocked on hibernated source volume: " + srcRoot);
        return false;
    }
    // Never stage /ScratchDir or dism.log onto the untouched offline harvest source volume
    wchar_t scratchHint = 0;
    if (destinationFolder.size() >= 2 && core::isAsciiDriveLetter(destinationFolder[0]) && destinationFolder[1] == L':') {
        wchar_t dstDrv = static_cast<wchar_t>(towupper(static_cast<wint_t>(destinationFolder[0])));
        if (dstDrv != upSrc) scratchHint = dstDrv;
    }
    return exportDriversImpl(targetArg, L"/Image /Export-Driver", scratchHint, core::isWinPeEnvironment(),
                             destinationFolder, std::move(onProgress), outError,
                             { upSrc }, core::getVolumePhysicalDiskNumbers(upSrc));
}

std::wstring DismManager::selectDriverHarvestStagingDir(
    wchar_t preferredDrive,
    const std::vector<uint32_t>& excludedDiskNumbers,
    const std::vector<wchar_t>& excludedDriveLetters)
{
    std::wstring sub = L"$vhdbootmgr_drv_stage_" + std::to_wstring(GetCurrentProcessId()) + L"$";
    std::wstring safe = core::selectSafeStagingDirectory(
        sub, 256ULL * 1024 * 1024, preferredDrive, excludedDiskNumbers, excludedDriveLetters, false);
    if (!safe.empty()) return safe;
    if (!core::isWinPeEnvironment()) {
        std::wstring tempDir = core::getTempDirectory();
        if (tempDir.size() >= 2 && core::isAsciiDriveLetter(tempDir[0]) && tempDir[1] == L':') {
            wchar_t upTemp = static_cast<wchar_t>(towupper(static_cast<wint_t>(tempDir[0])));
            bool excludedTemp = false;
            for (wchar_t ex : excludedDriveLetters) {
                if (ex != 0 && static_cast<wchar_t>(towupper(static_cast<wint_t>(ex))) == upTemp) excludedTemp = true;
            }
            for (uint32_t dn : core::getVolumePhysicalDiskNumbers(upTemp)) {
                if (std::find(excludedDiskNumbers.begin(), excludedDiskNumbers.end(), dn) != excludedDiskNumbers.end()) {
                    excludedTemp = true;
                }
            }
            std::wstring tempRoot = std::wstring(1, upTemp) + L":\\";
            if (core::inspectAttachedVhdVolume(upTemp).isVirtualDisk || core::isDriveHibernatedVolume(tempRoot)) {
                excludedTemp = true;
            }
            std::wstring cand = core::ensureTrailingBackslash(tempDir) + L"vhdbootmgr_harvested_drivers_" +
                                std::to_wstring(GetCurrentProcessId());
            if (!excludedTemp && core::isDirectoryWritableAndHasSpace(cand, 256ULL * 1024 * 1024)) {
                return cand;
            }
        }
    }
    return L"";
}

std::vector<std::wstring> DismManager::discoverMountedInstallImages() {
    std::vector<std::wstring> found;
    core::ErrorModeGuard errGuard;
    auto addUnique = [&](const std::wstring& p) {
        std::wstring low = core::toLower(p);
        for (const auto& cur : found) {
            if (core::toLower(cur) == low) return;
        }
        found.push_back(p);
    };
    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        wchar_t dl = static_cast<wchar_t>(L'A' + i);
        wchar_t root[4] = { dl, L':', L'\\', 0 };
        if (core::isWinPeRamdiskPath(root)) continue;
        UINT dt = GetDriveTypeW(root);
        if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE && dt != DRIVE_CDROM) continue;
        for (const auto& img : DismManager::instance().findInstallImages(root)) {
            addUnique(img);
        }
    }
    return found;
}

} // namespace dism
