// ============================================================================
// screen_customizer.cpp — Offline OS Customizer & Registry Patcher Screen
// Part of vhdbootmgr / ui / screens
// ============================================================================

#include "ui/menus.hpp"
#include "ui/console.hpp"
#include "os/reg_off.hpp"
#include "os/dism_mgr.hpp"
#include "os/unattend.hpp"
#include "bcd/bcd_mgr.hpp"
#include "disk/disk_mgr.hpp"
#include "vhdx/vhdx_mgr.hpp"
#include "core/guards.hpp"
#include "core/utils.hpp"

#include <vector>
#include <string>
#include <filesystem>
#include <algorithm>
#include <cerrno>
#include <cwchar>
#include <cwctype>
#include <cguid.h>

namespace ui {

namespace {

struct CustomizerTarget {
    bool isStandardDrive = false;
    std::wstring displayName;
    std::wstring path;          // Full .vhd/.vhdx path or "<X>:\\"
    wchar_t driveLetter = 0;    // Pre-resolved for mounted standard drives; filled after attach for VHDX/unmounted
    uint32_t diskNumber = UINT32_MAX;
    uint32_t partitionNumber = 0;
    std::wstring volumeDevicePath;
    bool isReadOnly = false;
    bool isBaseWithChildren = false;
    bool isActiveOs = false;
    bool isBitLockerLocked = false;
    std::wstring badge;
    Color badgeColor = Color::GREEN;
    std::wstring detailLine1;
    std::wstring detailLine2;
};

wchar_t getRunningSystemDriveLetter() {
    wchar_t winDirBuf[MAX_PATH] = {};
    if (GetWindowsDirectoryW(winDirBuf, MAX_PATH) > 0 && core::isAsciiDriveLetter(winDirBuf[0])) {
        return static_cast<wchar_t>(towupper(static_cast<wint_t>(winDirBuf[0])));
    }
    return 0;
}

bool tryBuildTargetFromUserInput(const std::wstring& rawInput,
                                 CustomizerTarget& outTarget,
                                 std::wstring& outErrMsg)
{
    outErrMsg.clear();
    std::wstring clean = core::normalizeDriveRootInput(core::stripQuotesAndTrim(rawInput));
    if (clean.empty()) {
        return false;
    }

    std::error_code ec;
    if (std::filesystem::is_regular_file(clean, ec) && !ec) {
        if (core::hasExtensionIgnoreCase(clean, L".vhd") ||
            core::hasExtensionIgnoreCase(clean, L".vhdx")) {
            outTarget = CustomizerTarget{};
            outTarget.isStandardDrive = false;
            outTarget.path = clean;
            outTarget.displayName = std::filesystem::path(clean).filename().wstring();
            return true;
        }
        outErrMsg = L"Selected file is not a .vhd or .vhdx virtual disk:\n" + clean;
        return false;
    }

    if (core::hasExtensionIgnoreCase(clean, L".vhd") ||
        core::hasExtensionIgnoreCase(clean, L".vhdx")) {
        outErrMsg = L"Virtual disk file does not exist:\n" + clean;
        return false;
    }

    // Support offline standard Windows drive/folder paths ("D:", "D:\", or "D:\Windows")
    if (clean.size() >= 2 && core::isAsciiDriveLetter(clean[0]) && clean[1] == L':') {
        wchar_t drv = static_cast<wchar_t>(towupper(static_cast<wint_t>(clean[0])));
        wchar_t runDrv = getRunningSystemDriveLetter();
        if (runDrv != 0 && drv == runDrv) {
            outErrMsg = L"Cannot modify the currently running Windows OS (" + std::wstring(1, drv) +
                        L":\\Windows) in Offline Settings.\n"
                        L"Choose a different offline Windows partition (e.g. D:\\) or a virtual disk (.vhdx).";
            return false;
        }
        std::wstring drvRoot = std::wstring(1, drv) + L":\\";
        std::wstring sysHive = drvRoot + L"Windows\\System32\\config\\SYSTEM";
        if (std::filesystem::exists(sysHive, ec) && !ec) {
            outTarget = CustomizerTarget{};
            outTarget.isStandardDrive = true;
            outTarget.driveLetter = drv;
            outTarget.path = drvRoot + L"Windows";
            outTarget.displayName = L"Windows Drive (" + drvRoot + L"Windows)";
            return true;
        }
        if (core::isBitLockerProtected(drvRoot)) {
            outErrMsg = disk::isManageBdeAvailable()
                ? (L"Drive " + drvRoot + L" appears BitLocker-encrypted/locked.\nUnlock it first in [5] Drive Setup (or via manage-bde -unlock), then press [F5].")
                : (L"Drive " + drvRoot + L" appears BitLocker-locked, and manage-bde.exe is not present in this WinPE image.");
            return false;
        }
        outErrMsg = L"No offline Windows installation found at " + drvRoot +
                    L"Windows\\System32\\config\\SYSTEM.";
        return false;
    }

    outErrMsg = L"Path does not exist or is neither a .vhd/.vhdx virtual disk nor an offline Windows drive:\n" + clean;
    return false;
}

std::vector<CustomizerTarget> collectCustomizerTargets(std::vector<std::shared_ptr<vhdx::VhdxNode>>& outVhdxFlat) {
    std::vector<CustomizerTarget> targets;

    // 1. Offline non-running standard Windows installations (fixed/USB partitions, including unmounted WinPE automount-off)
    auto stdInstalls = disk::scanForWindowsInstallations();
    for (const auto& inst : stdInstalls) {
        if (inst.isCurrentRunning || inst.isWinPE) {
            continue;
        }
        const bool isMounted = core::isAsciiDriveLetter(inst.driveLetter);
        const bool canTempMount = (!isMounted &&
                                   ((inst.diskNumber != UINT32_MAX && inst.partitionNumber > 0) ||
                                    !inst.volumeDevicePath.empty()));
        if (!isMounted && !canTempMount) {
            continue;
        }
        CustomizerTarget t;
        t.isStandardDrive = true;
        t.diskNumber = inst.diskNumber;
        t.partitionNumber = inst.partitionNumber;
        t.volumeDevicePath = inst.volumeDevicePath;
        if (isMounted) {
            std::error_code ecHive;
            std::wstring sysHive = std::wstring(1, inst.driveLetter) + L":\\Windows\\System32\\config\\SYSTEM";
            if (!std::filesystem::exists(sysHive, ecHive) || ecHive) {
                continue;
            }
            t.driveLetter = static_cast<wchar_t>(towupper(static_cast<wint_t>(inst.driveLetter)));
            t.path = inst.systemRoot;
            t.displayName = inst.osName + L" [" + std::wstring(1, t.driveLetter) + L":\\Windows]";
            t.badge = L"Std Drive";
            t.badgeColor = Color::CYAN;
            t.detailLine1 = L"Standard Windows Partition: " + inst.systemRoot;
            t.detailLine2 = L"Press [Enter] to inject drivers, set unattend OOBE, or configure offline settings directly.";
        } else {
            t.driveLetter = 0;
            t.path = inst.volumeDevicePath;
            std::wstring locTag = (inst.diskNumber != UINT32_MAX && inst.partitionNumber > 0)
                ? (L"Disk " + std::to_wstring(inst.diskNumber) + L" Part " + std::to_wstring(inst.partitionNumber))
                : L"Unmounted Volume";
            t.displayName = inst.osName + L" [" + locTag + L" - Unmounted]";
            t.badge = L"Unmounted";
            t.badgeColor = Color::YELLOW;
            t.detailLine1 = L"Unmounted Offline Partition (" + locTag + L"): " + inst.systemRoot;
            t.detailLine2 = L"Press [Enter] to mount temporarily, inspect, and customize offline Windows safely.";
        }
        targets.push_back(std::move(t));
    }

    // 2. Discovered virtual disks (.vhd / .vhdx)
    auto roots = vhdx::VhdxManager::instance().scanAndBuildTree();
    outVhdxFlat.clear();
    vhdx::VhdxManager::instance().flattenNodes(roots, outVhdxFlat);
    for (const auto& n : outVhdxFlat) {
        CustomizerTarget t;
        t.isStandardDrive = false;
        t.path = n->fullPath;
        t.displayName = n->fileName + L" (" + n->getTypeString() + L", " +
                        n->getFormattedPhysicalSize() + L" / " + n->getFormattedVirtualSize() + L")";
        t.isReadOnly = n->isReadOnly;
        t.isBaseWithChildren = (n->isReadOnly && !n->children.empty());
        t.isActiveOs = (n->linkStatus == vhdx::LinkStatus::ACTIVE_BOOT_OS);
        if (t.isActiveOs) {
            t.badge = L"Active OS";
            t.badgeColor = Color::CYAN;
        } else if (t.isReadOnly) {
            t.badge = L"Read-Only";
            t.badgeColor = Color::YELLOW;
        } else {
            t.badge = L"VHD Writable";
            t.badgeColor = Color::GREEN;
        }
        t.detailLine1 = L"Virtual Disk Location: " + n->fullPath;
        t.detailLine2 = t.isBaseWithChildren
            ? L"Base Image with linked sandboxes: open in View-Only mode to inspect safely, or select a Sandbox Copy."
            : L"Press [Enter] to mount this virtual disk and choose View-Only or Allow-Changes mode.";
        targets.push_back(std::move(t));
    }

    // 3. BitLocker-locked volumes (common for TPM-protected Win10/11 OS drives in WinPE)
    for (const auto& dk : disk::enumerateDisks()) {
        for (const auto& pt : dk.partitions) {
            if (pt.fsSig != core::FilesystemSignature::BITLOCKER) continue;
            if (pt.currentDriveLetter != 0 && pt.currentDriveLetter == getRunningSystemDriveLetter()) continue;
            CustomizerTarget t;
            t.isStandardDrive = true;
            t.isBitLockerLocked = true;
            t.diskNumber = dk.diskNumber;
            t.partitionNumber = pt.partitionNumber;
            t.driveLetter = pt.currentDriveLetter;
            t.volumeDevicePath = pt.volumeDevicePath;
            t.path = pt.currentDriveLetter
                ? (std::wstring(1, pt.currentDriveLetter) + L":\\")
                : (!pt.volumeDevicePath.empty() ? pt.volumeDevicePath : (L"Disk " + std::to_wstring(dk.diskNumber) + L" Part " + std::to_wstring(pt.partitionNumber)));
            t.displayName = L"Locked BitLocker Volume (Disk " + std::to_wstring(dk.diskNumber) +
                            L" Part " + std::to_wstring(pt.partitionNumber) +
                            (pt.currentDriveLetter ? (L", " + std::wstring(1, pt.currentDriveLetter) + L":") : L"") +
                            L", " + core::formatBytes(pt.partitionLength) + L")";
            t.badge = L"BitLocker";
            t.badgeColor = Color::YELLOW;
            t.detailLine1 = L"Encrypted Windows volume locked inside WinPE (" + dk.model + L").";
            t.detailLine2 = disk::isManageBdeAvailable()
                ? L"Press [Enter] to unlock with your 48-digit BitLocker recovery password and rescan for Windows."
                : L"manage-bde.exe is absent in this stripped WinPE image; BitLocker unlock is unavailable here.";
            targets.push_back(std::move(t));
        }
    }

    return targets;
}

} // namespace

void runOfflineCustomizerMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, const std::wstring& bcdTarget) {
    int w = getConsoleWidth();
    int h = getConsoleHeight();

    // Discover offline standard Windows drives & virtual disks so user can pick [1-9] or type a custom path
    std::vector<std::shared_ptr<vhdx::VhdxNode>> flat;
    std::vector<CustomizerTarget> targets = collectCustomizerTargets(flat);

    CustomizerTarget selectedTarget;
    bool haveTarget = false;
    auto promptCustomTargetPath = [&](const std::wstring& initialDefault) -> bool {
        for (;;) {
            drawScreenFrame(envBadge, bcdTarget,
                            L"Open Virtual Disk or Windows Drive (Press [Esc] to cancel)",
                            L" Enter .vhd/.vhdx path or offline Windows drive (e.g. D:\\)   |   [Esc] Cancel");
            moveCursor(5, 4);
            bool pCancelled = false;
            std::wstring entered = inputString(L"Target (.vhd/.vhdx or Drive like D:\\): ", 260, initialDefault, &pCancelled);
            if (pCancelled || core::trim(entered).empty()) return false;
            std::wstring parseErr;
            if (tryBuildTargetFromUserInput(entered, selectedTarget, parseErr)) {
                return true;
            }
            showModalMessage(L"Invalid Target Path", parseErr, Color::YELLOW);
        }
    };

    if (targets.empty()) {
        if (!promptCustomTargetPath(L"")) return;
        haveTarget = true;
    } else {
        std::vector<HelpEntry> pickerHelp = {
            {
                L"[Enter / 1-9] Select Windows Drive or Virtual Disk",
                L"Opens an offline standard Windows partition (e.g. D:\\Windows) or a .vhd / .vhdx virtual disk.\n"
                L"Next, you will choose View-Only (safe) or Allow-Changes mode.",
                L"No changes are made while browsing or selecting a target.",
                Color::CYAN,
                Color::GREEN
            },
            {
                L"[C] Open Custom Path",
                L"Type or paste a path to any .vhd/.vhdx file OR an offline Windows drive letter (e.g. D:\\ or E:\\Windows).",
                L"Currently running Windows drives (C:\\ or WinPE X:\\) are protected from offline edits.",
                Color::GREEN,
                Color::GREEN
            }
        };

        int selDisk = 0;
        bool picking = true;
        while (picking) {
            w = getConsoleWidth();
            h = getConsoleHeight();
            drawScreenFrame(envBadge, bcdTarget,
                            L"Customize Offline Windows - Select Drive or Virtual Disk ([1-9] or Arrows):");

            std::vector<MenuItem> diskMenu;
            diskMenu.reserve(targets.size());
            for (const auto& t : targets) {
                diskMenu.push_back({ t.displayName, t.badge, t.badgeColor });
            }

            selDisk = std::clamp<int>(selDisk, 0, static_cast<int>(diskMenu.size()) - 1);
            int maxMenuH = (h >= 19) ? (std::max)(2, h - 13) : (std::max)(2, h - 7);
            int menuRows = drawMenu(diskMenu, selDisk, 5, 4, maxMenuH, true);
            if (h >= 19 && selDisk >= 0 && selDisk < static_cast<int>(targets.size())) {
                const auto& curT = targets[static_cast<size_t>(selDisk)];
                int panelRow = 5 + menuRows + 1;
                drawActionInfoPanel(panelRow, w, h - panelRow - 1,
                                    curT.isStandardDrive ? curT.path : std::filesystem::path(curT.path).filename().wstring(),
                                    curT.detailLine1,
                                    curT.detailLine2,
                                    curT.isBaseWithChildren ? Color::YELLOW : Color::GREEN);
            }
            drawFooterTiers(h - 1, w, {
                L" [\x2191\x2193] Move   [Enter/1-9] Open   [C] Custom Path   [F5] Refresh   [H] Help   [+/-] Font   [Esc] Back",
                L" [\x2191\x2193] Move  [Enter] Open  [C] Custom  [F5]  [H]elp  [+/-]  [Esc] Back"
            });

            auto ev = readKey();
            if (handleFontResizeKey(ev)) continue;
            if (ev.key == Key::ESCAPE || ev.key == Key::CHAR_Q) {
                return;
            } else if (ev.key == Key::UP || ev.key == Key::CHAR_K) {
                selDisk = (selDisk - 1 + static_cast<int>(diskMenu.size())) % static_cast<int>(diskMenu.size());
            } else if (ev.key == Key::DOWN || ev.key == Key::CHAR_J) {
                selDisk = (selDisk + 1) % static_cast<int>(diskMenu.size());
            } else if (ev.key == Key::HOME) {
                selDisk = 0;
            } else if (ev.key == Key::END) {
                selDisk = static_cast<int>(diskMenu.size()) - 1;
            } else if (ev.key == Key::PAGE_UP) {
                selDisk = (std::max)(0, selDisk - 5);
            } else if (ev.key == Key::PAGE_DOWN) {
                selDisk = (std::min)(static_cast<int>(diskMenu.size()) - 1, selDisk + 5);
            } else if (ev.key == Key::F5) {
                targets = collectCustomizerTargets(flat);
                if (targets.empty()) {
                    if (!promptCustomTargetPath(L"")) return;
                    haveTarget = true;
                    picking = false;
                }
            } else if (ev.key == Key::CHAR_H || ev.ch == L'?') {
                showHelpModal(L"Customize Offline Windows - Target Picker Help", pickerHelp);
            } else if (ev.key == Key::ENTER || (ev.ch >= L'1' && ev.ch <= L'9')) {
                int pickIdx = (ev.key == Key::ENTER) ? selDisk : (ev.ch - L'1');
                if (pickIdx >= 0 && pickIdx < static_cast<int>(targets.size())) {
                    const auto& picked = targets[static_cast<size_t>(pickIdx)];
                    if (picked.isBitLockerLocked) {
                        if (!disk::isManageBdeAvailable()) {
                            showModalMessage(L"BitLocker Tool Missing",
                                             L"manage-bde.exe is not present in this stripped WinPE environment.\n"
                                             L"Use a full WinPE/WinRE with SecureStartup support to unlock BitLocker volumes.",
                                             Color::YELLOW);
                            continue;
                        }
                        drawScreenFrame(envBadge, bcdTarget, L"Unlock BitLocker Volume (Press [Esc] to cancel)",
                                        L" Enter 48-digit BitLocker recovery key   |   [Esc] Cancel", false);
                        moveCursor(6, 4);
                        bool blCancelled = false;
                        std::wstring recKey = inputString(L"48-digit Recovery Password: ", 64, L"", &blCancelled);
                        if (!blCancelled && !recKey.empty()) {
                            if (!disk::isValidBitLockerRecoveryPassword(recKey)) {
                                showModalMessage(L"Invalid Recovery Key", L"Please enter a valid 48-digit BitLocker recovery password.", Color::YELLOW);
                            } else {
                                wchar_t unlockedLtr = 0;
                                std::wstring blErr;
                                if (disk::unlockBitLockerPartition(picked.diskNumber, picked.partitionNumber,
                                                                   picked.driveLetter, picked.volumeDevicePath,
                                                                   recKey, &unlockedLtr, &blErr)) {
                                    showModalMessage(L"Volume Unlocked",
                                                     L"BitLocker volume unlocked! Rescanning for offline Windows...", Color::GREEN);
                                    targets = collectCustomizerTargets(flat);
                                } else {
                                    showModalMessage(L"Unlock Failed",
                                                     blErr.empty() ? L"Could not unlock BitLocker volume." : blErr, Color::RED);
                                }
                            }
                        }
                        continue;
                    }
                    selectedTarget = picked;
                    haveTarget = true;
                    picking = false;
                }
            } else if (ev.ch == L'c' || ev.ch == L'C') {
                if (promptCustomTargetPath(targets[static_cast<size_t>(selDisk)].path)) {
                    haveTarget = true;
                    picking = false;
                }
            }
        }
    }
    if (!haveTarget) return;

    const bool isStdDrive = selectedTarget.isStandardDrive;
    std::wstring vhdPath = selectedTarget.path;
    std::vector<std::shared_ptr<vhdx::VhdxNode>> dependentChildren;
    bool isParent = false;
    int childCount = 0;

    if (!isStdDrive) {
        std::error_code ecExists;
        if (!std::filesystem::is_regular_file(vhdPath, ecExists) || ecExists) {
            showModalMessage(L"Error", L"Virtual disk file does not exist or is not a regular file:\n" + vhdPath, Color::RED);
            return;
        }

        // Check if this VHDX is a base parent for active differencing sandboxes (path-resolved + sibling-safe).
        std::vector<std::wstring> customSearchDirs;
        std::wstring targetDir = std::filesystem::path(vhdPath).parent_path().wstring();
        if (!targetDir.empty()) {
            customSearchDirs.push_back(targetDir);
        }
        auto relRoots = vhdx::VhdxManager::instance().scanAndBuildTree(customSearchDirs);
        flat.clear();
        vhdx::VhdxManager::instance().flattenNodes(relRoots, flat);

        std::error_code ecNorm;
        std::wstring lowerVhd = core::canonicalizeExistingPathLower(vhdPath);

        vhdx::VhdxNode targetInfo;
        bool hasTargetInfo = vhdx::VhdxManager::instance().queryVhdxInfo(vhdPath, targetInfo);

        for (const auto& node : flat) {
            if (node->type != vhdx::VhdxType::DIFFERENCING) continue;
            std::wstring np;
            if (!node->parentPath.empty()) {
                std::filesystem::path pObj(node->parentPath);
                if (!pObj.is_absolute()) {
                    pObj = std::filesystem::path(node->fullPath).parent_path() / pObj;
                }
                std::error_code ecP;
                np = (std::filesystem::exists(pObj, ecP) && !ecP)
                    ? core::canonicalizeExistingPathLower(pObj.wstring())
                    : core::normalizePathLower(pObj.wstring());
            }

            if (!np.empty() && np == lowerVhd) {
                dependentChildren.push_back(node);
                continue;
            }
            bool pointsElsewhere = (!np.empty() && std::filesystem::exists(np, ecNorm) && !ecNorm);
            bool sameSiblingChain = (hasTargetInfo && targetInfo.type == vhdx::VhdxType::DIFFERENCING &&
                                     !IsEqualGUID(targetInfo.parentUniqueId, GUID_NULL) &&
                                     IsEqualGUID(node->parentUniqueId, targetInfo.parentUniqueId));
            if (!pointsElsewhere && !sameSiblingChain && hasTargetInfo &&
                !IsEqualGUID(targetInfo.uniqueId, GUID_NULL) &&
                !IsEqualGUID(node->parentUniqueId, GUID_NULL) &&
                IsEqualGUID(targetInfo.uniqueId, node->parentUniqueId)) {
                dependentChildren.push_back(node);
            }
        }

        isParent = !dependentChildren.empty() || vhdx::VhdxManager::instance().hasLocalChildren(vhdPath);
        childCount = !dependentChildren.empty() ? static_cast<int>(dependentChildren.size()) : (isParent ? 1 : 0);
    }

    // Prompt user to select Access Mode: Read-Only vs Read-Write
    AccessMode accessMode = promptAccessMode(vhdPath, isParent, childCount, isStdDrive);
    if (accessMode == AccessMode::CANCEL) {
        return;
    }
    bool readOnlyMode = (accessMode == AccessMode::READ_ONLY);

    // If opening a VHDX base in Read-Write mode with active children, confirm first
    if (!isStdDrive && !readOnlyMode && isParent) {
        std::wstring warnMsg = !dependentChildren.empty()
            ? (L"WARNING: This VHDX is a Parent for " + std::to_wstring(dependentChildren.size()) +
               L" differencing sandbox(es):\n")
            : L"WARNING: Local differencing sandbox(es) depend on this parent VHDX:\n";
        for (const auto& ch : dependentChildren) {
            warnMsg += L"  - " + ch->fileName + L"\n";
        }
        warnMsg += L"\nModifying a Base Image directly alters shared disk sectors\n"
                   L"and can break its linked Sandbox Copies so they fail to start unless reset.\n\n"
                   L"Do you still want to open this Base Image with changes allowed?";
        if (!confirmAction(warnMsg)) {
            return;
        }
    }

    disk::EspMountGuard stdMountGuard;
    core::VirtualDiskGuard vhdGuard;
    wchar_t vhdDrive = 0;
    bool hibernatedForcedRo = false;

    if (isStdDrive) {
        if (selectedTarget.driveLetter != 0) {
            wchar_t runDrv = getRunningSystemDriveLetter();
            if (runDrv != 0 && selectedTarget.driveLetter == runDrv) {
                showModalMessage(L"Safety Block",
                                 L"Cannot customize the active running Windows OS (" + std::wstring(1, runDrv) + L":\\Windows) offline.",
                                 Color::RED);
                return;
            }
            vhdDrive = selectedTarget.driveLetter;
        } else {
            drawScreenFrame(envBadge, bcdTarget, L"Mounting Offline Windows Partition...",
                            L" Assigning temporary drive letter...");
            moveCursor(5, 4);
            writePadded(L"Temporarily mounting offline Windows volume...", (std::max)(3, w - 6), Color::YELLOW);
            vhdDrive = stdMountGuard.mountOrReuse(selectedTarget.diskNumber,
                                                  selectedTarget.partitionNumber,
                                                  0,
                                                  selectedTarget.volumeDevicePath);
            if (vhdDrive == 0) {
                showModalMessage(L"Mount Failed",
                                 L"Could not assign a temporary drive letter to the selected unmounted Windows partition.",
                                 Color::RED);
                return;
            }
        }
    } else {
        w = getConsoleWidth();
        h = getConsoleHeight();
        drawScreenFrame(envBadge, bcdTarget, L"Opening Virtual Disk...",
                        readOnlyMode ? L" Opening virtual disk (View-Only)..."
                                     : L" Verifying virtual disk state before mounting Read-Write...");
        moveCursor(5, 4);
        writePadded(readOnlyMode ? L"Opening virtual disk in Safe View-Only mode..."
                                 : L"Checking virtual disk hibernation / BitLocker state in View-Only mode first...",
                    (std::max)(3, w - 6), Color::YELLOW);

        // Always probe VHDX Read-Only first so a hibernated/BitLocker/non-Windows VHDX is NEVER touched Read-Write
        std::wstring attachErr;
        vhdDrive = vhdx::VhdxManager::instance().attachVhdx(vhdPath, true, vhdGuard, &attachErr);
        if (vhdDrive == 0) {
            showModalMessage(L"Error",
                             attachErr.empty() ? L"Could not mount virtual disk or locate its drive letter." : attachErr,
                             Color::RED);
            return;
        }
    }

    // Validate Windows presence & hibernation BEFORE any Read-Write attach
    std::wstring sysHivePath = std::wstring(1, vhdDrive) + L":\\Windows\\System32\\config\\SYSTEM";
    std::error_code ecHive;
    if (!std::filesystem::exists(sysHivePath, ecHive) || ecHive) {
        std::wstring rootProbe = std::wstring(1, vhdDrive) + L":\\";
        if (!isStdDrive && core::isBitLockerProtected(rootProbe)) {
            showModalMessage(L"BitLocker-Locked Virtual Disk",
                             L"The mounted partition (" + rootProbe + L") is locked by BitLocker.\n"
                             L"Unlock it in [5] Drive Partition & UEFI Boot Setup or Windows Explorer before opening in [3].",
                             Color::YELLOW);
        } else {
            showModalMessage(L"Not a Windows Installation",
                             L"The selected " + std::wstring(isStdDrive ? L"drive" : L"virtual disk") +
                             L" does not contain an installed copy of Windows.\n"
                             L"Missing Windows settings folder inside " + std::wstring(1, vhdDrive) + L":\\Windows\n\n"
                             L"Install Windows first using [2] Install Windows from ISO.",
                             Color::YELLOW);
        }
        if (!isStdDrive) vhdGuard.detach();
        return;
    }

    {
        std::wstring hibReason;
        if (!readOnlyMode && regoff::isVolumeHibernatedOrSuspended(vhdDrive, &hibReason)) {
            readOnlyMode = true;
            hibernatedForcedRo = true;
            showModalMessage(L"Hibernated / Fast-Startup Volume (Switched to View-Only)",
                             hibReason +
                             L"\n\nSwitching this session to Safe View-Only Mode to prevent NTFS/hive corruption.\n"
                             L"To edit settings safely, boot into that Windows OS and run 'shutdown /s /t 0' (or disable Fast Startup).",
                             Color::YELLOW);
        }
    }

    if (!isStdDrive && !readOnlyMode) {
        vhdGuard.detach();
        moveCursor(5, 4);
        writePadded(L"Opening virtual disk and loading Windows settings...", (std::max)(3, w - 6), Color::YELLOW);
        std::wstring rwErr;
        vhdDrive = vhdx::VhdxManager::instance().attachVhdx(vhdPath, false, vhdGuard, &rwErr);
        if (vhdDrive == 0) {
            showModalMessage(L"Error",
                             rwErr.empty() ? L"Could not re-mount virtual disk for writing." : rwErr,
                             Color::RED);
            return;
        }
    }

    struct TempStdFlushGuard {
        wchar_t drv = 0;
        ~TempStdFlushGuard() {
            if (drv != 0) disk::flushVolumeWriteCache(drv);
        }
    } stdFlushGuard{ (!readOnlyMode && !hibernatedForcedRo && isStdDrive) ? vhdDrive : static_cast<wchar_t>(0) };

    auto& patcher = regoff::OfflineRegistryPatcher::instance();
    auto status = patcher.inspectSystem(vhdDrive);
    if (!status.hiveLoaded) {
        showModalMessage(L"Settings Load Failed",
                         L"Found a Windows folder, but its offline settings file could not be opened.\n"
                         L"Make sure vhdbootmgr is running as Administrator and the target volume is unlocked (not BitLocker-locked) or damaged.",
                         Color::RED);
        if (!isStdDrive) vhdGuard.detach();
        return;
    }

    const std::wstring targetNoun = isStdDrive ? L"Windows drive" : L"virtual disk";
    const std::wstring targetLabel = isStdDrive
        ? (std::wstring(1, vhdDrive) + L":\\Windows")
        : std::filesystem::path(vhdPath).filename().wstring();

    const std::vector<MenuItem> baseOptions = {
        { L"Windows To Go Portable Mode (USB vs Updates)", L"[CAUTION]",   Color::YELLOW },
        { L"Enable USB & External NVMe Boot Support",    L"[SAFE]",      Color::GREEN },
        { L"Disable Fast Startup (Safer Virtual Disk)",  L"[SAFE]",      Color::GREEN },
        { L"Change Offline PC Name",                     L"[SAFE]",      Color::CYAN },
        { L"Install Drivers from Folder or .inf File",   L"[CAUTION]",   Color::YELLOW },
        { L"Copy Drivers from This PC",                  L"[CAUTION]",   Color::YELLOW },
        { L"Automated First-Time Setup (Local Admin)",   L"[CAUTION]",   Color::YELLOW },
        { L"Skip Windows 11 Hardware & Account Checks",  L"[CAUTION]",   Color::YELLOW },
        { L"Advanced: Edit Offline Windows Registry",    L"[HIGH RISK]", Color::RED }
    };

    const std::vector<HelpEntry> baseHelp = {
        {
            L"[1] Windows To Go Portable Mode [CAUTION]",
            L"Turns Portable USB Mode On/Off via SYSTEM\\CurrentControlSet\\Control\\PortableOperatingSystem.",
            L"Keys: SYSTEM\\ControlSet*\\Control\\PortableOperatingSystem (0/1). Note: ON blocks major Windows 10 feature updates.",
            Color::YELLOW,
            Color::YELLOW
        },
        {
            L"[2] Enable USB & External NVMe Boot Support [SAFE]",
            L"Loads USB/NVMe/SATA boot drivers early (SYSTEM\\HardwareConfig\\BootDriverFlags = 0x14, or Win7 USB services).",
            L"Keys: SYSTEM\\HardwareConfig\\*\\BootDriverFlags = 0x14 (non-destructive; preserves Windows Updates).",
            Color::GREEN,
            Color::GREEN
        },
        {
            L"[3] Disable Fast Startup (Safer Virtual Disk) [SAFE]",
            L"Turns off Fast Startup and Hybrid Sleep so Windows shuts down cleanly every time.",
            L"Keys: SYSTEM\\ControlSet*\\Control\\Session Manager\\Power\\HiberbootEnabled=0 & Power\\HibernateEnabled=0.",
            Color::GREEN,
            Color::GREEN
        },
        {
            L"[4] Change Offline PC Name [SAFE]",
            L"Sets the NetBIOS/TCP computer name inside the offline SYSTEM hive.",
            L"Keys: Control\\ComputerName\\*\\ComputerName & Services\\Tcpip\\Parameters\\Hostname / NV Hostname.",
            Color::CYAN,
            Color::GREEN
        },
        {
            L"[5] Install Drivers from Folder (.inf) [CAUTION]",
            L"Injects hardware driver packages (.inf/.sys) offline via DISM /Add-Driver into \\Windows\\System32\\DriverStore.",
            L"Verify target OS architecture matches driver package; modifies DriverStore, SYSTEM services, and SOFTWARE DriverDatabase.",
            Color::YELLOW,
            Color::YELLOW
        },
        {
            L"[6] Copy Drivers from This PC [CAUTION]",
            L"Exports third-party host drivers via DISM /Online /Export-Driver and injects them into this offline Windows.",
            L"Modifies offline DriverStore, SYSTEM services, and SOFTWARE DriverDatabase. Only compatible with matching OS architecture/hardware.",
            Color::YELLOW,
            Color::YELLOW
        },
        {
            L"[7] Automated First-Time Setup (Local Admin) [CAUTION]",
            L"Creates \\Windows\\Panther\\unattend.xml to set up a local Admin account and optional OOBE Microsoft Account bypass.",
            L"File: <Drive>:\\Windows\\Panther\\unattend.xml (overwrites any existing unattend.xml on target).",
            Color::YELLOW,
            Color::YELLOW
        },
        {
            L"[8] Skip Windows 11 Hardware & Account Checks [CAUTION]",
            L"Version-gated bypasses: LabConfig/MoSetup (Win11), PreventDeviceEncryption, & OOBE BypassNRO/HideOnlineAccountScreens. Advisory: Win11 24H2+ (26100+) still requires CPU POPCNT & SSE4.2.",
            L"Keys: SYSTEM\\Setup\\LabConfig & MoSetup, Control\\BitLocker\\PreventDeviceEncryption, SOFTWARE\\...\\OOBE (Blocked on Win7/8).",
            Color::YELLOW,
            Color::YELLOW
        },
        {
            L"[9] Advanced: Edit Offline Windows Registry [HIGH RISK]",
            L"Writes any custom 32-bit DWORD or String (SZ) value directly into offline SYSTEM or SOFTWARE hives.",
            L"HIGH RISK: Direct hive write to SYSTEM or SOFTWARE; invalid boot-critical values can prevent Windows startup.",
            Color::RED,
            Color::RED
        }
    };

    regoff::SessionHiveSnapshot sessionSnapshot;
    struct SessionSnapshotCleanup {
        regoff::SessionHiveSnapshot& snap;
        void cleanup() noexcept {
            if (snap.active && !snap.backupDir.empty()) {
                try {
                    std::lock_guard<std::mutex> tlk(core::EmergencyRegistry::instance().teardownMutex());
                    std::error_code ecClean;
                    std::filesystem::remove_all(snap.backupDir, ecClean);
                    auto parent = std::filesystem::path(snap.backupDir).parent_path();
                    if (core::equalsIgnoreCase(parent.filename().wstring(), L"$vhdbootmgr_snapshot$") &&
                        std::filesystem::is_empty(parent, ecClean)) {
                        std::filesystem::remove(parent, ecClean);
                    }
                    core::EmergencyRegistry::instance().unregister(snap.backupDir);
                } catch (...) {}
                snap.active = false;
                snap.backupDir.clear();
            }
        }
        ~SessionSnapshotCleanup() { cleanup(); }
    } sessionSnapCleanup{ sessionSnapshot };

    auto ensureSessionSnapshot = [&]() -> bool {
        if (readOnlyMode) {
            return false;
        }
        std::wstring hibReason;
        if (regoff::isVolumeHibernatedOrSuspended(vhdDrive, &hibReason)) {
            readOnlyMode = true;
            showModalMessage(L"Blocked — Hibernated Volume", hibReason, Color::RED);
            return false;
        }
        if (sessionSnapshot.active) {
            return true;
        }
        std::wstring snapErr;
        if (patcher.createSessionSnapshot(vhdDrive, bcd::BcdManager::getBackupsDirectory(), sessionSnapshot, &snapErr)) {
            return true;
        }
        return confirmAction(
            L"Could not create automatic pre-edit hive snapshot:\n" +
            (snapErr.empty() ? L"Unknown error." : snapErr) +
            L"\n\nContinue WITHOUT session undo protection?",
            L"Continue Anyway", L"Abort");
    };

    int selectedOpt = 0;
    bool inCustomizer = true;
    while (inCustomizer) {
        std::vector<MenuItem> options = baseOptions;
        std::vector<HelpEntry> custHelp = baseHelp;
        if (!readOnlyMode && sessionSnapshot.active) {
            options.push_back({ L"[U] Revert All Changes from This Session", L"Undo", Color::YELLOW });
            custHelp.push_back({
                L"[U] Revert All Changes from This Session [UNDO]",
                L"Unloads active temporary hives and restores SYSTEM, SOFTWARE, and unattend.xml from the pre-edit session snapshot.",
                L"Snapshot dir: " + sessionSnapshot.backupDir + L" (reverts registry & unattend.xml; staged DriverStore files become unreferenced).",
                Color::YELLOW,
                Color::CYAN
            });
        }
        if (selectedOpt >= static_cast<int>(options.size())) {
            selectedOpt = static_cast<int>(options.size()) - 1;
        }

        w = getConsoleWidth();
        h = getConsoleHeight();
        std::wstring modeBadge = readOnlyMode
            ? L" [View Only - Safe]"
            : (sessionSnapshot.active ? L" [Changes Allowed | Undo Ready]" : L" [Changes Allowed]");
        drawScreenFrame(envBadge, bcdTarget,
                        L"Offline OS: " + targetLabel + L" (" + std::wstring(1, vhdDrive) + L":)" + modeBadge);

        int infoY = 5;
        int maxInfoEndY = (std::max)(5, h - 5);
        int infoWrapMax = (h >= 30) ? 2 : 1;
        int infoW = (std::max)(6, w - 10);
        bool narrowSummary = (w < 98);

        // Compact 2-line OS & status summary so all [1-9] options fit simultaneously on 80x25 screens
        if (infoY < maxInfoEndY) {
            std::wstring osLabel = L"Windows";
            switch (regoff::classifyTargetOs(status.osMajorVersion, status.osMinorVersion, status.osBuildNumber)) {
            case regoff::TargetOsGeneration::WINDOWS_7:
                osLabel = L"Windows 7";
                break;
            case regoff::TargetOsGeneration::WINDOWS_8:
                osLabel = L"Windows 8 / 8.1";
                break;
            case regoff::TargetOsGeneration::WINDOWS_10:
                osLabel = L"Windows 10";
                break;
            case regoff::TargetOsGeneration::WINDOWS_11_21H2_23H2:
            case regoff::TargetOsGeneration::WINDOWS_11_24H2_PLUS:
                osLabel = (status.osMajorVersion >= 11) ? L"Newer Windows" : L"Windows 11";
                break;
            default:
                break;
            }
            if (status.osBuildNumber > 0) {
                osLabel += narrowSummary
                    ? (L" (" + std::to_wstring(status.osBuildNumber) + L")")
                    : (L" (Build " + std::to_wstring(status.osBuildNumber) + L")");
            }
            if (!status.osArchitecture.empty()) {
                osLabel += L" " + status.osArchitecture;
            }
            std::wstring cn = status.computerName.empty() ? L"Default" : status.computerName;
            std::wstring line1 = narrowSummary
                ? (L"OS: " + osLabel + L" | Name: " + cn + L" | W11 Bypass: " +
                   std::wstring(status.labConfigPresent ? L"On" : L"Off"))
                : (L"System: " + osLabel + L"  |  PC Name: " + cn +
                   L"  |  Win11 Bypasses: " + std::wstring(status.labConfigPresent ? L"Applied" : L"None"));
            infoY += drawWrappedText(infoY, 6, infoW, (std::min)(infoWrapMax, maxInfoEndY - infoY), line1, Color::CYAN, 4);
        }

        if (infoY < maxInfoEndY) {
            std::wstring wtgStr = narrowSummary
                ? (status.portableOsEnabled ? L"On" : L"Off")
                : (status.portableOsEnabled ? L"On (Blocks Win10 Updates)" : L"Off (Updates OK)");
            std::wstring usbStr = status.bootDriverFlagsSet ? (narrowSummary ? L"On" : L"Enabled") : (narrowSummary ? L"Off" : L"Not Set");
            std::wstring fastStr = status.fastStartupDisabled ? (narrowSummary ? L"Off" : L"Off (Safe)") : (narrowSummary ? L"On" : L"On (Risk)");
            std::wstring line2 = narrowSummary
                ? (L"Portable USB: " + wtgStr + L" | USB/NVMe Boot: " + usbStr + L" | FastBoot: " + fastStr)
                : (L"Portable USB: " + wtgStr + L"  |  USB/NVMe Boot: " + usbStr + L"  |  Fast Startup: " + fastStr);
            Color line2Col = (status.fastStartupDisabled && status.bootDriverFlagsSet && !status.portableOsEnabled)
                                 ? Color::GREEN
                                 : Color::YELLOW;
            infoY += drawWrappedText(infoY, 6, infoW, (std::min)(infoWrapMax, maxInfoEndY - infoY), line2, line2Col, 4);
        }

        int menuStartRow = (std::min)(infoY + 1, (std::max)(5, h - 3));
        int panelReserve = (h >= 24) ? 6 : 0;
        int availAfterMenu = (std::max)(1, h - menuStartRow - panelReserve - 1);
        int maxMenuRows = (std::max)(1, (std::min)(static_cast<int>(options.size()), availAfterMenu));
        int menuRows = drawMenu(options, selectedOpt, menuStartRow, 4, maxMenuRows, true);
        int panelStartRow = menuStartRow + menuRows + 1;
        int promptAnchorRow = (std::min)(panelStartRow, (std::max)(5, h - 3));

        if (panelReserve > 0 && selectedOpt >= 0 && selectedOpt < static_cast<int>(custHelp.size())) {
            if (readOnlyMode) {
                drawActionInfoPanel(panelStartRow, w, h - panelStartRow - 1,
                                    custHelp[static_cast<size_t>(selectedOpt)].keyAction + L" [View Only]",
                                    custHelp[static_cast<size_t>(selectedOpt)].description,
                                    L"View-Only mode active: no changes can be saved. Re-open with Allow Changes to apply.",
                                    Color::CYAN);
            } else {
                drawActionInfoPanel(panelStartRow, w, h - panelStartRow - 1,
                                    custHelp[static_cast<size_t>(selectedOpt)].keyAction,
                                    custHelp[static_cast<size_t>(selectedOpt)].description,
                                    custHelp[static_cast<size_t>(selectedOpt)].sideEffect,
                                    custHelp[static_cast<size_t>(selectedOpt)].sideEffectColor);
            }
        }
        if (readOnlyMode) {
            drawFooterTiers(h - 1, w, {
                isStdDrive
                    ? L" [\x2191\x2193] Move   [H] Help   [+/-] Text Size   [Esc] Return (View Only — No edits)"
                    : L" [\x2191\x2193] Move   [H] Help   [+/-] Text Size   [Esc] Return (View Only — Sandboxes protected)",
                L" [\x2191\x2193] Move  [H]elp  [+/-] Font  [Esc] Return (View Only)"
            });
        } else if (sessionSnapshot.active) {
            drawFooterTiers(h - 1, w, {
                L" [\x2191\x2193] Move   [Enter/1-9] Apply   [U] Undo Session Changes   [H] Help   [+/-] Text Size   [Esc] Return",
                L" [\x2191\x2193] Move  [Enter/1-9] Apply  [U]ndo Session  [H]elp  [Esc] Return"
            });
        } else {
            drawFooterTiers(h - 1, w, {
                L" [\x2191\x2193] Move   [Enter] Apply   [1-9] Quick Select   [H] Help   [+/-] Text Size   [Esc] Return",
                L" [\x2191\x2193] Move  [Enter] Apply  [1-9] Select  [H]elp  [+/-] Font  [Esc] Return"
            });
        }

        auto runSessionRevert = [&]() {
            if (!sessionSnapshot.active) {
                showModalMessage(L"Nothing to Revert", L"No changes have been applied in this session yet.", Color::CYAN);
                return;
            }
            if (!confirmAction(
                    L"Revert all offline registry hives (SYSTEM & SOFTWARE) and unattend.xml\n"
                    L"to the exact pre-edit state saved at the start of this session?\n\n"
                    L"Snapshot: " + sessionSnapshot.backupDir + L"\n"
                    L"(Note: if drivers were injected via DISM, their unreferenced files remain in DriverStore.)",
                    L"Revert Session", L"Cancel")) {
                return;
            }
            std::wstring revErr;
            if (patcher.restoreSessionSnapshot(vhdDrive, sessionSnapshot, &revErr)) {
                {
                    std::lock_guard<std::mutex> tlk(core::EmergencyRegistry::instance().teardownMutex());
                    std::error_code ecClean;
                    std::filesystem::path snapP(sessionSnapshot.backupDir);
                    std::filesystem::remove_all(snapP, ecClean);
                    core::EmergencyRegistry::instance().unregister(sessionSnapshot.backupDir);
                    if (!snapP.parent_path().empty() &&
                        core::equalsIgnoreCase(snapP.parent_path().filename().wstring(), L"$vhdbootmgr_snapshot$")) {
                        std::filesystem::remove(snapP.parent_path(), ecClean);
                    }
                }
                sessionSnapshot = regoff::SessionHiveSnapshot{};
                status = patcher.inspectSystem(vhdDrive);
                showModalMessage(L"Session Reverted",
                                 L"Offline SYSTEM, SOFTWARE, and unattend.xml were restored to their pre-session snapshot.",
                                 Color::GREEN);
            } else {
                showModalMessage(L"Revert Failed",
                                 revErr.empty() ? L"Could not restore session hives. See vhdbootmgr.log." : revErr,
                                 Color::RED);
            }
        };

        auto executeAction = [&](int actionIdx) {
            if (readOnlyMode) {
                showModalMessage(L"View-Only Mode Active",
                                 L"This " + targetNoun + L" was opened in Safe View-Only mode.\n"
                                 L"Changes are disabled.\n\n"
                                 L"Return and re-open with Allow Changes mode to edit settings or install drivers.",
                                 Color::YELLOW);
                return;
            }
            if (actionIdx == 9) {
                runSessionRevert();
                return;
            }
            int waitRow = (std::min)(promptAnchorRow, (std::max)(5, h - 5));
            auto makeDismProg = [&](const std::wstring& barLabel,
                                    const std::wstring& activeMsg,
                                    const std::wstring& doneMsg) {
                return [waitRow, barLabel, activeMsg, doneMsg](double pct, const std::wstring& msg) {
                    const int curH = getConsoleHeight();
                    const int progRow = (std::min)(waitRow + 1, (std::max)(4, curH - 4));
                    std::wstring statusText = msg;
                    if (dism::DismManager::parseProgressPercent(msg) >= 0.0) {
                        statusText = (pct >= 1.0) ? doneMsg : activeMsg;
                    }
                    renderProgressStatus(progRow, progRow + 1, barLabel, pct, statusText);
                };
            };
            clearArea((actionIdx == 4 || actionIdx == 5) ? waitRow : promptAnchorRow, h - 2);
            if (actionIdx == 0) {
                bool newState = !status.portableOsEnabled;
                std::wstring wtgConfirm = newState
                    ? L"Enable Windows To Go Portable Mode (PortableOperatingSystem = 1)?\n\n"
                      L"Key: SYSTEM\\ControlSet*\\Control\\PortableOperatingSystem = 1\n"
                      L"WARNING: When enabled, Windows Update blocks major feature upgrades."
                    : L"Disable Windows To Go Portable Mode (PortableOperatingSystem = 0)?\n\n"
                      L"Key: SYSTEM\\ControlSet*\\Control\\PortableOperatingSystem = 0\n"
                      L"Restores standard Windows Update behavior.";
                if (!confirmAction(wtgConfirm)) return;
                if (!ensureSessionSnapshot()) return;
                if (patcher.setPortableOperatingSystem(vhdDrive, newState)) {
                    status = patcher.inspectSystem(vhdDrive);
                    std::wstring msg = newState
                        ? L"Portable USB Mode turned ON.\nNote: Windows Update blocks major feature upgrades while enabled."
                        : L"Portable USB Mode turned OFF (Normal mode).\nWindows Update is now enabled normally.";
                    showModalMessage(L"Updated", msg, Color::GREEN);
                } else {
                    showModalMessage(L"Error", L"Could not update Portable USB Mode setting. See vhdbootmgr.log.", Color::RED);
                }
            } else if (actionIdx == 1) {
                bool isWin7 = (status.osMajorVersion == 6 && status.osMinorVersion == 1);
                if (!confirmAction(isWin7
                        ? L"Enable Windows 7 USB/VHD boot drivers (Start=0 on USB storage services & PollBootPartitionTimeout=30000)?"
                        : L"Enable Smart Dual-Mode USB/NVMe boot support?\n\nKey: SYSTEM\\HardwareConfig\\*\\BootDriverFlags = 0x14")) {
                    return;
                }
                if (!ensureSessionSnapshot()) return;
                bool ok = isWin7
                    ? patcher.enableWindows7UsbVhdBoot(vhdDrive)
                    : patcher.enableSmartDualModeUsbBoot(vhdDrive);
                if (ok) {
                    status = patcher.inspectSystem(vhdDrive);
                    showModalMessage(L"Success",
                                     isWin7
                                         ? L"Windows 7 USB boot drivers and storage polling timeout enabled!"
                                         : L"USB and external NVMe/SATA boot drivers enabled!",
                                     Color::GREEN);
                } else {
                    showModalMessage(L"Error", L"Could not update boot driver settings. See vhdbootmgr.log.", Color::RED);
                }
            } else if (actionIdx == 2) {
                if (!confirmAction(L"Disable Fast Startup & Hibernation?\n\n"
                                   L"Keys: Control\\Session Manager\\Power\\HiberbootEnabled = 0 & Power\\HibernateEnabled = 0")) {
                    return;
                }
                if (!ensureSessionSnapshot()) return;
                if (patcher.disableFastStartup(vhdDrive)) {
                    status = patcher.inspectSystem(vhdDrive);
                    showModalMessage(L"Success", L"Fast Startup and Hybrid Sleep turned off safely!", Color::GREEN);
                } else {
                    showModalMessage(L"Error", L"Could not update Fast Startup settings. See vhdbootmgr.log.", Color::RED);
                }
            } else if (actionIdx == 3) {
                moveCursor((std::min)(promptAnchorRow, h - 3), 4);
                bool cancelled = false;
                std::wstring newName = inputString(L"Enter new PC Name (max 15 letters/numbers/-): ", 32, status.computerName, &cancelled);
                newName = core::stripQuotesAndTrim(newName);
                if (!cancelled && !newName.empty()) {
                    std::wstring sanitized = regoff::sanitizeComputerName(newName);
                    std::wstring confirmMsg = (_wcsicmp(sanitized.c_str(), newName.c_str()) != 0)
                        ? (L"Windows PC names must use uppercase letters, numbers, and hyphens:\n" + sanitized + L"\n\nApply this name to offline SYSTEM hive?")
                        : (L"Set offline PC Name to '" + sanitized + L"'?\n\nKeys: Control\\ComputerName & Services\\Tcpip\\Parameters");
                    if (!confirmAction(confirmMsg)) {
                        return;
                    }
                    if (!ensureSessionSnapshot()) return;
                    if (patcher.setComputerName(vhdDrive, sanitized)) {
                        status = patcher.inspectSystem(vhdDrive);
                        showModalMessage(L"Success", L"PC Name updated to: " + status.computerName, Color::GREEN);
                    } else {
                        showModalMessage(L"Error", L"Could not update PC Name. See vhdbootmgr.log.", Color::RED);
                    }
                }
            } else if (actionIdx == 4) {
                moveCursor((std::min)(promptAnchorRow, h - 3), 4);
                bool cancelled = false;
                std::wstring drvFolder = inputString(L"Enter path to driver folder or .inf file: ", 260, L"", &cancelled);
                if (cancelled) return;
                drvFolder = core::normalizeDriveRootInput(core::stripQuotesAndTrim(drvFolder));
                if (!drvFolder.empty()) {
                    std::wstring targetArchNote = status.osArchitecture.empty() ? L"target OS" : status.osArchitecture;
                    if (!confirmAction(L"Inject drivers from:\n  " + drvFolder +
                                       L"\ninto offline " + targetNoun + L" (" + std::wstring(1, vhdDrive) + L":)?\n\n"
                                       L"WARNING: Ensure driver packages match target architecture (" + targetArchNote +
                                       L") and avoid unsigned/incompatible drivers.")) {
                        return;
                    }
                    if (!ensureSessionSnapshot()) return;
                    int barW = (std::max)(3, w - 8);
                    moveCursor(waitRow, 4);
                    writePadded(L"Injecting offline drivers via DISM... please wait.", barW, Color::YELLOW);
                    auto onDrvProgress = makeDismProg(
                        L"DISM Add-Driver:",
                        L"Installing drivers into " + targetNoun + L"... please wait.",
                        L"Finalizing driver installation...");
                    std::wstring drvErr;
                    if (dism::DismManager::instance().addDrivers(vhdDrive, drvFolder, true, onDrvProgress, &drvErr)) {
                        showModalMessage(L"Success", L"Drivers injected cleanly into offline " + targetNoun + L" (" + std::wstring(1, vhdDrive) + L":)!", Color::GREEN);
                    } else {
                        showModalMessage(L"Error",
                                         drvErr.empty() ? L"DISM driver injection failed or reported errors. See vhdbootmgr.log." : drvErr,
                                         Color::RED);
                    }
                }
            } else if (actionIdx == 5) {
                std::wstring osArch = core::normalizeArchToken(status.osArchitecture);

                disk::EspMountGuard offlineSrcGuard;
                wchar_t offlineHarvestDrive = 0;
                std::wstring sourceDescLabel;
                std::wstring srcArch = core::normalizeArchToken(core::getHostArchitecture());

                if (sysInfo.isWinPE) {
                    auto allWin = disk::scanForWindowsInstallations();
                    std::vector<disk::DiscoveredWindowsInstall> offlineSources;
                    wchar_t upTarget = static_cast<wchar_t>(towupper(static_cast<wint_t>(vhdDrive)));
                    for (const auto& inst : allWin) {
                        if (inst.isWinPE) continue;
                        if (inst.driveLetter != 0 &&
                            static_cast<wchar_t>(towupper(static_cast<wint_t>(inst.driveLetter))) == upTarget) {
                            continue;
                        }
                        offlineSources.push_back(inst);
                    }
                    if (offlineSources.empty()) {
                        showModalMessage(L"No Offline Windows OS Found",
                                         L"No other Windows installation was found on local drives to harvest drivers from.\n"
                                         L"Use [5] Install Drivers from Folder (.inf) instead.",
                                         Color::YELLOW);
                        return;
                    }
                    size_t chosenSrc = 0;
                    if (offlineSources.size() > 1) {
                        MenuPickerConfig srcCfg;
                        srcCfg.envBadge = envBadge;
                        srcCfg.bcdTarget = bcdTarget;
                        srcCfg.subTitle = L"Select Windows OS Partition to Harvest Drivers From:";
                        srcCfg.maxRowsWithoutPanelOffset = 7;
                        srcCfg.footerTiers = {
                            L" [\x2191\x2193] Move   [Enter/1-9] Select Source OS   [Esc] Cancel",
                            L" [Enter/1-9] Select  [Esc] Cancel"
                        };
                        for (const auto& inst : offlineSources) {
                            std::wstring loc = inst.driveLetter != 0
                                ? (std::wstring(1, inst.driveLetter) + L":")
                                : (L"Disk " + std::to_wstring(inst.diskNumber) + L" Part " + std::to_wstring(inst.partitionNumber));
                            srcCfg.items.push_back({ { inst.formatRichDisplay(), loc, Color::CYAN }, L"", L"", L"", Color::CYAN });
                        }
                        int picked = runMenuPicker(srcCfg);
                        if (picked < 0) return;
                        chosenSrc = static_cast<size_t>(picked);
                    }
                    const auto& srcInst = offlineSources[chosenSrc];
                    offlineHarvestDrive = (srcInst.driveLetter != 0)
                        ? srcInst.driveLetter
                        : offlineSrcGuard.mountOrReuse(srcInst.diskNumber, srcInst.partitionNumber, 0, srcInst.volumeDevicePath);
                    if (offlineHarvestDrive == 0) {
                        showModalMessage(L"Mount Error",
                                         L"Could not assign a temporary drive letter to inspect the source Windows partition.",
                                         Color::RED);
                        return;
                    }
                    if (static_cast<wchar_t>(towupper(static_cast<wint_t>(offlineHarvestDrive))) == upTarget) {
                        showModalMessage(L"Same Volume", L"Cannot harvest drivers from the same Windows partition being customized.", Color::YELLOW);
                        return;
                    }
                    sourceDescLabel = L"offline Windows (" + std::wstring(1, offlineHarvestDrive) + L": " + srcInst.formatRichDisplay() + L")";
                    auto srcStatus = patcher.inspectSystem(offlineHarvestDrive);
                    if (!srcStatus.osArchitecture.empty()) {
                        srcArch = core::normalizeArchToken(srcStatus.osArchitecture);
                    }
                } else {
                    sourceDescLabel = L"this host PC";
                }

                if (!srcArch.empty() && !osArch.empty() && srcArch != osArch) {
                    showModalMessage(L"Architecture Mismatch",
                                     L"Source Windows runs '" + srcArch + L"', whereas the offline Windows installation is '" + osArch +
                                     L"'.\nCross-architecture driver harvesting is blocked to prevent incompatible driver injection.",
                                     Color::RED);
                    return;
                }
                if (!confirmAction(L"Export non-Microsoft drivers from " + sourceDescLabel +
                                   L" (" + (srcArch.empty() ? L"matching" : srcArch) +
                                   L") and inject them into offline " + targetNoun + L" (" +
                                   std::wstring(1, vhdDrive) + L":)?\n\n"
                                   L"WARNING: Only do this for the same PC model/architecture; unsigned or mismatched drivers can affect boot stability.")) {
                    return;
                }
                if (offlineHarvestDrive != 0) {
                    std::wstring srcHibErr;
                    if (regoff::isVolumeHibernatedOrSuspended(offlineHarvestDrive, &srcHibErr)) {
                        offlineSrcGuard.unmount();
                        showModalMessage(L"Hibernated Source Blocked",
                                         srcHibErr + L"\n\nCannot export drivers offline from a hibernated / Fast-Startup volume.",
                                         Color::RED);
                        return;
                    }
                }
                wchar_t preferredStageDrv = 0;
                if (!isStdDrive && !core::inspectAttachedVhdVolume(vhdDrive).isDynamicOrDiff) {
                    preferredStageDrv = vhdDrive;
                }
                std::vector<wchar_t> excludedHarvestDrvs;
                if (!isStdDrive && core::inspectAttachedVhdVolume(vhdDrive).isDynamicOrDiff) {
                    excludedHarvestDrvs.push_back(vhdDrive);
                }
                if (offlineHarvestDrive != 0) {
                    excludedHarvestDrvs.push_back(offlineHarvestDrive);
                }
                std::wstring harvestDir = dism::DismManager::selectDriverHarvestStagingDir(
                    preferredStageDrv, {}, excludedHarvestDrvs);
                if (harvestDir.empty()) {
                    offlineSrcGuard.unmount();
                    showModalMessage(L"No Safe Staging Drive",
                                     L"Could not find a writable off-RAMDisk volume (excluding Dynamic/Differencing VHDX and source partition) with >= 256 MB free.",
                                     Color::RED);
                    return;
                }
                if (!ensureSessionSnapshot()) {
                    offlineSrcGuard.unmount();
                    return;
                }
                struct HarvestDirGuard {
                    std::wstring path;
                    explicit HarvestDirGuard(std::wstring p) : path(std::move(p)) {
                        if (!path.empty()) {
                            core::EmergencyRegistry::instance().registerMount(
                                { core::MountRecord::Type::TEMP_DIR, path, INVALID_HANDLE_VALUE, L"", 0, 0, L"" });
                        }
                    }
                    ~HarvestDirGuard() {
                        if (!path.empty()) {
                            try {
                                std::lock_guard<std::mutex> tlk(core::EmergencyRegistry::instance().teardownMutex());
                                std::error_code ec;
                                std::filesystem::remove_all(path, ec);
                                core::EmergencyRegistry::instance().unregister(path);
                            } catch (...) {}
                        }
                    }
                } harvestGuard(harvestDir);
                {
                    std::error_code ecPre;
                    std::filesystem::remove_all(harvestDir, ecPre);
                }
                int barW = (std::max)(3, w - 8);
                auto makeHarvestProg = [&](const std::wstring& barLbl) {
                    return makeDismProg(barLbl, L"Processing drivers... please wait.", L"Finalizing driver operation...");
                };
                moveCursor(waitRow, 4);
                writePadded(L"Exporting non-Microsoft drivers via DISM... please wait.", barW, Color::YELLOW);
                std::wstring expErr;
                bool expOk = sysInfo.isWinPE
                    ? dism::DismManager::instance().exportOfflineDrivers(offlineHarvestDrive, harvestDir, makeHarvestProg(L"DISM Export:"), &expErr)
                    : dism::DismManager::instance().exportHostDrivers(harvestDir, makeHarvestProg(L"DISM Export:"), &expErr);
                offlineSrcGuard.unmount();
                if (expOk) {
                    moveCursor(waitRow, 4);
                    writePadded(L"Injecting harvested drivers into " + targetNoun + L"... please wait.", barW, Color::YELLOW);
                    std::wstring addErr;
                    bool addOk = dism::DismManager::instance().addDrivers(vhdDrive, harvestDir, true, makeHarvestProg(L"DISM Inject:"), &addErr);
                    if (addOk) {
                        showModalMessage(L"Success", L"Harvested drivers and injected into offline " + targetNoun + L"!", Color::GREEN);
                    } else {
                        showModalMessage(L"Warning",
                                         L"Drivers exported, but DISM injection returned errors (some unsigned/inbox drivers may have been skipped)." +
                                         (addErr.empty() ? L"" : (L"\n" + addErr)),
                                         Color::YELLOW);
                    }
                } else {
                    showModalMessage(L"Error", expErr.empty() ? L"Failed to harvest drivers. See vhdbootmgr.log." : expErr, Color::RED);
                }
            } else if (actionIdx == 6) {
                auto gen = regoff::classifyTargetOs(status.osMajorVersion, status.osMinorVersion, status.osBuildNumber);
                bool detectedWin7 = (gen == regoff::TargetOsGeneration::WINDOWS_7);
                bool detectedWin11 = (gen == regoff::TargetOsGeneration::WINDOWS_11_21H2_23H2 ||
                                      gen == regoff::TargetOsGeneration::WINDOWS_11_24H2_PLUS);
                bool is24H2Plus = (gen == regoff::TargetOsGeneration::WINDOWS_11_24H2_PLUS);
                std::wstring existingUnattend = std::wstring(1, vhdDrive) + L":\\Windows\\Panther\\unattend.xml";
                bool unattendExists = (GetFileAttributesW(existingUnattend.c_str()) != INVALID_FILE_ATTRIBUTES);
                std::wstring overwriteWarn = unattendExists
                    ? (L"\n\nWARNING: Existing file found at:\n  " + existingUnattend + L"\nIt will be OVERWRITTEN.")
                    : L"\n\nTarget file: \\Windows\\Panther\\unattend.xml";
                bool bypassNro = false;
                bool minimal24H2 = false;
                if (detectedWin7) {
                    if (!confirmAction(L"Detected offline Windows 7.\n"
                                       L"Save automated first-time setup file (creates local Admin account)?" + overwriteWarn)) {
                        return;
                    }
                } else if (is24H2Plus) {
                    if (!confirmAction(L"Save automated setup unattend.xml (Windows 11 24H2+ detected)?" + overwriteWarn)) {
                        return;
                    }
                    bypassNro = true;
                    minimal24H2 = confirmAction(
                        L"Windows 11 24H2+ (Build " + std::to_wstring(status.osBuildNumber) +
                        L") blocks legacy bypassnro.cmd during OOBE.\n\nChoose OOBE provisioning mode:",
                        L"Minimal OOBE (Local Admin)", L"Full Auto-Logon Admin");
                } else {
                    if (!confirmAction(L"Save automated first-time setup file (creates local Admin account)?" + overwriteWarn)) {
                        return;
                    }
                    std::wstring oobePrompt = detectedWin11
                        ? L"Allow creating a local account on Windows 11 without Microsoft Account sign-in?"
                        : L"Allow bypassing online Microsoft Account requirement during first-time setup (BypassNRO)?";
                    bypassNro = confirmAction(
                        oobePrompt,
                        L"Local Account", L"Standard Setup");
                }
                if (!ensureSessionSnapshot()) return;
                unattend::UnattendOptions uopt;
                uopt.architecture = status.osArchitecture.empty() ? core::getHostArchitecture() : status.osArchitecture;
                uopt.bypassNro = detectedWin7 ? false : bypassNro;
                uopt.isWindows11 = detectedWin7 ? false : (detectedWin11 || bypassNro);
                uopt.omitNetworkLocation = !detectedWin7;
                if (minimal24H2) {
                    uopt.minimalOobeLocalAccountOnly = true;
                    uopt.autoLogon = false;
                    uopt.hideEula = false;
                    uopt.hidePrivacyScreens = false;
                    uopt.hideWirelessSetup = false;
                }
                if (unattend::UnattendGenerator::injectIntoVhd(vhdDrive, uopt)) {
                    showModalMessage(L"Success", L"Automated setup settings saved cleanly!", Color::GREEN);
                } else {
                    showModalMessage(L"Error", L"Could not save setup settings. See vhdbootmgr.log.", Color::RED);
                }
            } else if (actionIdx == 7) {
                auto gen = regoff::classifyTargetOs(status.osMajorVersion, status.osMinorVersion, status.osBuildNumber);
                if (gen == regoff::TargetOsGeneration::UNKNOWN) {
                    showModalMessage(L"Blocked by OS Version Guardrail",
                                     L"Could not determine target Windows version from offline SOFTWARE hive or ntoskrnl.exe.\n"
                                     L"Refusing to apply version-gated Windows 11 bypasses safely.",
                                     Color::YELLOW);
                    return;
                }
                if (gen == regoff::TargetOsGeneration::WINDOWS_7 || gen == regoff::TargetOsGeneration::WINDOWS_8) {
                    showModalMessage(L"Blocked by OS Version Guardrail",
                                     L"Target OS is Windows 7 / 8.x (NT " +
                                     std::to_wstring(status.osMajorVersion) + L"." + std::to_wstring(status.osMinorVersion) +
                                     L").\nLabConfig, MoSetup, BypassNRO, and modern Device Encryption do not apply and were safely blocked.",
                                     Color::YELLOW);
                    return;
                }
                std::wstring bypassConfirm = (gen == regoff::TargetOsGeneration::WINDOWS_10)
                    ? L"Target OS is Windows 10 (Build " + std::to_wstring(status.osBuildNumber) +
                      L").\n\nWin11 LabConfig & MoSetup will be skipped; apply:\n"
                      L"- BitLocker\\PreventDeviceEncryption = 1\n"
                      L"- OOBE\\HideOnlineAccountScreens = 1\n\nProceed?"
                    : L"Apply Windows 11 hardware & OOBE bypasses?\n\n"
                      L"- SYSTEM\\Setup\\LabConfig (TPM, Secure Boot, RAM, CPU, Storage, Disk)\n"
                      L"- SYSTEM\\Setup\\MoSetup\\AllowUpgradesWithUnsupportedTPMOrCPU = 1\n"
                      L"- Control\\BitLocker\\PreventDeviceEncryption = 1\n"
                      L"- SOFTWARE\\...\\OOBE (BypassNRO & HideOnlineAccountScreens)\n\n"
                      L"Advisory: LabConfig bypasses setup checks, while Win11 24H2+ (Build 26100+) still requires hardware POPCNT & SSE4.2 CPU instructions at the kernel level.";
                if (!confirmAction(bypassConfirm)) return;
                if (!ensureSessionSnapshot()) return;
                regoff::BypassApplyReport rep;
                if (patcher.injectWindows11HardwareBypasses(vhdDrive, &rep)) {
                    status = patcher.inspectSystem(vhdDrive);
                    showModalMessage(L"Success",
                                     rep.summaryNote.empty()
                                         ? L"Applied version-gated hardware & OOBE bypasses cleanly."
                                         : rep.summaryNote,
                                     Color::GREEN);
                } else {
                    showModalMessage(rep.blocked ? L"Blocked by Version Guardrail" : L"Error",
                                     rep.summaryNote.empty() ? L"Could not apply Windows 11 compatibility settings. See vhdbootmgr.log." : rep.summaryNote,
                                     rep.blocked ? Color::YELLOW : Color::RED);
                }
            } else if (actionIdx == 8) {
                // Custom Registry Key / Value Setter in clean subscreen so large-font inputs never overlap
                drawScreenFrame(envBadge, bcdTarget,
                                L"Advanced: Offline Registry Editor (Press [Esc] to cancel)",
                                L" Enter registry hive, subkey path, value name, type, and data   |   [Esc] Cancel",
                                false);
                bool cancelled = false;

                int lastFormRow = 3;
                auto clampFormRow = [&](int idealRow) -> int {
                    int maxR = (std::max)(4, h - 2);
                    int curR = (lastFormRow >= 5) ? getCursorRow(lastFormRow) : 3;
                    int r = (idealRow <= 5) ? (std::min)(idealRow, maxR)
                                            : std::clamp<int>((std::max)(idealRow, curR + 2), 4, maxR);
                    clearArea(r, h - 2);
                    lastFormRow = r;
                    return r;
                };

                moveCursor(clampFormRow(5), 4);
                std::wstring hiveChoice = core::trim(inputString(L"Target Hive ([1] SYSTEM, [2] SOFTWARE): ", 5, L"1", &cancelled));
                if (cancelled) return;
                if (hiveChoice != L"1" && hiveChoice != L"2") {
                    showModalMessage(L"Invalid Hive", L"Enter 1 for SYSTEM or 2 for SOFTWARE.", Color::YELLOW);
                    return;
                }
                bool isSoftware = (hiveChoice == L"2");

                moveCursor(clampFormRow(7), 4);
                std::wstring subkey = core::trim(inputString(L"Subkey (e.g. Setup\\LabConfig or CurrentControlSet\\Control): ", 260, L"", &cancelled));
                if (cancelled || subkey.empty()) return;

                moveCursor(clampFormRow(9), 4);
                std::wstring valName = core::trim(inputString(L"Value Name: ", 64, L"", &cancelled));
                if (cancelled || valName.empty()) return;

                moveCursor(clampFormRow(11), 4);
                std::wstring typeChoice = core::trim(inputString(L"Value Type ([1] Number DWORD 32-bit, [2] Text String): ", 5, L"1", &cancelled));
                if (cancelled) return;
                if (typeChoice != L"1" && typeChoice != L"2") {
                    showModalMessage(L"Invalid Type", L"Enter 1 for Number (DWORD) or 2 for Text (String).", Color::YELLOW);
                    return;
                }

                std::wstring normKey = regoff::normalizeOfflineSubkey(subkey, isSoftware, status.activeControlSet);
                std::wstring hiveName = isSoftware ? L"SOFTWARE" : L"SYSTEM";

                if (typeChoice == L"2") {
                    moveCursor(clampFormRow(13), 4);
                    std::wstring strVal = inputString(L"Text Data: ", 256, L"", &cancelled);
                    if (cancelled) return;
                    if (!confirmAction(L"Write Offline Registry String Value?\n\n"
                                       L"Hive     : " + hiveName + L"\n"
                                       L"Subkey   : " + (normKey.empty() ? L"(root)" : normKey) + L"\n"
                                       L"Value    : " + valName + L"\n"
                                       L"Type     : REG_SZ\n"
                                       L"Data     : \"" + strVal + L"\"",
                                       L"Write Value", L"Cancel")) {
                        return;
                    }
                    if (!ensureSessionSnapshot()) return;
                    if (patcher.setStringValue(vhdDrive, isSoftware, subkey, valName, strVal)) {
                        status = patcher.inspectSystem(vhdDrive);
                        showModalMessage(L"Success", L"Registry text value saved!", Color::GREEN);
                    } else {
                        showModalMessage(L"Error", L"Could not save registry value. See vhdbootmgr.log.", Color::RED);
                    }
                } else {
                    moveCursor(clampFormRow(13), 4);
                    std::wstring dwStr = core::trim(inputString(L"Number Data (decimal or 0x hex, e.g. 1 or 0x14): ", 16, L"1", &cancelled));
                    if (cancelled || dwStr.empty()) return;
                    if (dwStr.front() == L'-') {
                        showModalMessage(L"Invalid Number", L"DWORD values are unsigned (0 to 4294967295 / 0xFFFFFFFF).", Color::YELLOW);
                        return;
                    }
                    bool isHex = core::startsWithIgnoreCase(dwStr, L"0x");
                    int base = isHex ? 16 : 10;
                    const wchar_t* parseStart = isHex ? (dwStr.c_str() + 2) : dwStr.c_str();
                    bool validLead = (*parseStart != L'\0') &&
                                     (isHex ? iswxdigit(static_cast<wint_t>(*parseStart)) != 0
                                            : iswdigit(static_cast<wint_t>(*parseStart)) != 0);
                    errno = 0;
                    wchar_t* endPtr = nullptr;
                    unsigned long long parsed = validLead ? std::wcstoull(parseStart, &endPtr, base) : 0ULL;
                    if (!validLead || errno == ERANGE || parsed > 0xFFFFFFFFULL ||
                        endPtr == parseStart || *endPtr != L'\0') {
                        showModalMessage(L"Invalid Number", L"Please enter a valid 32-bit decimal or 0x hex integer (e.g. 10 or 0x14).", Color::YELLOW);
                        return;
                    }
                    uint32_t dwVal = static_cast<uint32_t>(parsed);
                    if (!confirmAction(L"Write Offline Registry DWORD Value?\n\n"
                                       L"Hive     : " + hiveName + L"\n"
                                       L"Subkey   : " + (normKey.empty() ? L"(root)" : normKey) + L"\n"
                                       L"Value    : " + valName + L"\n"
                                       L"Type     : REG_DWORD\n"
                                       L"Data     : " + std::to_wstring(dwVal) + L" (" + dwStr + L")",
                                       L"Write Value", L"Cancel")) {
                        return;
                    }
                    if (!ensureSessionSnapshot()) return;
                    if (patcher.setDwordValue(vhdDrive, isSoftware, subkey, valName, dwVal)) {
                        status = patcher.inspectSystem(vhdDrive);
                        showModalMessage(L"Success", L"Registry DWORD value saved successfully!", Color::GREEN);
                    } else {
                        showModalMessage(L"Error", L"Failed to set registry value. See vhdbootmgr.log.", Color::RED);
                    }
                }
            }
        };

        auto ev = readKey();
        if (ev.key == Key::ESCAPE || ev.key == Key::CHAR_Q) {
            inCustomizer = false;
        } else if (ev.key == Key::UP || ev.key == Key::CHAR_K) {
            selectedOpt = (selectedOpt - 1 + static_cast<int>(options.size())) % static_cast<int>(options.size());
        } else if (ev.key == Key::DOWN || ev.key == Key::CHAR_J) {
            selectedOpt = (selectedOpt + 1) % static_cast<int>(options.size());
        } else if (ev.key == Key::HOME) {
            selectedOpt = 0;
        } else if (ev.key == Key::END) {
            selectedOpt = static_cast<int>(options.size()) - 1;
        } else if (ev.key == Key::PAGE_UP) {
            selectedOpt = (std::max)(0, selectedOpt - 5);
        } else if (ev.key == Key::PAGE_DOWN) {
            selectedOpt = (std::min)(static_cast<int>(options.size()) - 1, selectedOpt + 5);
        } else if (ev.key == Key::ENTER) {
            executeAction(selectedOpt);
        } else if (handleFontResizeKey(ev)) {
            // Redraws cleanly at new font size next iteration
        } else if (ev.key == Key::CHAR_H || ev.ch == L'?') {
            showHelpModal(L"Customize Offline Windows - Options & Help", custHelp);
        } else if ((ev.ch == L'u' || ev.ch == L'U') && !readOnlyMode && sessionSnapshot.active) {
            runSessionRevert();
        } else if (ev.ch >= L'1' && ev.ch <= L'9') {
            int dIdx = ev.ch - L'1';
            if (dIdx < static_cast<int>(baseOptions.size())) {
                selectedOpt = dIdx;
                executeAction(selectedOpt);
            }
        }
    }

    // Clean up temporary session undo snapshot before detaching virtual disk
    sessionSnapCleanup.cleanup();

    if (isStdDrive) {
        return;
    }

    vhdGuard.detach();

    if (!readOnlyMode) {
        // Prompt to reset dependent children FIRST (RW parent modifications alter blocks/metadata
        // that path-only relinking cannot reconcile); relink only if user keeps un-reset children.
        bool needRelink = false;
        if (!dependentChildren.empty()) {
            std::wstring resetPrompt = L"You opened a Base Image with changes allowed that has " +
                                       std::to_wstring(dependentChildren.size()) +
                                       L" linked Sandbox Copy/Copies:\n";
            for (const auto& ch : dependentChildren) {
                resetPrompt += L"  - " + ch->fileName + L"\n";
            }
            resetPrompt += L"\nBecause the Base Image changed, existing Sandbox Copies can fail to boot\n"
                           L"until they are reset to match the updated Base Image.\n\n"
                           L"Reset those Sandbox Copies now?";
            if (confirmAction(resetPrompt)) {
                size_t okCount = 0;
                std::wstring lastResetErr;
                for (const auto& ch : dependentChildren) {
                    std::wstring rErr;
                    if (vhdx::VhdxManager::instance().resetDifferencingChild(ch->fullPath, &rErr)) {
                        ++okCount;
                    } else if (!rErr.empty()) {
                        lastResetErr = rErr;
                        needRelink = true;
                    } else {
                        needRelink = true;
                    }
                }
                if (okCount == dependentChildren.size()) {
                    showModalMessage(L"Sandboxes Reset", L"All Sandbox Copies were reset cleanly to match the updated Base Image!", Color::GREEN);
                } else {
                    showModalMessage(L"Reset Warning",
                                     L"Reset completed for " + std::to_wstring(okCount) + L" of " +
                                     std::to_wstring(dependentChildren.size()) + L" sandbox(es)." +
                                     (lastResetErr.empty() ? L"" : (L"\n" + lastResetErr)),
                                     Color::YELLOW);
                }
            } else {
                needRelink = true;
                showModalMessage(L"Sandbox Warning",
                                 L"Existing Sandbox Copies were left un-reset.\n"
                                 L"If any Sandbox Copy fails to start after updating its Base Image,\n"
                                 L"open [1] Virtual Disk & Sandbox Manager and press [R] Reset on that sandbox.",
                                 Color::YELLOW);
            }
        }
        if (needRelink) {
            std::wstring relinkErr;
            if (!vhdx::VhdxManager::instance().relinkChildrenOfParent(vhdPath, &relinkErr)) {
                showModalMessage(L"Auto-Relink Warning",
                                 L"One or more dependent child sandboxes could not be auto-relinked:\n" + relinkErr,
                                 Color::YELLOW);
            }
        }
    }
}
 
} // namespace ui
