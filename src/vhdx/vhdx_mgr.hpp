#pragma once

#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <cstdint>
#include <windows.h>
#include <virtdisk.h>

#include "core/guards.hpp"

namespace vhdx {

/// Backing allocation type of a VHD/VHDX image.
enum class VhdxType {
    UNKNOWN,
    FIXED,
    DYNAMIC,
    DIFFERENCING
};

/// Parent-chain and runtime boot protection status of a virtual disk node.
enum class LinkStatus {
    OK,
    BROKEN_PARENT,
    ID_MISMATCH,
    ACTIVE_BOOT_OS
};

/// Tree node representing a discovered .vhd/.vhdx virtual disk and its differencing children.
struct VhdxNode {
    std::wstring fullPath;
    std::wstring fileName;
    VhdxType type = VhdxType::UNKNOWN;
    uint64_t virtualSizeBytes = 0;
    uint64_t physicalSizeBytes = 0;
    bool isReadOnly = false;
    bool isAttached = false;
    wchar_t attachedDriveLetter = 0;
    LinkStatus linkStatus = LinkStatus::OK;
    int depth = 0;

    GUID uniqueId = {};
    GUID parentUniqueId = {};
    std::wstring parentPath;

    std::vector<std::shared_ptr<VhdxNode>> children;

    std::wstring getTypeString() const;
    std::wstring getFormattedVirtualSize() const;
    std::wstring getFormattedPhysicalSize() const;
    std::wstring getLinkStatusString() const;
};

/// Singleton manager for virtual disk discovery, lifecycle, differencing chains, and mount guards.
class VhdxManager {
public:
    static VhdxManager& instance();

    /// Scan drive roots, `\vhd\`, and registered directories to reconstruct the parent-child VHD/VHDX tree.
    std::vector<std::shared_ptr<VhdxNode>> scanAndBuildTree(const std::vector<std::wstring>& searchPaths = {});

    /// Query non-destructive VirtDisk metadata, attached drive letter, and ACTIVE_BOOT_OS status.
    bool queryVhdxInfo(const std::wstring& filePath, VhdxNode& outNode);

    /// Create a fixed-size VHD/VHDX image and optionally partition/format it with GPT or MBR NTFS.
    bool createFixedVhdx(const std::wstring& path, uint64_t sizeBytes, bool formatGptNtfs = true, bool isGpt = true, std::wstring* outError = nullptr);
    /// Create a dynamically expanding VHD/VHDX image and optionally partition/format it with GPT or MBR NTFS.
    bool createDynamicVhdx(const std::wstring& path, uint64_t sizeBytes, bool formatGptNtfs = true, bool isGpt = true, std::wstring* outError = nullptr);
    /// Mark parent Read-Only and create a differencing sandbox child bound to it.
    bool createDifferencingChild(const std::wstring& parentPath, const std::wstring& childPath, std::wstring* outError = nullptr);
    /// Atomically replace a leaf differencing child with a fresh copy against its verified offline parent.
    bool resetDifferencingChild(const std::wstring& childPath, std::wstring* outError = nullptr);

    /// Compact a detached, non-fixed, childless VHD/VHDX (with temporary RO mount for NTFS block trim).
    bool compactVhdx(const std::wstring& path, std::wstring* outError = nullptr);
    /// Expand a detached, childless Fixed or Dynamic VHD/VHDX and optionally extend its trailing NTFS partition.
    bool expandVhdx(const std::wstring& path,
                    uint64_t newVirtualSizeBytes,
                    bool extendTrailingNtfs = true,
                    std::wstring* outError = nullptr);
    /// CRITICAL: Safe merge checks for local children and siblings, blocking if any exist before merging into parent.
    bool mergeDifferencingChild(const std::wstring& childPath, std::wstring& outBlockReason, bool* outMergedIntoParent = nullptr);

    /// Attach a VHD/VHDX via VirtDisk v2/v1 (clearing/restoring RO for RW) and resolve or assign a drive letter.
    wchar_t attachVhdx(const std::wstring& path,
                       bool readOnly,
                       core::VirtualDiskGuard& outGuard,
                       std::wstring* outError = nullptr,
                       bool allowUnlettered = false);
    /// Detach a VHD/VHDX via VirtDisk API with sharing-violation retries and diskpart fallback.
    bool detachVhdx(const std::wstring& path, std::wstring* outError = nullptr);

    /// Safely delete a non-active virtual disk after detaching it and noting any local differencing children.
    bool deleteVhdx(const std::wstring& path, bool& hadChildrenWarning, std::wstring* outError = nullptr);

    /// Returns true if any local .vhd/.vhdx in discovered directories depends on `path`.
    bool hasLocalChildren(const std::wstring& path);
    /// Toggle FILE_ATTRIBUTE_READONLY, blocking unlock when local differencing children depend on `path`.
    bool setReadOnlyAttribute(const std::wstring& path, bool readOnly, std::wstring& outReason);

    /// Relink a detached differencing child's parent path metadata and lock the target parent Read-Only.
    bool relinkDifferencingParent(const std::wstring& childPath, const std::wstring& parentPath, std::wstring* outError = nullptr);
    /// Re-associate local differencing children with `parentPath` after parent modification.
    bool relinkChildrenOfParent(const std::wstring& parentPath, std::wstring* outError = nullptr);

    /// Flatten tree roots depth-first into `outList` while populating each node's `depth`.
    void flattenNodes(const std::vector<std::shared_ptr<VhdxNode>>& roots,
                      std::vector<std::shared_ptr<VhdxNode>>& outList);

    /// Normalize a custom VHDX search directory (preserves \\?\Volume{GUID}\ and drive roots).
    static std::wstring normalizeSearchDirPath(const std::wstring& dir);
    /// Register an extra directory to include in recursive virtual disk tree scans.
    void addSearchDir(const std::wstring& dir);

    /// Validate that target path lives on a writable local non-RAMDisk NTFS host volume.
    static bool validateHostVolumeForPath(const std::wstring& targetPath,
                                          uint64_t requiredMinFreeBytes = 16ULL * 1024 * 1024,
                                          std::wstring* outError = nullptr);

    /// Record FILE_ATTRIBUTE_READONLY attributes to restore on next detachVhdx() after persistent attach release.
    void recordPendingReadOnlyRestore(const std::wstring& path, DWORD originalAttrs);
    /// Retain an open VirtualDiskGuard across [1]->[A] so Ctrl+C/Close tears it down and restores Read-Only safely.
    void retainPersistentMount(const std::wstring& path, core::VirtualDiskGuard&& guard);
    /// Release retained VirtualDiskGuards on intentional "Keep Mounted & Exit" without detaching virtual disks.
    void releasePersistentMountsOnExit();
    /// List virtual disk paths that still have a pending Read-Only attribute restoration on unmount.
    std::vector<std::wstring> getPendingReadOnlyRestorePaths();

private:
    VhdxManager() = default;
    std::vector<std::wstring> m_customSearchDirs;
    std::mutex m_roMutex;
    std::unordered_map<std::wstring, DWORD> m_pendingRoRestore;
    std::unordered_map<std::wstring, core::VirtualDiskGuard> m_persistentGuards;
};

} // namespace vhdx
