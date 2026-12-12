// ============================================================================
// menus.cpp — Top-level Application Coordinator & Main Menu
// Part of vhdbootmgr / ui
// ============================================================================

#include "ui/menus.hpp"
#include "ui/console.hpp"
#include "bcd/bcd_mgr.hpp"
#include "core/guards.hpp"
#include "core/utils.hpp"
#include "disk/disk_mgr.hpp"
#include "vhdx/vhdx_mgr.hpp"

#include <vector>
#include <string>
#include <filesystem>

namespace ui {

void checkAndPromptReadOnlyVhd(const std::wstring& rawOrRelPath, wchar_t preferDrive) {
    std::wstring normRel = disk::normalizeLocateVhdPath(rawOrRelPath);
    if (normRel.empty() || normRel == L"\\") return;

    auto checkSinglePath = [](const std::wstring& fullFile) {
        DWORD attrs = GetFileAttributesW(fullFile.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_READONLY)) return;

        auto& mgr = vhdx::VhdxManager::instance();
        if (mgr.hasLocalChildren(fullFile)) {
            showModalMessage(L"Read-Only Base Image Warning",
                             fullFile + L"\nis locked as Read-Only to protect the Sandbox Copies that depend on it.\n\n"
                             L"Windows cannot start directly from a Read-Only virtual disk.\n"
                             L"Select and boot one of its Sandbox Copies instead.",
                             Color::YELLOW);
        } else {
            if (confirmAction(L"STARTUP BLOCKED: Read-Only Lock Enabled\n\n" + fullFile +
                              L"\nis currently marked Read-Only.\n\n"
                              L"Windows cannot start from a virtual disk while Read-Only is enabled.\n"
                              L"Unlock Read-Only on this file so it can boot normally?")) {
                std::wstring reason;
                if (mgr.setReadOnlyAttribute(fullFile, false, reason)) {
                    showModalMessage(L"Unlocked", reason, Color::GREEN);
                } else {
                    showModalMessage(L"Error", reason, Color::RED);
                }
            }
        }
    };

    if (preferDrive != 0) {
        std::wstring preferred = std::wstring(1, preferDrive) + L":" + normRel;
        std::error_code ec;
        if (std::filesystem::exists(preferred, ec)) {
            checkSinglePath(preferred);
            return;
        }
    }

    core::ErrorModeGuard errGuard;
    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(drives & (1u << i))) continue;
        wchar_t ltr = static_cast<wchar_t>(L'A' + i);
        std::wstring root = std::wstring(1, ltr) + L":\\";
        UINT dt = GetDriveTypeW(root.c_str());
        if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE) continue;
        std::wstring candidate = std::wstring(1, ltr) + L":" + normRel;
        std::error_code ec;
        if (std::filesystem::exists(candidate, ec)) {
            checkSinglePath(candidate);
        }
    }

    // Also probe online unlettered fixed/removable volumes (e.g. WinPE diskpart automount disable).
    wchar_t volBuf[MAX_PATH] = {};
    HANDLE hFindVol = FindFirstVolumeW(volBuf, ARRAYSIZE(volBuf));
    if (hFindVol != INVALID_HANDLE_VALUE) {
        std::wstring relNoSlash = (!normRel.empty() && (normRel.front() == L'\\' || normRel.front() == L'/'))
            ? normRel.substr(1) : normRel;
        do {
            std::wstring volRoot = core::ensureTrailingBackslash(volBuf);
            if (core::isWinPeRamdiskPath(volRoot)) continue;
            UINT dt = GetDriveTypeW(volRoot.c_str());
            if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE) continue;
            bool hasDriveLetter = false;
            for (const auto& mp : core::getVolumeMountPaths(volRoot)) {
                if (mp.size() == 3 && core::isAsciiDriveLetter(mp[0]) && mp[1] == L':' && mp[2] == L'\\') {
                    hasDriveLetter = true;
                    break;
                }
            }
            if (hasDriveLetter) continue;
            std::wstring candidate = volRoot + relNoSlash;
            std::error_code ec;
            if (std::filesystem::exists(candidate, ec)) {
                checkSinglePath(candidate);
            }
        } while (FindNextVolumeW(hFindVol, volBuf, ARRAYSIZE(volBuf)));
        FindVolumeClose(hFindVol);
    }
}

bool runBcdMutationWithBackupGate(const std::function<bool()>& fn, bool* outDeclinedBackupBypass) {
    if (outDeclinedBackupBypass) *outDeclinedBackupBypass = false;
    if (fn()) return true;
    auto& bcd = bcd::BcdManager::instance();
    if (bcd.didLastAutoBackupFail()) {
        if (confirmAction(L"WARNING: Automatic boot-menu backup could not be saved:\n" +
                          bcd.getLastBackupError() +
                          L"\n\nContinue making this boot menu change WITHOUT saving a backup?")) {
            struct AllowWithoutBackupResetGuard {
                bcd::BcdManager& mgr;
                ~AllowWithoutBackupResetGuard() noexcept {
                    mgr.setAllowMutationWithoutBackup(false);
                }
            } resetGuard{ bcd };
            bcd.setAllowMutationWithoutBackup(true);
            return fn();
        }
        if (outDeclinedBackupBypass) *outDeclinedBackupBypass = true;
    }
    return false;
}

bool isNetworkOrUncPath(const std::wstring& path) {
    std::wstring p = path;
    for (wchar_t& ch : p) {
        if (ch == L'/') ch = L'\\';
    }
    return core::startsWithIgnoreCase(p, L"\\\\?\\UNC\\") ||
           (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\' &&
            !core::startsWithIgnoreCase(p, L"\\\\?\\") &&
            !core::startsWithIgnoreCase(p, L"\\\\.\\"));
}

std::wstring stripFolderTrailingSlashes(std::wstring folder) {
    size_t minKeep = 3;
    if (core::startsWithIgnoreCase(folder, L"\\\\?\\Volume{")) {
        size_t braceEnd = folder.find(L'}');
        minKeep = (braceEnd != std::wstring::npos) ? (braceEnd + 2) : 3;
    }
    while (folder.size() > minKeep && (folder.back() == L'\\' || folder.back() == L'/')) {
        folder.pop_back();
    }
    return folder;
}

std::wstring findDeepestExistingDir(const std::wstring& dir, const std::wstring& fallbackFile) {
    std::filesystem::path probe(dir);
    std::error_code ec;
    while (!probe.empty() && (!std::filesystem::is_directory(probe, ec) || ec)) {
        auto parent = probe.parent_path();
        if (parent == probe) break;
        probe = parent;
    }
    std::wstring resolved = !probe.empty() ? probe.wstring() : std::filesystem::path(fallbackFile).root_path().wstring();
    return resolved.empty() ? dir : core::ensureTrailingBackslash(resolved);
}

// ---------------------------------------------------------------------------
// Main Application Menu Loop
// ---------------------------------------------------------------------------
void runMainMenu(const core::SystemInfo& sysInfo) {
    std::wstring envBadge;
    if (sysInfo.isWinPE) {
        envBadge = L"[WinPE]";
    } else {
        envBadge = L"[Windows]";
    }
    if (sysInfo.isInsideVHDX) {
        envBadge += L" [Booted from Virtual Disk]";
    }

    std::wstring bcdTarget = bcd::BcdManager::instance().getStoreDescription();

    std::vector<MenuItem> items = {
        { L"Virtual Disk & Sandbox Manager",    L"Virtual Disks", Color::CYAN },
        { L"Install Windows from ISO",          L"OS Installer",  Color::GREEN },
        { L"Customize Offline Windows",         L"Settings",      Color::YELLOW },
        { L"Boot Menu & Startup Options",       L"Boot Menu",     Color::CYAN },
        { L"Drive Partition & UEFI Boot Setup", L"Drive Setup",   Color::GREEN },
        { L"Boot Health Check & Logs",          L"Health Check",  Color::CYAN }
    };

    std::vector<HelpEntry> moduleHelp = {
        {
            L"[1] Virtual Disk & Sandbox Manager",
            L"Create, mount, shrink (compact), merge, reset, or delete virtual hard disks (.vhd / .vhdx) and linked sandbox copies.",
            L"Creates or modifies virtual disk files. Sandbox base images are locked Read-Only for safety; resetting or deleting erases sandbox data.",
            Color::CYAN,
            Color::YELLOW
        },
        {
            L"[2] Install Windows from ISO",
            L"Install Windows 7, 8/8.1, 10, or 11 from an .ISO file or install image using [1] VHDX Virtual Disk or [2] Standard Bare-Metal Drive (Master PC / WinPE).",
            L"VHDX mode creates a portable virtual disk; Standard mode erases one chosen non-system drive, creates official EFI/MSR/Windows/Recovery partitions, and sets up booting.",
            Color::GREEN,
            Color::YELLOW
        },
        {
            L"[3] Customize Offline Windows",
            L"Update settings inside an offline Windows virtual disk: portable USB/NVMe drivers, Fast Startup, PC name, drivers, and first-time setup.",
            L"View-Only mode makes no changes. Allow-Changes mode edits offline Windows settings/drivers and warns if linked sandboxes depend on it.",
            Color::YELLOW,
            Color::YELLOW
        },
        {
            L"[4] Boot Menu & Startup Options",
            L"Manage Windows Boot Manager entries: add or edit virtual disks, pick default OS, set wait timer, or restart once into a chosen OS.",
            L"Updates boot configuration (automatically saves a backup first). 'Restart Once' sets a one-time boot target and immediately restarts your PC.",
            Color::CYAN,
            Color::YELLOW
        },
        {
            L"[5] Drive Partition & UEFI Boot Setup",
            L"Inspect physical drives, prepare a blank USB/SSD for booting virtual disks, repair a broken UEFI boot partition, or add boot files.",
            L"Caution: [P] erases all data on the chosen non-system disk and prepares a clean boot partition. [R] formats only the small EFI boot partition.",
            Color::RED,
            Color::RED
        },
        {
            L"[6] Boot Health Check & Logs",
            L"Scan any virtual disk for 6 common startup problems (Read-Only lock, free space, BitLocker, broken sandbox links, duplicate paths) and view logs.",
            L"Safe (read-only): scans and logs never change files unless you explicitly choose to unlock Read-Only protection.",
            Color::GREEN,
            Color::GREEN
        }
    };

    int selected = 0;
    bool running = true;

    auto launchSelected = [&]() {
        switch (selected) {
        case 0: runVhdxMenu(sysInfo, envBadge, bcdTarget); break;
        case 1: runIsoBuilderMenu(sysInfo, envBadge, bcdTarget); break;
        case 2: runOfflineCustomizerMenu(sysInfo, envBadge, bcdTarget); break;
        case 3:
            runBcdManagerMenu(sysInfo, envBadge, bcdTarget);
            if (bcd::BcdManager::instance().isRebootPending()) running = false;
            break;
        case 4: runDiskProvisionerMenu(sysInfo, envBadge, bcdTarget); break;
        case 5: runDiagnosticsMenu(sysInfo, envBadge, bcdTarget); break;
        }
    };

    while (running) {
        int w = getConsoleWidth();
        int h = getConsoleHeight();
        bcdTarget = bcd::BcdManager::instance().getStoreDescription();

        drawScreenFrame(envBadge, bcdTarget, L"Main Menu - Choose a tool ([1-6] or Arrow Keys):");

        int menuRows = drawMenu(items, selected, 5, 4, (std::max)(6, h - 13), true);
        int infoRow = 5 + menuRows + 1;
        if (selected >= 0 && selected < static_cast<int>(moduleHelp.size())) {
            drawActionInfoPanel(infoRow, w, h - infoRow - 1,
                                items[static_cast<size_t>(selected)].label,
                                moduleHelp[static_cast<size_t>(selected)].description,
                                moduleHelp[static_cast<size_t>(selected)].sideEffect,
                                moduleHelp[static_cast<size_t>(selected)].sideEffectColor);
        }
        drawFooterTiers(h - 1, w, {
            L" [\x2191\x2193] Move   [Enter] Open   [1-6] Quick Select   [H] Help   [+/-] Text Size   [Esc/Q] Quit",
            L" [\x2191\x2193] Move  [Enter] Open  [1-6] Select  [H]elp  [+/-] Font  [Esc] Quit"
        });

        auto ev = readKey();
        switch (ev.key) {
        case Key::UP: case Key::CHAR_K:
            selected = (selected - 1 + static_cast<int>(items.size())) % static_cast<int>(items.size());
            break;
        case Key::DOWN: case Key::CHAR_J:
            selected = (selected + 1) % static_cast<int>(items.size());
            break;
        case Key::HOME:
            selected = 0;
            break;
        case Key::END:
            selected = static_cast<int>(items.size()) - 1;
            break;
        case Key::PAGE_UP:
            selected = (std::max)(0, selected - 5);
            break;
        case Key::PAGE_DOWN:
            selected = (std::min)(static_cast<int>(items.size()) - 1, selected + 5);
            break;
        case Key::ENTER:
            launchSelected();
            break;
        case Key::CHAR_H:
            showHelpModal(L"Main Menu - Tools & Overview", moduleHelp);
            break;
        case Key::ESCAPE: case Key::CHAR_Q: {
            auto pendingRo = vhdx::VhdxManager::instance().getPendingReadOnlyRestorePaths();
            if (!isInteractiveConsole()) {
                running = false;
                break;
            }
            if (!pendingRo.empty()) {
                std::wstring msg = L"The following Read-Only virtual disk(s) were unlocked and mounted via [1] -> [A]:\n";
                for (size_t i = 0; i < (std::min<size_t>)(pendingRo.size(), 4); ++i) {
                    msg += L"  * " + pendingRo[i] + L"\n";
                }
                msg += L"\nUnmount them now to restore Read-Only protection before exiting?";
                if (confirmAction(msg, L"Unmount & Exit", L"Stay in Menu / Keep")) {
                    std::wstring failList;
                    for (const auto& p : pendingRo) {
                        std::wstring dErr;
                        if (!vhdx::VhdxManager::instance().detachVhdx(p, &dErr)) {
                            failList += L"\n  * " + p + (dErr.empty() ? L"" : (L" (" + dErr + L")"));
                        }
                    }
                    if (!failList.empty()) {
                        if (confirmAction(L"Failed to unmount & restore Read-Only on:" + failList +
                                          L"\n\nClose open Explorer windows and retry, or exit anyway?",
                                          L"Exit Anyway", L"Cancel Exit")) {
                            vhdx::VhdxManager::instance().releasePersistentMountsOnExit();
                            running = false;
                        }
                        break;
                    }
                    running = false;
                    break;
                }
                if (confirmAction(L"Keep those virtual disks mounted Read-Write after closing vhdbootmgr?",
                                  L"Keep Mounted & Exit", L"Cancel Exit (Stay)")) {
                    vhdx::VhdxManager::instance().releasePersistentMountsOnExit();
                    running = false;
                }
                break;
            }
            if (confirmAction(L"Exit vhdbootmgr?")) {
                running = false;
            }
            break;
        }
        case Key::F5:
            break;
        case Key::ZOOM_IN:
        case Key::ZOOM_OUT:
        case Key::OTHER:
            if (handleFontResizeKey(ev)) {
                break;
            }
            if (ev.ch == L'?') {
                showHelpModal(L"Main Menu - Tools & Overview", moduleHelp);
            } else if (ev.ch >= L'1' && ev.ch <= L'6') {
                selected = ev.ch - L'1';
                launchSelected();
            }
            break;
        default:
            break;
        }
    }
}

} // namespace ui
