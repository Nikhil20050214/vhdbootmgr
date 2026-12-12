#pragma once

#include <string>
#include <vector>
#include <functional>
#include <cstdint>
#include <windows.h>
#include "core/guards.hpp"

namespace dism {

/// Windows release family inferred from WIM/ESD metadata or image name.
enum class WindowsVersionFamily {
    UNKNOWN,
    WINDOWS_7,       // Windows 7 / Server 2008 R2 (NT 6.1)
    WINDOWS_8,       // Windows 8 / 8.1 / Server 2012 / 2012 R2 (NT 6.2 / 6.3)
    WINDOWS_10,      // Windows 10 / Server 2016, 2019, 2022 (NT 10.0 < 22000)
    WINDOWS_11,      // Windows 11 / Server 2025 (NT 10.0 >= 22000)
    WINDOWS_FUTURE   // Future Windows releases (NT >= 11.0)
};

/// Metadata describing a single edition index inside a WIM/ESD/SWM image.
struct WimImageInfo {
    uint32_t index = 0;
    std::wstring name;
    std::wstring description;
    uint64_t sizeBytes = 0;
    std::wstring architecture; // e.g. x64, ARM64, x86
    std::wstring versionStr;   // e.g. "10.0.26300" or "6.1.7601"
    uint32_t majorVersion = 0;
    uint32_t minorVersion = 0;
    uint32_t buildNumber = 0;

    std::wstring getFormattedSize() const;
    WindowsVersionFamily getVersionFamily() const;
    std::wstring getVersionFamilyName() const;
};

using ProgressCallback = std::function<void(double percent, const std::wstring& statusMsg)>;

/// Wraps DISM and VirtDisk ISO mounting for WIM/ESD/SWM deployment and driver servicing.
class DismManager {
public:
    static DismManager& instance();

    // Mount an ISO file to a temporary free drive letter
    wchar_t mountIso(const std::wstring& isoPath, core::IsoMountGuard& outGuard, std::wstring* outError = nullptr);

    // Locate install image (install.wim, install.esd, or install.swm)
    // Searches root of path, sources\, and dual-arch subdirs (x64\sources\, x86\sources\, etc.)
    std::wstring findInstallImage(const std::wstring& searchRoot);
    std::vector<std::wstring> findInstallImages(const std::wstring& searchRoot);

    // Get list of Windows editions inside WIM/ESD/SWM
    std::vector<WimImageInfo> getWimInfo(const std::wstring& imagePath, std::wstring* outError = nullptr);

    // Query detailed metadata for a specific edition index
    bool getEditionDetail(const std::wstring& imagePath, uint32_t index, WimImageInfo& outInfo);

    // Apply image to a mounted VHD drive with live percentage progress callback
    bool applyImage(const std::wstring& imagePath,
                    uint32_t imageIndex,
                    wchar_t targetDriveLetter,
                    ProgressCallback onProgress = nullptr,
                    std::wstring* outError = nullptr);

    // Add offline drivers from a folder to an unbooted Windows installation
    bool addDrivers(wchar_t targetDriveLetter,
                    const std::wstring& driverFolder,
                    bool recurse = true,
                    ProgressCallback onProgress = nullptr,
                    std::wstring* outError = nullptr);

    // Export/Harvest drivers from current running host system (blocked in WinPE)
    bool exportHostDrivers(const std::wstring& destinationFolder,
                           ProgressCallback onProgress = nullptr,
                           std::wstring* outError = nullptr);

    // Export/Harvest drivers from an offline Windows installation partition (works in WinPE)
    bool exportOfflineDrivers(wchar_t sourceDriveLetter,
                              const std::wstring& destinationFolder,
                              ProgressCallback onProgress = nullptr,
                              std::wstring* outError = nullptr);

    // Choose a temporary driver-staging directory off the WinPE X:\ RAMDisk whenever possible
    static std::wstring selectDriverHarvestStagingDir(
        wchar_t preferredDrive = 0,
        const std::vector<uint32_t>& excludedDiskNumbers = {},
        const std::vector<wchar_t>& excludedDriveLetters = {});
    // Discover mounted \sources\install.{wim,esd,swm} paths on fixed/removable/CD drives (excluding X:\ RAMDisk)
    static std::vector<std::wstring> discoverMountedInstallImages();

    // Pure progress parsing and SWM / ScratchDir argument helpers
    static double parseProgressPercent(const std::wstring& line);
    static std::wstring buildSwmArg(const std::wstring& imagePath);
    static std::wstring buildScratchArg(wchar_t targetDriveLetter,
                                        bool isWinPE,
                                        std::wstring& outScratchDir,
                                        const std::vector<wchar_t>& excludedDrives = {},
                                        const std::vector<uint32_t>& excludedDisks = {});

private:
    DismManager() = default;
};

} // namespace dism
