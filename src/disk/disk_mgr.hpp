#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <windows.h>
#include "core/guards.hpp"
#include "core/sysinfo.hpp"

namespace disk {

// EFI System Partition Type GUID: C12A7328-F81F-11D2-BA4B-00A0C93EC93B
inline const GUID ESP_GUID = {
    0xc12a7328, 0xf81f, 0x11d2,
    { 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b }
};

// Microsoft Reserved Partition GUID: E3C9E316-0B5C-4DB8-817D-F92DF00215AE
inline const GUID MSR_GUID = {
    0xe3c9e316, 0x0b5c, 0x4db8,
    { 0x81, 0x7d, 0xf9, 0x2d, 0xf0, 0x02, 0x15, 0xae }
};

// Windows Recovery Environment Partition GUID: DE94BBA4-06D1-4D40-A16A-BFD50179D6AC
inline const GUID RECOVERY_GUID = {
    0xde94bba4, 0x06d1, 0x4d40,
    { 0xa1, 0x6a, 0xbf, 0xd5, 0x01, 0x79, 0xd6, 0xac }
};

// Linux Filesystem Data GUID: 0FC63DAF-8483-4772-8E79-3D69D8477DE4
inline const GUID LINUX_FS_GUID = {
    0x0fc63daf, 0x8483, 0x4772,
    { 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4 }
};

// Linux Swap GUID: 0657FD6D-A4AB-43C4-84E5-0933C84B4F4F
inline const GUID LINUX_SWAP_GUID = {
    0x0657fd6d, 0xa4ab, 0x43c4,
    { 0x84, 0xe5, 0x09, 0x33, 0xc8, 0x4b, 0x4f, 0x4f }
};

// Linux Root x86-64 GUID: 4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709
inline const GUID LINUX_ROOT_X64_GUID = {
    0x4f68bce3, 0xe8cd, 0x4db1,
    { 0x96, 0xe7, 0xfb, 0xca, 0xf9, 0x84, 0xb7, 0x09 }
};

/// Storage bus protocol reported by IOCTL_STORAGE_QUERY_PROPERTY.
enum class BusType {
    UNKNOWN,
    NVME,
    SATA,
    USB,
    SCSI,
    VIRTUAL,
    OTHER
};

/// Partition table layout style reported by IOCTL_DISK_GET_DRIVE_LAYOUT_EX.
enum class PartitionStyle {
    RAW,
    MBR,
    GPT
};

/// Discovered partition layout entry enriched with volume GUID, drive letter, and filesystem signature.
struct PartitionInfo {
    uint32_t partitionNumber = 0;
    uint64_t startingOffset = 0;
    uint64_t partitionLength = 0;
    GUID partitionTypeGuid = {};      // For GPT
    GUID partitionId = {};            // Unique partition GUID
    bool isEsp = false;               // True if EFI System Partition
    wchar_t currentDriveLetter = 0;   // If assigned
    std::wstring volumeDevicePath;    // e.g. \\?\Volume{...}
    core::FilesystemSignature fsSig = core::FilesystemSignature::UNKNOWN;
    std::wstring fsLabel;             // e.g. NTFS, FAT32, ext2/3/4, Btrfs, XFS, Linux Swap, BitLocker, RAW
    uint8_t mbrPartitionType = 0;     // For MBR: raw partition type byte (e.g. 0x07, 0x27, 0x83)
    bool isLogical = false;           // For MBR: true if inside an extended container
    bool isMbrActive = false;         // For MBR: true if BootIndicator (Active) flag is set
};

/// Span of an MBR Extended Partition container (`0x05` / `0x0F`).
struct MbrExtendedContainer {
    uint64_t startingOffset = 0;
    uint64_t partitionLength = 0;
    uint32_t partitionNumber = 0;
};

/// Physical disk metadata and partition inventory (`\\.\PhysicalDrive0..63`).
struct PhysicalDiskInfo {
    uint32_t diskNumber = 0;
    std::wstring model;
    std::wstring serialNumber;
    BusType busType = BusType::UNKNOWN;
    uint64_t sizeBytes = 0;
    PartitionStyle partStyle = PartitionStyle::RAW;
    std::vector<PartitionInfo> partitions;
    std::vector<MbrExtendedContainer> mbrExtendedContainers;
    uint32_t mbrPrimarySlotCount = 0; // Primary entries + extended containers (max 4 on MBR)
    bool isSystemOrBoot = false;
    bool isWinPeBootMedia = false;
    bool isHotplugOrRemovable = false;
    bool isOffline = false;
    bool isDynamicDisk = false;

    std::wstring getBusTypeString() const;
    std::wstring getPartStyleString() const;
    std::wstring getFormattedSize() const;
};

/// Discovered EFI System Partition descriptor including active kernel-locked BCD probe state.
struct EspVolumeInfo {
    uint32_t diskNumber = 0;
    uint32_t partitionNumber = 0;
    uint64_t sizeBytes = 0;
    std::wstring volumeDevicePath;
    wchar_t currentDriveLetter = 0;
    std::wstring diskModel;
    bool isSystemBootDisk = false;
    bool isActiveLockedBcd = false;
    bool isMbrBootStore = false;      // False = GPT EFI System Partition, True = MBR BIOS (\Boot\BCD)
};

// Enumerate all physical disks on the system
std::vector<PhysicalDiskInfo> enumerateDisks();

// Enumerate all EFI System Partitions across all disks
std::vector<EspVolumeInfo> enumerateEspPartitions();
// Enumerate Legacy BIOS MBR primary boot partitions (Active or containing \Boot\BCD)
std::vector<EspVolumeInfo> enumerateMbrBootPartitions();
// Enumerate boot store partitions (GPT UEFI ESPs and optionally MBR BIOS boot partitions)
std::vector<EspVolumeInfo> enumerateBootStorePartitions(bool includeMbrBios = true);

// Resolve the physical disk number(s) hosting a filesystem path (returns empty if inaccessible)
std::vector<uint32_t> getPhysicalDiskNumbersForPath(const std::wstring& path);

// Pure validation and parsing helpers
bool isSafeEspForWipe(const PartitionInfo& part, std::wstring* outReason = nullptr);
std::wstring sanitizeVolumeLabel(const std::wstring& rawLabel,
                                 const std::wstring& fallback = L"VHD_OS",
                                 size_t maxLen = 32);
std::vector<std::wstring> extractOsLoaderIdentifiersFromBcdOutput(const std::wstring& enumOsLoaderOutput);

// Mount an ESP volume to a temporary free drive letter using TempMountGuard
// Returns assigned drive letter (e.g. L'S'), or 0 on failure
wchar_t mountEspTemporarily(const std::wstring& volumeDevicePath, core::TempMountGuard& outGuard);

// Mount an ESP partition on a specific disk and partition number to a free drive letter
wchar_t mountEspByDiskPart(uint32_t diskNumber, uint32_t partitionNumber, core::TempMountGuard& outGuard);

// Unassign an ESP drive letter explicitly (hides EFI partition)
bool unmountEspLetter(wchar_t letter);

// RAII guard managing temporary ESP drive-letter assignments (via diskpart or SetVolumeMountPoint)
// and registering Win32 fallback cleanup with core::EmergencyRegistry for Ctrl+C/WinPE safety.
class EspMountGuard {
public:
    EspMountGuard() = default;
    ~EspMountGuard() { unmount(); }

    EspMountGuard(const EspMountGuard&) = delete;
    EspMountGuard& operator=(const EspMountGuard&) = delete;

    EspMountGuard(EspMountGuard&& other) noexcept
        : letter_(other.letter_), owned_(other.owned_), win32Guard_(std::move(other.win32Guard_)) {
        other.letter_ = 0;
        other.owned_ = false;
    }
    EspMountGuard& operator=(EspMountGuard&& other) noexcept {
        if (this != &other) {
            unmount();
            letter_ = other.letter_;
            owned_ = other.owned_;
            win32Guard_ = std::move(other.win32Guard_);
            other.letter_ = 0;
            other.owned_ = false;
        }
        return *this;
    }

    void adopt(wchar_t letter, bool owned = true);
    wchar_t mountOrReuse(uint32_t diskNumber, uint32_t partitionNumber,
                         wchar_t existingLetter, const std::wstring& volumeDevicePath = L"");
    wchar_t remountAfterFormat(uint32_t diskNumber, uint32_t partitionNumber,
                               const std::wstring& volumeDevicePath = L"");
    void unmount() noexcept;

    wchar_t letter() const noexcept { return letter_; }

private:
    wchar_t letter_ = 0;
    bool owned_ = false;
    core::TempMountGuard win32Guard_;
};

// Build diskpart GPT partition creation script (optionally removing auto-created partitions first)
std::wstring buildProvisionGptLayoutScript(uint32_t diskNumber,
                                           wchar_t espLetter,
                                           wchar_t dataLetter,
                                           const std::wstring& sanitizedLabel,
                                           const std::vector<uint32_t>& deleteAutoPartitions);

struct BareMetalTargetIdentity;
// Safe disk wipe & GPT UEFI layout creation
// Creates:
// 1. 500 MB FAT32 EFI System Partition
// 2. 16 MB MSR Partition
// 3. Remaining space NTFS Primary Partition, sets label, creates \vhd\ folder
bool provisionGptUefiDisk(uint32_t diskNumber, const std::wstring& ntfsLabel,
                          std::wstring& outEspDrive, std::wstring& outDataDrive,
                          std::wstring* outError = nullptr,
                          const BareMetalTargetIdentity* expectedIdentity = nullptr);

// Bare-metal physical drive installation (Master-PC / WinPE -> Target Drive)
enum class BareMetalLayoutStyle {
    GPT_UEFI, // EFI (500 MB FAT32) + MSR (16 MB) + Windows (NTFS) + optional Recovery (NTFS, GUID)
    MBR_BIOS  // System Reserved Active (500 MB NTFS) + Windows (NTFS) + optional Recovery (NTFS, id=27)
};

/// Expected physical identity snapshot used to verify a target disk did not shift before wipe.
struct BareMetalTargetIdentity {
    uint32_t diskNumber = UINT32_MAX;
    uint64_t expectedSizeBytes = 0;
    std::wstring expectedModel;
    std::wstring expectedSerial;
};

/// Safety validation result for bare-metal full-disk wiping/provisioning.
struct BareMetalDiskValidation {
    bool allowed = false;
    bool hasPagefile = false;
    bool hasAttachedVirtualDisk = false;
    std::wstring blockReason;
    std::vector<std::wstring> existingWarnings;
};

/// Compute Recovery partition size (0 MB < 18 GiB, 750 MB for 18-20 GiB, 1000 MB >= 20 GiB).
uint32_t computeBareMetalRecoveryMb(uint64_t diskSizeBytes, bool wantRecovery) noexcept;
/// Compute OS partition size leaving room for boot/MSR/Recovery (clamping MBR at 2,097,151 MiB).
uint64_t computeBareMetalOsPartitionMb(uint64_t diskSizeBytes,
                                       BareMetalLayoutStyle style,
                                       uint32_t recoverySizeMb) noexcept;

/// Build diskpart GPT partition creation script for bare-metal installation.
std::wstring buildBareMetalGptLayoutScript(uint32_t diskNumber,
                                           wchar_t espLetter,
                                           wchar_t osLetter,
                                           const std::wstring& sanitizedLabel,
                                           const std::vector<uint32_t>& deleteAutoPartitions,
                                           uint64_t osPartitionSizeMb = 0);

/// Build diskpart MBR/BIOS partition creation script for bare-metal installation.
std::wstring buildBareMetalMbrScript(uint32_t diskNumber,
                                     wchar_t bootLetter,
                                     wchar_t osLetter,
                                     const std::wstring& sanitizedLabel,
                                     uint64_t osPartitionSizeMb = 0);

std::wstring buildBcdBootBiosArgs(const std::wstring& winDirSource,
                                  const std::wstring& bootTarget,
                                  bool verbose = true);

/// Enumerate drive letters hosting active `PagingFiles` or `ExistingPageFiles`.
std::vector<wchar_t> getActivePagefileDriveLetters();
/// Collect physical disk numbers hosting any attached VHD/VHDX/ISO (via mounted volumes or PhysicalDrive0..63).
std::vector<uint32_t> collectAllAttachedVhdHostDiskNumbers();

/// Pure 4-layer safety gate checking System/Boot, source/exe disks, active pagefiles, and VHD/ISO host disks.
BareMetalDiskValidation validateBareMetalTargetDisk(
    const PhysicalDiskInfo& disk,
    const std::vector<uint32_t>& blockedSourceDisks,
    const std::vector<wchar_t>& pagefileLetters = {},
    const std::vector<uint32_t>& attachedVhdxHostDisks = {});

/// Live inspection combining `validateBareMetalTargetDisk` with BitLocker and existing Windows detection.
BareMetalDiskValidation inspectBareMetalTargetDisk(
    const PhysicalDiskInfo& disk,
    const std::vector<uint32_t>& blockedSourceDisks);

/// Atomically re-verify hardware identity + safety gates, wipe, and provision GPT/MBR layout for bare-metal OS install.
bool provisionBareMetalDisk(const BareMetalTargetIdentity& target,
                            BareMetalLayoutStyle style,
                            bool createRecoveryPartition,
                            const std::wstring& ntfsLabel,
                            const std::vector<uint32_t>& blockedSourceDisks,
                            std::wstring& outBootDrive,
                            std::wstring& outOsDrive,
                            uint32_t& outRecoveryPartNum,
                            uint32_t& outActualRecoveryMb,
                            std::wstring* outError = nullptr);

// Read Major/Minor/Build version integers from a PE binary's VS_FIXEDFILEINFO (e.g. ntoskrnl.exe).
bool readPeFileVersion(const std::wstring& exePath,
                       uint32_t& outMajor,
                       uint32_t& outMinor,
                       uint32_t& outBuild);

// Returns true when offline OS at osWinDir (e.g. "E:\\Windows") is Windows 7 / NT <= 6.1
// while running on a Windows 8+ (NT >= 6.2) host, where cross-generation offline ReAgentC
// risks writing a v2 ReAgent.xml schema incompatible with Windows 7 recovery.
bool isCrossGenWin7WinReMismatch(const std::wstring& osWinDir);

// Verify ReAgent.xml (UTF-8 or UTF-16LE) is non-empty XML referencing the expected WinRE folder.
bool validateReAgentXmlContent(const std::wstring& xmlPath,
                               const std::wstring& expectedPathFragment = L"Recovery\\WindowsRE");

// Resolve bootsect.exe: checks System32 first when preferSystem32 is true, else falls back to
// <mediaRoot>\boot\bootsect.exe derived from fallbackMediaPath (ISO root or ...\sources\install.*).
std::wstring resolveBootsectCommand(const std::wstring& fallbackMediaPath = L"",
                                    bool preferSystem32 = true);

/// Stage Winre.wim onto the Recovery partition and register via ReAgentC (skipped for cross-gen Win7 targets).
bool stageBareMetalWinRE(uint32_t diskNumber,
                         uint32_t recoveryPartNum,
                         wchar_t osDriveLetter,
                         std::wstring* outStatusNote = nullptr);

/// Install and verify UEFI (`bcdboot /f UEFI`) or BIOS (`bcdboot /f BIOS` + `bootsect /nt60 /mbr`) boot files.
bool installBareMetalBootloader(wchar_t osDriveLetter,
                                wchar_t bootDriveLetter,
                                BareMetalLayoutStyle style,
                                const std::wstring& entryDescription,
                                bool syncFirmware,
                                std::wstring* outError = nullptr,
                                const std::wstring& fallbackMediaPath = L"",
                                std::wstring* outNotice = nullptr);

/// Flush dirty filesystem buffers for `driveLetter` (`FlushFileBuffers` on `\\.\X:`).
bool flushVolumeWriteCache(wchar_t driveLetter) noexcept;
/// Refresh OS partition table cache via `IOCTL_DISK_UPDATE_PROPERTIES`.
bool updateDiskProperties(uint32_t diskNumber);
/// Bring an offline physical disk online cleanly (`online disk noerr`).
bool onlinePhysicalDisk(uint32_t diskNumber, std::wstring* outError = nullptr);

// Non-destructive Custom Partition Manager (Dual-Boot & Linux safe)
/// Contiguous unallocated region between partitions or disk bounds.
struct DiskGapInfo {
    uint64_t startingOffset = 0;
    uint64_t lengthBytes = 0;
};

/// Partition role when creating a new partition inside an unallocated gap.
enum class CustomPartRole {
    BASIC_DATA_NTFS,
    BASIC_DATA_FAT32,
    BASIC_DATA_EXFAT,
    EFI_FAT32,
    MSR_RESERVED
};

/// Target filesystem + GPT partition role used by Format Single Partition.
enum class FormatPartitionTarget {
    NTFS_DATA,
    FAT32_DATA,
    EXFAT_DATA,
    EFI_SYSTEM_FAT32
};

/// 5-layer single-partition mutation guard result (system, active BCD, pagefile, VHDX host, exe host) plus foreign OS warnings.
struct PartitionMutationValidation {
    bool allowed = false;
    bool isForeignOrNonWindows = false;
    std::wstring foreignSignatureLabel;
    std::wstring blockReason;
    std::vector<std::wstring> warnings;
};

/// Compute 1 MiB-aligned unallocated gaps on a disk (reserving GPT backup header / MBR 2 TiB span & MBR extended containers).
std::vector<DiskGapInfo> calculateUnallocatedGaps(uint64_t diskSizeBytes,
                                                  PartitionStyle style,
                                                  const std::vector<PartitionInfo>& partitions,
                                                  uint64_t minGapBytes = 16ULL * 1024 * 1024,
                                                  const std::vector<MbrExtendedContainer>& mbrExtendedContainers = {});

bool isLinuxOrForeignPartition(const PartitionInfo& part);
bool diskHasMsrPartition(const PhysicalDiskInfo& disk);
uint64_t calculateContiguousTrailingGapBytes(const PhysicalDiskInfo& disk, uint32_t partNumber);

std::wstring buildCreatePartitionInGapScript(uint32_t diskNumber,
                                             PartitionStyle style,
                                             CustomPartRole role,
                                             uint64_t alignedOffsetBytes,
                                             uint64_t sizeMb,
                                             wchar_t assignLetter,
                                             const std::wstring& sanitizedLabel,
                                             bool insideMbrExtended = false);

std::wstring buildExtendPartitionScript(uint32_t diskNumber,
                                        uint32_t partNumber,
                                        uint64_t extendMb);

std::wstring buildFormatPartitionScript(uint32_t diskNumber,
                                        uint32_t partNumber,
                                        PartitionStyle style,
                                        bool needsTypeReset,
                                        FormatPartitionTarget target,
                                        const std::wstring& sanitizedLabel,
                                        wchar_t assignLetter = 0);

std::wstring buildDriveLetterScript(uint32_t diskNumber,
                                     uint32_t partNumber,
                                     wchar_t currentLetter,
                                     wchar_t newLetter);

bool createPartitionInGap(uint32_t diskNumber,
                          PartitionStyle style,
                          CustomPartRole role,
                          uint64_t gapStartBytes,
                          uint64_t gapLengthBytes,
                          uint64_t sizeMb,
                          const std::wstring& volumeLabel,
                          wchar_t* outAssignedLetter = nullptr,
                          std::wstring* outError = nullptr);

uint64_t parseDiskpartShrinkMaxMb(const std::wstring& output);

bool queryNtfsShrinkMaxMb(uint32_t diskNumber,
                          uint32_t partNumber,
                          uint64_t& outMaxShrinkMb,
                          std::wstring* outError = nullptr);

bool shrinkNtfsPartition(uint32_t diskNumber,
                         uint32_t partNumber,
                         uint64_t shrinkMb,
                         std::wstring* outError = nullptr);

bool queryVolumeExtendMaxMb(uint32_t diskNumber,
                            uint32_t partNumber,
                            uint64_t& outMaxExtendMb,
                            std::wstring* outError = nullptr);

bool extendPartition(uint32_t diskNumber,
                     uint32_t partNumber,
                     uint64_t extendMb,
                     std::wstring* outError = nullptr);

/// Validate 5-layer protection rules before allowing formatting or deletion of a single partition.
PartitionMutationValidation validatePartitionMutationSafety(
    const PhysicalDiskInfo& disk,
    const PartitionInfo& part,
    const std::wstring& exePath = L"");

bool formatPartitionWithRole(uint32_t diskNumber,
                             uint32_t partNumber,
                             FormatPartitionTarget target,
                             const std::wstring& volumeLabel,
                             bool assignFreeLetterIfNone = true,
                             wchar_t* outAssignedLetter = nullptr,
                             const std::wstring& exePath = L"",
                             std::wstring* outError = nullptr);

bool deleteSinglePartition(uint32_t diskNumber,
                           uint32_t partNumber,
                           const std::wstring& exePath = L"",
                           std::wstring* outError = nullptr);

bool assignPartitionDriveLetter(uint32_t diskNumber,
                                uint32_t partNumber,
                                wchar_t newLetter,
                                const std::wstring& exePath = L"",
                                std::wstring* outError = nullptr);

bool removePartitionDriveLetter(uint32_t diskNumber,
                                uint32_t partNumber,
                                const std::wstring& exePath = L"",
                                std::wstring* outError = nullptr);

/// Staged operation types for Plan-Then-Execute mode in Custom Partition Manager (Basic Disk only).
enum class PlannedOpType {
    CREATE_IN_GAP,
    SHRINK_NTFS,
    EXTEND_NTFS,
    FORMAT_PART,
    DELETE_PART
};

/// Single queued step in a non-destructive / targeted PartitionPlan.
struct PlannedPartitionOp {
    PlannedOpType type = PlannedOpType::CREATE_IN_GAP;
    uint32_t displayPartNumber = 0;     // Advisory display index at staging time
    uint64_t targetStartOffset = 0;     // Byte offset of target gap or partition (stable across renumbering)
    uint64_t targetGapLength = 0;       // Byte length of target gap (for CREATE_IN_GAP)
    GUID targetPartitionId = {};        // GPT unique partition GUID (when available)
    bool targetWasSpecialGpt = false;   // True if target was ESP/Recovery when queued

    CustomPartRole createRole = CustomPartRole::BASIC_DATA_NTFS;
    FormatPartitionTarget formatTarget = FormatPartitionTarget::NTFS_DATA;
    uint64_t sizeMb = 0;                // Explicit MB, or 0 when claimMaxGap is true
    bool claimMaxGap = false;           // Claim 100% of contiguous unallocated gap (Enter / MAX)
    std::wstring volumeLabel;
    std::wstring summaryText;
};

/// Sequential in-memory partition plan for one Basic physical disk.
struct PartitionPlan {
    uint32_t diskNumber = 0;
    std::wstring diskModel;
    PartitionStyle style = PartitionStyle::RAW;
    std::vector<PlannedPartitionOp> steps;
};

/// Result of pure simulation of a PartitionPlan on top of PhysicalDiskInfo.
struct SimulatedDiskState {
    bool valid = false;
    std::wstring errorMessage;
    std::wstring contiguityHint;        // Explains which partition sits directly left of a free gap
    PhysicalDiskInfo projectedDisk;
    std::vector<DiskGapInfo> remainingGaps;
};

/// Result of sequential live diskpart execution of a PartitionPlan.
struct PartitionPlanExecResult {
    bool success = false;
    size_t completedSteps = 0;
    size_t failedStepIndex = 0;
    std::wstring errorMessage;
    std::vector<std::wstring> stepLogs;
};

/// Build a diagnostic hint explaining Basic-disk contiguous extend rules and naming any partition directly left of a free gap.
std::wstring buildExtendContiguityHint(const PhysicalDiskInfo& disk, uint32_t attemptedPartNumber);

/// Purely simulate all steps in a PartitionPlan using Basic-disk rules (no Dynamic Disks, MBR 2 TiB & 4-primary limits).
SimulatedDiskState simulatePartitionPlan(const PhysicalDiskInfo& baseDisk, const PartitionPlan& plan);

bool deleteEmptyMbrExtendedContainer(uint32_t diskNumber,
                                     uint64_t extStartOffset,
                                     const std::wstring& exePath = L"",
                                     std::wstring* outError = nullptr);

/// Execute a validated PartitionPlan sequentially, re-enumerating live disk/offset/GUID before every step.
PartitionPlanExecResult executePartitionPlan(const PartitionPlan& plan, const std::wstring& exePath = L"");

/// Acquired boot source directory that automatically mounts an unmounted Windows partition when needed.
struct UefiBootSource {
    std::wstring winDir;
    EspMountGuard mountGuard;
};

/// Acquire a drive-letter-backed UEFI boot template directory (mounting an unmounted Windows volume if needed).
bool acquireUefiBootSourceDir(UefiBootSource& outSource, uint32_t excludeDiskNumber = UINT32_MAX);
/// Acquire a drive-letter-backed Legacy BIOS boot template directory (mounting an unmounted Windows volume if needed).
bool acquireBiosBootSourceDir(UefiBootSource& outSource, uint32_t excludeDiskNumber = UINT32_MAX);
/// Refresh Legacy BIOS MBR boot files (\bootmgr + MBR/PBR boot code) without wiping existing BCD entries.
bool refreshMbrBootFiles(const std::wstring& winDirSource,
                         wchar_t bootDriveLetter,
                         std::wstring* outError = nullptr,
                         const std::wstring& fallbackMediaPath = L"");

/// Return true if reagentc.exe is present in System32 or WinPE X:\sources.
bool isReagentcAvailable();

// Initialize clean Windows UEFI boot files (\EFI\Microsoft\Boot + \EFI\Boot) onto ESP
// using /nofirmwaresync when syncFirmware==false, and strip all OS loader entries so the BCD
// contains only {bootmgr} with zero OS boot entries.
bool initializeCleanWindowsEfi(const std::wstring& winDirSource,
                               wchar_t espDriveLetter,
                               std::wstring* outError = nullptr,
                               bool syncFirmware = false,
                               uint32_t excludeDiskNumber = UINT32_MAX);

// Initialize clean Legacy BIOS MBR boot files (\Boot\BCD + \bootmgr + MBR boot sector)
// and strip all OS loader entries so the BCD contains only {bootmgr}.
bool initializeCleanWindowsMbr(const std::wstring& winDirSource,
                               wchar_t bootDriveLetter,
                               std::wstring* outError = nullptr,
                               const std::wstring& fallbackMediaPath = L"");

// Non-destructively initialize an empty 0-entry Windows Boot Manager on an ESP while preserving
// third-party \EFI\* bootloaders (e.g. GRUB/systemd/rEFInd). Backs up any existing Microsoft BCD first.
bool initializeEmptyEspPreserveOthers(uint32_t diskNumber,
                                      uint32_t espPartNumber,
                                      const std::wstring& winDirSource,
                                      wchar_t espDriveLetter,
                                      bool syncFirmware = false,
                                      std::wstring* outBackupPath = nullptr,
                                      std::wstring* outError = nullptr,
                                      uint32_t excludeDiskNumber = UINT32_MAX);

// Non-destructively initialize an empty 0-entry Legacy BIOS MBR \Boot\BCD store after backing up any existing BCD.
bool initializeEmptyMbrPreserveOthers(uint32_t diskNumber,
                                      uint32_t partNumber,
                                      const std::wstring& winDirSource,
                                      wchar_t bootDriveLetter,
                                      std::wstring* outBackupPath = nullptr,
                                      std::wstring* outError = nullptr,
                                      const std::wstring& fallbackMediaPath = L"");

// Mark a non-logical MBR partition Active (BootIndicator = 0x80) via diskpart.
bool setMbrPartitionActive(uint32_t diskNumber,
                           uint32_t partNumber,
                           std::wstring* outError = nullptr);

// Normalize user-entered or [locate]/drive-prefixed VHD path to "\vhd\file.vhdx"
std::wstring normalizeLocateVhdPath(const std::wstring& rawPath);

// Build bcdboot.exe UEFI command arguments
std::wstring buildBcdBootUefiArgs(const std::wstring& winDirSource,
                                  const std::wstring& espTarget,
                                  bool preserveDefault,
                                  bool addLast,
                                  bool syncFirmware,
                                  bool verbose);

// Standalone UEFI Boot Manager Scaffolding
// Populates EFI boot files from a source Windows directory (e.g. host C:\Windows or mounted VHDX)
// onto an ESP partition and applies portability patches pointing to relativeVhdPath.
bool scaffoldUefiBootloader(const std::wstring& winDirSource, wchar_t espDriveLetter,
                            const std::wstring& relativeVhdPath,
                            const std::wstring& entryDescription = L"",
                            bool syncFirmware = false,
                            uint32_t excludeDiskNumber = UINT32_MAX);

// Non-destructive Standard (Non-VHD) Windows UEFI Boot Repair / Installation
// Copies EFI boot files from winDirSource onto espDriveLetter via bcdboot (preserving existing
// default OS entries when present) and registers or repairs the standard partition OS boot entry
// without modifying unrelated partitions or asking for any virtual disk path.
bool repairStandardWindowsEfi(const std::wstring& winDirSource, wchar_t espDriveLetter,
                              const std::wstring& entryDescription = L"",
                              bool syncFirmware = false,
                              std::wstring* outError = nullptr);

bool repairStandardWindowsMbr(const std::wstring& winDirSource, wchar_t bootDriveLetter,
                              const std::wstring& entryDescription = L"",
                              std::wstring* outError = nullptr,
                              const std::wstring& fallbackMediaPath = L"");

// Discovered Windows operating system installation on disk
struct DiscoveredWindowsInstall {
    std::wstring systemRoot;       // e.g. "C:\Windows"
    wchar_t driveLetter = 0;       // e.g. L'C'
    uint32_t diskNumber = UINT32_MAX;
    uint32_t partitionNumber = 0;
    uint32_t majorVersion = 0;
    uint32_t minorVersion = 0;
    uint32_t buildNumberInt = 0;
    std::wstring osName;           // e.g. "Windows 11 Pro 24H2 (Build 26100)"
    std::wstring buildNumber;      // e.g. "26100"
    std::wstring productName;      // e.g. "Windows 11 Pro"
    std::wstring displayVersion;   // e.g. "24H2"
    std::wstring computerName;     // e.g. "DESKTOP-PC"
    std::wstring volumeDevicePath; // e.g. "\\?\Volume{...}\"
    bool isCurrentRunning = false; // True if matches running GetWindowsDirectoryW
    bool isWinPE = false;          // True if running inside Windows PE RAM disk

    std::wstring formatRichDisplay() const;
};

// BitLocker unlock & third-party EFI bootloader detection helpers
bool isManageBdeAvailable();
bool isValidBitLockerRecoveryPassword(const std::wstring& recoveryPassword);
bool unlockBitLockerPartition(uint32_t diskNumber,
                                uint32_t partNumber,
                                wchar_t existingDriveLetter,
                                const std::wstring& volumeDevicePath,
                                const std::wstring& recoveryPassword,
                                wchar_t* outAssignedLetter = nullptr,
                                std::wstring* outError = nullptr);

std::vector<std::wstring> filterThirdPartyEfiFolderNames(const std::vector<std::wstring>& efiSubdirNames);
std::vector<std::wstring> scanThirdPartyEfiBootloaders(wchar_t espDriveLetter);

// Result structure for clean ESP wipe & UEFI rebuild
struct RebuildEspResult {
    bool success = false;
    std::wstring message;
    std::vector<std::wstring> addedEntries;
    std::vector<std::wstring> warnings;
};

// Scan all physical/removable disks for installed Windows operating systems (System32\ntoskrnl.exe)
std::vector<DiscoveredWindowsInstall> scanForWindowsInstallations();

// Scan all disks for bootable .vhdx/.vhd images in root or \vhd\ directory
std::vector<std::wstring> scanForBootableVhdxFiles();

// Safe Clean Wipe & Pristine Rebuild of the EFI System Partition (ESP)
// 1. Strictly validates that target partition is an ESP and <= 1 GB (prevents any data partition formatting)
// 2. Mounts ESP, executes clean wipe/format as FAT32
// 3. Deploys fresh UEFI bootloader using standard Microsoft bcdboot from sourceWinDir
// 4. Sets legacy boot menu policy (F8 Safe Mode support) and 10s timeout
// 5. Optionally registers secondary Windows installations
// 6. Injects discovered VHDX images as portable [locate] boot entries
// 7. Unmounts ESP drive letter
RebuildEspResult cleanWipeAndRebuildEsp(
    uint32_t diskNumber,
    uint32_t espPartNumber,
    const std::wstring& sourceWinDir,
    const std::vector<std::wstring>& vhdRelativePaths,
    const std::wstring& hostDescription = L"",
    const std::vector<std::wstring>& additionalWinDirs = {},
    bool includeSourceInBootMenu = true);

} // namespace disk
