#pragma once
#include <string>
#include <cstdint>
#include <windows.h>

namespace core {

/// Host runtime environment snapshot detected at startup.
struct SystemInfo {
    bool isWinPE = false;
    bool isInsideVHDX = false;
    std::wstring currentVHDXPath;
};

/// On-disk filesystem / encryption signature detected from raw boot-sector reads.
enum class FilesystemSignature {
    UNKNOWN,
    NTFS,
    FAT32,
    EXFAT,
    BITLOCKER,
    EXT_FS,      // ext2/ext3/ext4 (superblock magic 0xEF53 at 0x438)
    BTRFS,       // magic "_BHRfS_M" at 0x10040
    XFS,         // magic "XFSB" at 0x0
    LINUX_SWAP   // magic "SWAPSPACE2" at 0xFF6
};

/// Classify a raw sector/superblock byte buffer (requires >= 512 bytes for basic FS, >= 68 KiB for Btrfs).
FilesystemSignature classifyFilesystemSignatureBuffer(const uint8_t* buf, size_t len);
/// Return a human-readable label for a FilesystemSignature value.
std::wstring filesystemSignatureName(FilesystemSignature sig);
/// Open a device or volume path and classify its filesystem signature at startOffsetBytes.
FilesystemSignature detectDeviceFilesystemSignature(const std::wstring& devicePath,
                                                    uint64_t startOffsetBytes = 0);
/// Resolve the live Windows drive root (e.g. "C:\").
std::wstring getWindowsDriveRoot();

/// Return true if the current process token has Administrator elevation.
bool checkElevation();
/// Enable backup, restore, take-ownership, shutdown, manage-volume, and firmware privileges.
bool acquirePrivileges();
/// Detect UEFI vs legacy BIOS firmware across Windows 7 through Windows 11.
bool isUefiFirmware();
/// Return the host OS architecture ("amd64", "arm64", or "x86").
std::wstring getHostArchitecture();
/// Detect WinPE and self-VHDX native-boot status.
SystemInfo detectEnvironment();
/// Find the highest unused drive letter from Z: down to D:, optionally excluding excludeLetter.
wchar_t findFreeDriveLetter(wchar_t excludeLetter = 0);
/// Find the highest unused drive letter from Z: down to D:, skipping any letters in excludeLetters.
wchar_t findFreeDriveLetterExcluding(const std::wstring& excludeLetters);
/// Return true if the volume at rootPath is formatted with NTFS.
bool isVolumeNTFS(const std::wstring& rootPath);
/// Detect BitLocker protection via Shell Property System with WinPE sector-signature fallback.
bool isBitLockerProtected(const std::wstring& volume);
/// Query caller-available free bytes on the volume at rootPath.
uint64_t getFreeSpaceBytes(const std::wstring& rootPath);

} // namespace core
