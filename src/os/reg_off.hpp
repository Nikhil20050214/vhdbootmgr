#pragma once

#include <string>
#include <cstdint>
#include <windows.h>
#include "core/guards.hpp"

namespace regoff {

/// Inspected offline Windows configuration read from SYSTEM and SOFTWARE hives.
struct OfflineSettingsStatus {
    bool hiveLoaded = false;
    bool portableOsEnabled = false;
    bool bootDriverFlagsSet = false;
    bool fastStartupDisabled = false;
    std::wstring computerName;
    std::wstring osArchitecture;
    uint32_t osMajorVersion = 0;
    uint32_t osMinorVersion = 0;
    uint32_t osBuildNumber = 0;
    bool labConfigPresent = false;
    std::wstring productName;
    std::wstring displayVersion;
    std::wstring activeControlSet = L"ControlSet001";
};

/// Offline Windows OS generation used for version-gated registry and OOBE tweaks.
enum class TargetOsGeneration {
    UNKNOWN,
    WINDOWS_7,            // NT 6.1 (or older)
    WINDOWS_8,            // NT 6.2 / 6.3
    WINDOWS_10,           // NT 10.0, Build < 22000
    WINDOWS_11_21H2_23H2, // NT 10.0, Build 22000..26099
    WINDOWS_11_24H2_PLUS  // NT 10.0, Build >= 26100 or Major >= 11
};

/// Outcome report for version-gated hardware and OOBE registry bypasses.
struct BypassApplyReport {
    TargetOsGeneration targetOs = TargetOsGeneration::UNKNOWN;
    uint32_t major = 0;
    uint32_t minor = 0;
    uint32_t build = 0;
    bool blocked = false;
    bool bypassNroApplied = false;
    std::wstring summaryNote;
};

/// Tracks an offline SYSTEM/SOFTWARE/unattend.xml backup snapshot for session rollback.
struct SessionHiveSnapshot {
    bool active = false;
    std::wstring backupDir;
    bool unattendExisted = false;
};

/// Classify an offline Windows installation from its major/minor/build version tuple.
TargetOsGeneration classifyTargetOs(uint32_t major, uint32_t minor, uint32_t build);

/// Normalize user-entered subkey paths (strips leading \, HKLM\, redundant SYSTEM\ or SOFTWARE\,
/// and translates CurrentControlSet to the actual active offline ControlSet).
std::wstring normalizeOfflineSubkey(const std::wstring& subkey,
                                    bool useSoftwareHive,
                                    const std::wstring& activeControlSet = L"ControlSet001");

/// Return true if target Windows volume contains an active Hibernation or Fast Startup state (hiberfil.sys).
bool isVolumeHibernatedOrSuspended(wchar_t driveLetter, std::wstring* outReason = nullptr);

/// NetBIOS ComputerName sanitizer (1..15 uppercase alphanumeric/hyphen chars, fallback "WIN-VHD").
std::wstring sanitizeComputerName(const std::wstring& rawName);

/// Thread-safe offline Windows registry inspector and patcher using RAII hive guards.
class OfflineRegistryPatcher {
public:
    static OfflineRegistryPatcher& instance();

    /// Inspect status of an offline Windows system on target drive letter (e.g. L'V').
    OfflineSettingsStatus inspectSystem(wchar_t vhdDriveLetter);

    /// Apply BootDriverFlags=0x14 across HardwareConfig for dual USB/NVMe boot.
    bool enableSmartDualModeUsbBoot(wchar_t vhdDriveLetter);
    /// Toggle PortableOperatingSystem across all offline ControlSets.
    bool setPortableOperatingSystem(wchar_t vhdDriveLetter, bool enable);
    /// Configure Windows 7 USB/VHD boot drivers and PnP timeout across ControlSets.
    bool enableWindows7UsbVhdBoot(wchar_t vhdDriveLetter);
    /// Inject version-gated Windows 11 hardware, BitLocker, and OOBE bypasses.
    bool injectWindows11HardwareBypasses(wchar_t vhdDriveLetter,
                                         BypassApplyReport* outReport = nullptr,
                                         bool includeOobeBypassFlags = true);
    /// Enable offline local account setup during OOBE on Windows 10/11 targets.
    bool allowOfflineLocalAccountOobe(wchar_t targetDriveLetter, BypassApplyReport* outReport = nullptr);
    /// Disable Fast Startup (HiberbootEnabled) and Hibernation across all ControlSets.
    bool disableFastStartup(wchar_t vhdDriveLetter);
    /// Set sanitized offline ComputerName and TCP/IP hostnames across all ControlSets.
    bool setComputerName(wchar_t vhdDriveLetter, const std::wstring& newName);

    /// Write an arbitrary REG_DWORD value into the offline SYSTEM or SOFTWARE hive.
    bool setDwordValue(wchar_t vhdDriveLetter,
                       bool useSoftwareHive,
                       const std::wstring& subkey,
                       const std::wstring& valueName,
                       uint32_t dwordValue);

    /// Write an arbitrary REG_SZ value into the offline SYSTEM or SOFTWARE hive.
    bool setStringValue(wchar_t vhdDriveLetter,
                        bool useSoftwareHive,
                        const std::wstring& subkey,
                        const std::wstring& valueName,
                        const std::wstring& stringValue);

    /// Copy offline SYSTEM, SOFTWARE, and Panther\unattend.xml into a timestamped backup folder.
    bool createSessionSnapshot(wchar_t targetDriveLetter,
                               const std::wstring& backupsRootDir,
                               SessionHiveSnapshot& outSnapshot,
                               std::wstring* outError = nullptr);

    /// Restore offline hives and unattend.xml from a previously created session snapshot.
    bool restoreSessionSnapshot(wchar_t targetDriveLetter,
                                const SessionHiveSnapshot& snapshot,
                                std::wstring* outError = nullptr);

private:
    OfflineRegistryPatcher() = default;

    // Helper to load system hive with RAII guard
    bool loadSystemHive(wchar_t driveLetter, core::OfflineHiveGuard& outGuard);
    bool loadSoftwareHive(wchar_t driveLetter, core::OfflineHiveGuard& outGuard);
};

} // namespace regoff
