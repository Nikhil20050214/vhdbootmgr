#pragma once
// ============================================================================
// utils.hpp — Common utility functions and helpers
// Part of vhdbootmgr / core
// ============================================================================

#include <string>
#include <vector>
#include <cstdint>
#include <windows.h>
#include "core/proc.hpp"

namespace core {

/// Format byte count into human-readable units (B, KB, MB, GB, TB).
std::wstring formatBytes(uint64_t bytes, int precision = 1);
/// Format a Win32/VirtDisk error code into a concise user-facing summary.
std::wstring formatWin32ErrorSummary(unsigned long err);
/// Strip leading and trailing ASCII whitespace (" \t\r\n").
std::wstring trim(const std::wstring& s);
/// Return a lowercase copy using wide-character locale conversion.
std::wstring toLower(const std::wstring& s);
/// Case-insensitive wide-string equality check.
bool equalsIgnoreCase(const std::wstring& a, const std::wstring& b);
/// Case-insensitive prefix check.
bool startsWithIgnoreCase(const std::wstring& str, const std::wstring& prefix);
/// Case-insensitive file extension check (ext should include leading dot).
bool hasExtensionIgnoreCase(const std::wstring& path, const std::wstring& ext);
/// Return true if ch is an ASCII alphabetic drive letter (A-Z / a-z).
bool isAsciiDriveLetter(wchar_t ch);
/// Trim outer whitespace and matching enclosing double quotes.
std::wstring stripQuotesAndTrim(const std::wstring& s);
/// Append trailing backslash to bare "X:" drive inputs; leaves other paths unchanged.
std::wstring normalizeDriveRootInput(const std::wstring& path);
/// Ensure path ends with a trailing backslash when non-empty.
std::wstring ensureTrailingBackslash(const std::wstring& path);
/// Remove all trailing '\\' and '/' characters from path.
std::wstring stripTrailingSlashes(const std::wstring& path);
/// Convert path to absolute lexically-normalized lowercase form.
std::wstring normalizePathLower(const std::wstring& path);
/// Resolve symlinks, SUBST, and junctions via GetFinalPathNameByHandleW and normalize lowercase.
std::wstring canonicalizeExistingPathLower(const std::wstring& path);
/// Query a DOS device target with exponential buffer growth; preserves GetLastError on failure.
std::wstring queryDosDeviceDynamic(const std::wstring& deviceName, DWORD* outLastError = nullptr);
/// Return the directory containing the running executable (drive root keeps trailing backslash, e.g. X:\).
std::wstring getExecutableDirectory();
/// Return the system temporary directory (with trailing backslash).
std::wstring getTempDirectory();
/// Return a writable non-RAMDisk temporary directory in WinPE when available (else empty).
std::wstring getOffRamdiskTempDirectory(uint64_t minFreeBytes = 2ULL * 1024 * 1024);
/// Return the physical disk numbers backing a mounted drive letter via volume disk extents.
std::vector<uint32_t> getVolumePhysicalDiskNumbers(wchar_t driveLetter);
/// Select and create a safe writable staging directory, respecting excluded disks/drives and WinPE RAMDisk limits.
std::wstring selectSafeStagingDirectory(const std::wstring& folderName,
                                        uint64_t minFreeBytes,
                                        wchar_t preferredDrive = 0,
                                        const std::vector<uint32_t>& excludedDiskNumbers = {},
                                        const std::vector<wchar_t>& excludedDriveLetters = {},
                                        bool allowRamdiskFallback = false);
/// Normalize processor architecture string to Windows Unattend canonical token (amd64, arm64, x86).
std::wstring normalizeArchToken(const std::wstring& raw);
/// Read IMAGE_FILE_HEADER.Machine from a PE executable and return amd64, arm64, x86, or empty string.
std::wstring getPeExecutableArch(const std::wstring& rawPath);
/// Verify that a PE executable's IMAGE_FILE_HEADER.Machine matches the running host/WoW64 capabilities.
bool isPeExecutableCompatibleWithHost(const std::wstring& rawPath);
/// Enumerate all mount paths (drive letters and NTFS folder mount points) for a volume GUID.
std::vector<std::wstring> getVolumeMountPaths(const std::wstring& volumeName);
/// Find the \\?\Volume{...}\ GUID path whose DOS device target matches deviceTarget (e.g. \Device\HarddiskVolume2).
std::wstring findVolumeGuidByDosTarget(const std::wstring& deviceTarget);
/// Return true if running inside Windows PE (MiniNT, PEBootType, or WinPE RAMDisk).
bool isWinPeEnvironment();
/// Return true if running in WinPE and path resides on the volatile WinPE RAMDisk drive.
bool isWinPeRamdiskPath(const std::wstring& path);
/// Probe System32 (and optional extra directories) for an executable; returns quoted path or empty string.
std::wstring probeSystemToolPath(const wchar_t* exeName,
                                 const std::vector<std::wstring>& extraDirs = {});
/// Resolve an inbox system tool under System32 as a double-quoted path when present.
std::wstring resolveSystemToolPath(const wchar_t* exeName);
/// Strip quotes, control characters, and trailing backslashes to keep CLI arguments CommandLineToArgvW-safe.
std::wstring sanitizeCliArgText(const std::wstring& text, const std::wstring& fallback = L"");
/// Parse an unsigned integer strictly within [minVal, maxVal].
bool parseBoundedUint64(const std::wstring& raw, uint64_t minVal, uint64_t maxVal, uint64_t& outVal);
/// Locate an existing \vhd folder across local fixed/removable drives, or return fallback.
std::wstring findDefaultVhdFolder(const std::wstring& fallback = L"C:\\vhd");
/// Extract a drive-relative VHD path from BCD/Win32 paths (rejects UNC paths).
std::wstring extractVhdRelativePath(const std::wstring& rawPath,
                                    wchar_t* outDetectedDrive = nullptr,
                                    bool cleanControlsAndTrailingSlash = false);

/// Check lossless conversion under the real OS legacy ANSI codepage (e.g. for diskpart scripts and labels).
bool isAnsiCodepageRepresentable(const std::wstring& text,
                                  unsigned int* outCodepage = nullptr,
                                  std::string* outEncoded = nullptr);
/// Host metadata for an attached VHD/VHDX volume queried via Storage Dependency API.
struct AttachedVhdVolumeInfo {
    bool isVirtualDisk = false;
    bool isDynamicOrDiff = false;
    wchar_t hostDriveLetter = 0;
};

/// Inspect whether driveLetter lives on an attached VHD/VHDX and locate its host volume drive letter.
AttachedVhdVolumeInfo inspectAttachedVhdVolume(wchar_t driveLetter);

/// Write a temporary script encoded in legacy ACP and execute it with diskpart.exe /s.
ProcessResult runDiskpartScript(const std::wstring& scriptContent,
                                const std::wstring& scriptNamePrefix = L"vhdbootmgr_dp",
                                int timeoutMs = 0);

/// Return true if raw hiberfil.sys header bytes indicate active hibernation/Fast Startup (HIBR/RSTR, never WAKE).
bool isHibernatedHiberfilHeader(const void* buf, size_t len);
/// Read-only check for active hibernation/Fast Startup signature (HIBR/RSTR) on a volume's hiberfil.sys.
bool isDriveHibernatedVolume(const std::wstring& rootOrPath);

/// Probe whether rawDir is writable and has at least minFreeBytes of free space.
bool isDirectoryWritableAndHasSpace(const std::wstring& rawDir, uint64_t minFreeBytes);

/// Extract concise user-facing error output (preferring stderr, falling back to stdout) from a child process.
std::wstring extractProcessDetail(const ProcessResult& r);

/// Clear read-only/hidden/system attributes and delete file (returns true if deleted or already absent).
bool forceDeleteFile(const std::wstring& path);

/// Remove registry hive transaction sidecar logs (.LOG, .LOG1, .LOG2) adjacent to hiveFile.
void cleanupHiveTransactionLogs(const std::wstring& hiveFile);

} // namespace core
