#pragma once
// ============================================================================
// menus.hpp — UI Screen prototypes and main menu coordinator
// Part of vhdbootmgr / ui
// ============================================================================

#include <string>
#include <functional>
#include "core/sysinfo.hpp"

namespace ui {

// Top-level application coordinator menu
void runMainMenu(const core::SystemInfo& sysInfo);

// Shared pre-boot guard: warns or offers to clear Read-Only lock on target VHD/VHDX
void checkAndPromptReadOnlyVhd(const std::wstring& rawOrRelPath, wchar_t preferDrive = 0);

// Shared BCD mutation runner: prompts for explicit bypass if pre-mutation auto-backup failed
bool runBcdMutationWithBackupGate(const std::function<bool()>& fn, bool* outDeclinedBackupBypass = nullptr);

// Shared local VHD/VHDX folder & space-check path helpers
bool isNetworkOrUncPath(const std::wstring& path);
std::wstring stripFolderTrailingSlashes(std::wstring folder);
std::wstring findDeepestExistingDir(const std::wstring& dir, const std::wstring& fallbackFile);

// Dedicated Subsystem Screens
void runVhdxMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, const std::wstring& bcdTarget);
void runIsoBuilderMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, const std::wstring& bcdTarget);
void runOfflineCustomizerMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, const std::wstring& bcdTarget);
void runBcdManagerMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, std::wstring& bcdTarget);
void runDiskProvisionerMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, const std::wstring& bcdTarget);
void runDiagnosticsMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, const std::wstring& bcdTarget);

} // namespace ui
