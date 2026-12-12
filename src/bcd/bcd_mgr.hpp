#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <windows.h>
#include "core/guards.hpp"
#include "core/proc.hpp"

namespace bcd {

/// Target BCD store backend selected by BcdManager.
enum class StoreType {
    ACTIVE_SYSTEM,
    EXTERNAL_EFI,
    CUSTOM_FILE
};

/// Windows Boot Manager menu experience for an OS loader entry.
enum class BootMenuPolicy {
    UNKNOWN,
    LEGACY,
    STANDARD
};

/// Parsed OS loader entry from `bcdedit /enum`.
struct BcdEntry {
    std::wstring identifier;         // e.g. {default}, {current}, or {GUID}
    std::wstring description;        // e.g. "Windows 11 Pro VHDX"
    std::wstring rawDevice;          // e.g. vhd=[\vhd\win11.vhdx]\vhd\win11.vhdx or partition=C:
    std::wstring rawOsDevice;
    std::wstring cleanDisplayDevice; // e.g. "[LOCATE] \vhd\win11.vhdx" or "Partition C:"
    std::wstring path;               // e.g. \Windows\system32\winload.efi
    std::wstring systemRoot;         // e.g. \Windows
    bool isVhd = false;
    bool isLocate = false;
    bool isRamdisk = false;
    std::wstring vhdRelativePath;    // e.g. \vhd\win11.vhdx
    bool detectHal = false;
    BootMenuPolicy menuPolicy = BootMenuPolicy::UNKNOWN;
    bool isDefault = false;
    bool isCurrent = false;
    int displayOrderIndex = -1;      // 0-based position in {bootmgr} displayorder, or -1 if unlisted
};

/// Parsed `{bootmgr}` global Boot Manager header settings.
struct BcdBootMgr {
    uint32_t timeout = 30;
    std::wstring defaultGuid;
    std::vector<std::wstring> displayOrder;
};

/// Metadata describing a saved BCD backup file.
struct BcdBackupInfo {
    std::wstring filePath;
    std::wstring fileName;
    std::wstring timestampStr;
};

/// Parameters for configuring an OS loader entry pointing to a VHD/VHDX image.
struct VhdOsLoaderConfig {
    std::wstring guid;
    std::wstring deviceTarget;
    std::wstring loaderPath = L"\\Windows\\System32\\winload.efi";
    std::wstring description;          // Non-empty applies /set <guid> description
    bool applyWin8PlusSettings = true; // allowedinmemorysettings, isolatedcontext, bootmenupolicy legacy
    bool rollbackDeleteOnFailure = true;
    bool fallbackLocaleOnMissingInherit = false;
    bool requireDisplayOrderSuccess = false;
};

/// Serializable store selection snapshot for temporarily switching and restoring active BCD targets.
struct StoreSelectionSnapshot {
    StoreType type = StoreType::ACTIVE_SYSTEM;
    std::wstring customPath;
    std::wstring espVolumePath;
    int espDisk = -1;
    int espPart = -1;
    bool isMbrBootStore = false;
};

/// Singleton manager for inspecting, backing up, restoring, and safely mutating BCD stores.
class BcdManager {
public:
    static BcdManager& instance();

    // Store management
    StoreType getStoreType() const { return currentStoreType_; }
    bool isExternalMbrStore() const noexcept { return currentStoreType_ == StoreType::EXTERNAL_EFI && currentExternalIsMbr_; }
    std::wstring getStoreDescription() const;
    std::wstring getStoreArgument() const;
    StoreSelectionSnapshot getStoreSelection() const;
    /// Restore a previously captured store selection (remounting External EFI/MBR if needed).
    bool restoreStoreSelection(const StoreSelectionSnapshot& snapshot);

    bool selectActiveSystemStore();
    /// Select an External UEFI ESP or Legacy BIOS MBR boot partition's BCD store; rejects kernel-locked active stores.
    bool selectExternalBootStore(const std::wstring& bootVolumePath,
                                 int diskNumber = -1,
                                 int partitionNumber = -1,
                                 bool isMbrBios = false);
    /// Select an External Legacy BIOS MBR boot partition's \Boot\BCD store.
    bool selectExternalMbrStore(const std::wstring& bootVolumePath,
                                int diskNumber = -1,
                                int partitionNumber = -1);
    /// Initialize a clean 0-entry Windows Boot Manager on an empty External UEFI ESP or MBR BIOS boot partition.
    bool initializeEmptyExternalBootStore(const std::wstring& bootVolumePath,
                                          int diskNumber,
                                          int partitionNumber,
                                          bool isMbrBios,
                                          std::wstring* outError = nullptr,
                                          const std::wstring& fallbackMediaPath = L"");
    bool selectCustomFileStore(const std::wstring& bcdFilePath);
    /// Flush and unmount any transiently mounted External EFI letter, resetting selection to ACTIVE_SYSTEM.
    void closeCurrentStore();
    /// Close active External EFI store handle if its underlying disk is about to be wiped/repartitioned.
    void notifyEspDiskModified(uint32_t diskNumber);

    // Parsing
    /// Enumerate and parse `{bootmgr}` and OS loader entries (localized `/enum /v` with safe fallbacks).
    bool loadAndParse(BcdBootMgr& outMgr, std::vector<BcdEntry>& outEntries);

    // BCD Mutation Operations (all automatically create backups first)
    bool addVhdxBootEntry(const std::wstring& description,
                          const std::wstring& vhdRelativePath,
                          bool useLocate,
                          wchar_t fixedDriveLetter,
                          std::wstring& outNewGuid,
                          bool isWindows7 = false);

    bool updateEntryDescription(const std::wstring& guid, const std::wstring& newDescription);
    bool updateEntryDevice(const std::wstring& guid, const std::wstring& vhdRelativePath, bool useLocate, wchar_t driveLetter);
    bool toggleDetectHal(const std::wstring& guid, bool enable);
    bool toggleBootMenuPolicy(const std::wstring& guid, BootMenuPolicy policy);

    /// Delete an OS loader entry after verifying it is not a protected boot container or active OS entry.
    bool deleteEntry(const std::wstring& guid);
    bool copyEntry(const std::wstring& sourceGuid, const std::wstring& newDescription, std::wstring& outNewGuid);

    // Boot menu & Order
    bool setDisplayOrder(const std::vector<std::wstring>& orderedGuids);
    bool setDefaultEntry(const std::wstring& guid);
    bool setTimeout(uint32_t seconds);
    bool setFastPreBootMenu(); // Sets bootmenupolicy legacy on {default}

    // One-shot boot & Reboot
    bool setOneShotBoot(const std::wstring& guid);
    /// Close temporary ESP mounts and reboot via wpeutil (WinPE), InitiateSystemShutdownExW, ExitWindowsEx, or shutdown.exe.
    bool triggerReboot();

    // Backup & Restore
    static constexpr size_t kDefaultMaxAutoBackups = 25;
    bool createBackup(std::wstring& outBackupPath);
    /// Export ACTIVE_SYSTEM atomically via temp file or copy External/Custom store directly (blocking self-overwrite).
    bool createBackupToFile(const std::wstring& destPath, std::wstring* outError = nullptr);
    /// Validate external/real BCD hives, save a pre-restore safety backup, restore, then prune rolling backups.
    bool restoreBackup(const std::wstring& backupPath);
    std::vector<BcdBackupInfo> listBackups();
    static size_t pruneBackupsInDir(const std::wstring& dir, size_t maxKeep = kDefaultMaxAutoBackups);

    // Pre-mutation backup & store error / reboot state inspection
    bool didLastAutoBackupFail() const noexcept { return lastAutoBackupFailed_; }
    const std::wstring& getLastBackupError() const noexcept { return lastBackupError_; }
    const std::wstring& getLastStoreError() const noexcept { return lastStoreError_; }
    bool wasLastStoreActiveLocked() const noexcept { return lastStoreWasActiveLocked_; }
    bool wasLastStoreMissingBcd() const noexcept { return lastStoreMissingBcd_; }
    void setAllowMutationWithoutBackup(bool allow) noexcept { allowMutationWithoutBackup_ = allow; }
    bool isRebootPending() const noexcept { return rebootPending_; }

    /// Shared VHD/VHDX OS loader entry property configuration helper (with rollback on failure).
    static bool configureVhdOsLoaderEntry(const std::wstring& bcdStorePrefix, const VhdOsLoaderConfig& cfg);

    // Pure validation, parsing & normalization helpers
    static bool isValidIdentifier(const std::wstring& id);
    static bool isRegfHiveFile(const std::wstring& filePath);
    /// Returns true for `{current}`, active OS GUID, `{bootmgr}`, `{fwbootmgr}`, `{memdiag}`, and global settings containers.
    static bool isProtectedIdentifier(const std::wstring& id, const std::wstring& currentActiveGuid = L"");
    static std::wstring sanitizeDescription(const std::wstring& text);
    static std::wstring getBackupsDirectory();
    static std::wstring selectBackupsDirectory(const std::wstring& exeDir,
                                               const std::wstring& tempDir,
                                               bool isWinPE,
                                               bool exeBackupWritable);
    static bool buildVhdDeviceTarget(const std::wstring& vhdRelativePath,
                                     bool useLocate,
                                     wchar_t fixedDriveLetter,
                                     std::wstring& outDeviceTarget,
                                     wchar_t* outDetectedDrive = nullptr);
    static bool parseEnumOutput(const std::wstring& bootMgrOutput,
                                const std::wstring& osLoaderOutput,
                                BcdBootMgr& outMgr,
                                std::vector<BcdEntry>& outEntries,
                                const std::wstring& resolvedCurrentGuid = L"");
    static bool parseEnumAllOutput(const std::wstring& fullOutput,
                                   BcdBootMgr& outMgr,
                                   std::vector<BcdEntry>& outEntries,
                                   const std::wstring& resolvedCurrentGuid = L"");

private:
    BcdManager() = default;
    ~BcdManager() { closeCurrentStore(); }

    StoreType currentStoreType_ = StoreType::ACTIVE_SYSTEM;
    std::wstring customStorePath_;
    std::wstring currentEspVolumePath_;
    int currentEspDiskNum_ = -1;
    int currentEspPartNum_ = -1;
    std::wstring currentActiveGuid_;
    wchar_t mountedEspDriveLetter_ = 0;
    bool mountedEspByUs_ = false;
    core::TempMountGuard espMountGuard_;
    bool lastAutoBackupFailed_ = false;
    bool allowMutationWithoutBackup_ = false;
    bool rebootPending_ = false;
    bool lastStoreWasActiveLocked_ = false;
    bool lastStoreMissingBcd_ = false;
    bool currentExternalIsMbr_ = false;
    std::wstring lastBackupError_;
    std::wstring lastStoreError_;

    std::wstring getExternalBcdRelPath() const noexcept {
        return currentExternalIsMbr_ ? L":\\Boot\\BCD" : L":\\EFI\\Microsoft\\Boot\\BCD";
    }

    void resetBackupErrorState() noexcept {
        lastAutoBackupFailed_ = false;
        lastBackupError_.clear();
    }

    // Helper for executing bcdedit with the current /store argument if needed
    core::ProcessResult runBcdEdit(const std::wstring& args);

    // Pre-mutation automatic backup (aborts mutation if backup fails unless allowMutationWithoutBackup_ is set)
    bool autoBackup();
};

} // namespace bcd
