// ============================================================================
// screen_vhdx.cpp — VHDX Tree & Differencing Sandbox Manager Screen
// Part of vhdbootmgr / ui / screens
// ============================================================================

#include "ui/menus.hpp"
#include "ui/console.hpp"
#include "vhdx/vhdx_mgr.hpp"
#include "core/utils.hpp"

#include <vector>
#include <string>
#include <filesystem>
#include <algorithm>

namespace ui {

void runVhdxMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, const std::wstring& bcdTarget) {
    auto& mgr = vhdx::VhdxManager::instance();
    auto roots = mgr.scanAndBuildTree();
    std::vector<std::shared_ptr<vhdx::VhdxNode>> flatList;
    mgr.flattenNodes(roots, flatList);

    int selected = 0;
    int scrollOffset = 0;
    auto refreshTreeKeepSelection = [&](const std::wstring& preferPath) {
        roots = mgr.scanAndBuildTree();
        flatList.clear();
        mgr.flattenNodes(roots, flatList);
        if (!preferPath.empty()) {
            for (size_t k = 0; k < flatList.size(); ++k) {
                if (_wcsicmp(flatList[k]->fullPath.c_str(), preferPath.c_str()) == 0) {
                    selected = static_cast<int>(k);
                    return;
                }
            }
        }
        if (flatList.empty()) {
            selected = 0;
            scrollOffset = 0;
        } else {
            selected = std::clamp<int>(selected, 0, static_cast<int>(flatList.size()) - 1);
        }
    };
    bool inSubmenu = true;

    while (inSubmenu) {
        if (flatList.empty()) {
            selected = 0;
            scrollOffset = 0;
        } else if (selected >= static_cast<int>(flatList.size())) {
            selected = static_cast<int>(flatList.size()) - 1;
        }
        int w = getConsoleWidth();
        int h = getConsoleHeight();

        drawScreenFrame(envBadge, bcdTarget, L"Virtual Disk & Sandbox Manager (Press [H] Help for commands):");

        int listStartRow = 5;
        int panelReserve = (!flatList.empty() && h >= 21) ? 6 : ((!flatList.empty() && h >= 18) ? 3 : 0);
        int maxRows = (std::max)(1, h - 7 - panelReserve);

        if (!flatList.empty()) {
            if (selected < scrollOffset) scrollOffset = selected;
            if (selected >= scrollOffset + maxRows) scrollOffset = selected - maxRows + 1;
            int maxOff = (std::max)(0, static_cast<int>(flatList.size()) - maxRows);
            scrollOffset = std::clamp<int>(scrollOffset, 0, maxOff);
        }

        if (flatList.empty()) {
            int remEmpty1 = (h - 1) - listStartRow;
            if (remEmpty1 > 0) {
                int r = drawWrappedText(listStartRow, 4, (std::max)(3, w - 6), (std::min)(3, remEmpty1),
                                        L"No virtual disks (.vhd or .vhdx) were found in any drive's \\vhd\\ folder.",
                                        Color::YELLOW);
                int nextEmptyRow = listStartRow + r + 1;
                int remEmpty2 = (h - 1) - nextEmptyRow;
                if (remEmpty2 > 0) {
                    drawWrappedText(nextEmptyRow, 4, (std::max)(3, w - 6), (std::min)(3, remEmpty2),
                                    L"Press [C] to create a new virtual disk, or move existing files into a \\vhd\\ folder and press [F5].",
                                    Color::WHITE);
                }
            }
        } else {
            // Render table header and rows sized strictly within console width
            int rowBudget = (std::max)(4, w - 6);
            int contentBudget = (std::max)(1, rowBudget - 2);
            int typeCol = (rowBudget >= 62) ? 15 : ((rowBudget >= 40) ? 7 : ((rowBudget >= 24) ? 5 : ((rowBudget >= 14) ? 4 : 0)));
            int sizeCol = (rowBudget >= 62) ? 18 : ((rowBudget >= 40) ? 13 : ((rowBudget >= 24) ? 7 : 0));
            int statusColMax = (rowBudget >= 62) ? 18 : ((rowBudget >= 40) ? 14 : ((rowBudget >= 24) ? 6 : ((rowBudget >= 14) ? 4 : 0)));
            int nameCol = (contentBudget >= typeCol + sizeCol + statusColMax + 3)
                          ? (std::min)(30, contentBudget - typeCol - sizeCol - statusColMax)
                          : contentBudget;
            int actualStatusBudget = (std::max)(0, contentBudget - nameCol - typeCol - sizeCol);

            moveCursor(4, 4);
            setColor(Color::CYAN);
            auto fitColHdr = [](const std::wstring& s, int colW) {
                int used = 0;
                std::wstring c = clipToDisplayCells(s, (std::max)(1, colW - 1), &used);
                if (used < colW) c.append(static_cast<size_t>(colW - used), L' ');
                return c;
            };
            std::wstring hdr = L"  " + fitColHdr(L"Name", nameCol);
            if (typeCol > 0) hdr += fitColHdr(L"Type", typeCol);
            if (sizeCol > 0) hdr += fitColHdr((sizeCol >= 16) ? L"Size (Used/Max)" : L"Size", sizeCol);
            if (actualStatusBudget >= 2) hdr += L"Status";
            writePadded(hdr, rowBudget);
            resetColor();

            for (int row = 0; row < maxRows; ++row) {
                int i = scrollOffset + row;
                moveCursor(listStartRow + row, 4);
                if (i < static_cast<int>(flatList.size())) {
                    const auto& node = flatList[static_cast<size_t>(i)];

                    if (i == selected) {
                        setColor(Color::CYAN);
                        writeConsole(L"> ");
                    } else {
                        writeConsole(L"  ");
                    }

                    // Tree indent + filename
                    std::wstring indent;
                    const wchar_t* branchStr = isAmbiguousWidthTwo() ? L"`- " : L"\x2514\x2500 ";
                    for (int d = 0; d < node->depth; ++d) {
                        indent += (d == node->depth - 1) ? branchStr : L"   ";
                    }
                    std::wstring nameStr = indent + node->fileName;
                    writePadded(nameStr, nameCol, (i == selected) ? Color::BRIGHT_WHITE : Color::WHITE);

                    // Type
                    if (typeCol > 0) {
                        writePadded(L"[" + node->getTypeString() + L"]", typeCol, Color::DEFAULT);
                    }

                    // Size info
                    if (sizeCol > 0) {
                        std::wstring sz = node->getFormattedPhysicalSize() + L" / " + node->getFormattedVirtualSize();
                        writePadded(sz, sizeCol, Color::WHITE);
                    }

                    // Status + RO clipped within row budget so line never wraps past w - 2
                    int statusLen = 0;
                    if (actualStatusBudget > 0) {
                        std::wstring stText;
                        Color stCol = Color::GREEN;
                        if (node->linkStatus == vhdx::LinkStatus::ACTIVE_BOOT_OS) {
                            stCol = Color::CYAN;
                            stText = L"[ACTIVE OS]";
                        } else if (node->isAttached) {
                            stCol = Color::GREEN;
                            stText = L"[MOUNTED";
                            if (node->attachedDriveLetter != 0) {
                                stText += L" " + std::wstring(1, node->attachedDriveLetter) + L":";
                            }
                            stText += L"]";
                        } else if (node->linkStatus == vhdx::LinkStatus::OK) {
                            stCol = Color::GREEN;
                            stText = L"[OK]";
                        } else {
                            stCol = Color::RED;
                            stText = L"[" + node->getLinkStatusString() + L"]";
                        }
                        stText = clipToDisplayCells(stText, actualStatusBudget, &statusLen);
                        setColor(stCol);
                        writeConsole(stText);

                        if (node->isReadOnly && statusLen + 5 <= actualStatusBudget) {
                            setColor(Color::YELLOW);
                            writeConsole(L" [RO]");
                            statusLen += 5;
                        }
                        resetColor();

                        int remaining = actualStatusBudget - statusLen;
                        if (remaining > 0) {
                            writeConsole(std::wstring(static_cast<size_t>(remaining), L' '));
                        }
                    }
                } else {
                    clearLine(listStartRow + row);
                }
            }

            if (panelReserve > 0 && selected >= 0 && selected < static_cast<int>(flatList.size())) {
                const auto& selNode = flatList[static_cast<size_t>(selected)];
                int detailRow = listStartRow + maxRows + 1;
                if (panelReserve >= 6 && detailRow + 5 <= h - 1) {
                    std::wstring descText = L"File: " + selNode->fullPath;
                    if (!selNode->parentPath.empty()) {
                        descText += L"  |  Base Image: " + selNode->parentPath;
                    }
                    std::wstring impactText;
                    Color impactCol = Color::GREEN;
                    if (selNode->linkStatus == vhdx::LinkStatus::ACTIVE_BOOT_OS) {
                        impactText = L"Active Windows disk: currently booted, so editing/reset/delete are locked for safety.";
                        impactCol = Color::CYAN;
                    } else if (selNode->linkStatus == vhdx::LinkStatus::BROKEN_PARENT) {
                        impactText = L"Missing Base Image: this sandbox copy cannot start until reconnected using [L] Relink.";
                        impactCol = Color::RED;
                    } else if (selNode->linkStatus == vhdx::LinkStatus::ID_MISMATCH) {
                        impactText = L"Outdated Link: the Base Image changed. Press [R] Reset to rebuild a fresh sandbox copy.";
                        impactCol = Color::RED;
                    } else if (selNode->isReadOnly && !selNode->children.empty()) {
                        impactText = L"Protected Base Image (Read-Only): boot one of its Sandbox Copies below instead of this file.";
                        impactCol = Color::YELLOW;
                    } else if (selNode->isReadOnly) {
                        impactText = L"Read-Only Lock Active: Windows cannot boot directly from this file until unlocked with [O] Lock.";
                        impactCol = Color::YELLOW;
                    } else if (selNode->isAttached) {
                        impactText = L"Currently mounted in Windows" +
                                     (selNode->attachedDriveLetter ? (L" (" + std::wstring(1, selNode->attachedDriveLetter) + L":)") : L"") +
                                     L". Press [U] Unmount before booting or deleting.";
                        impactCol = Color::GREEN;
                    } else {
                        impactText = L"Ready. Press [D] Sandbox to test safely, [A] Mount to view files, or [H] Help for options.";
                        impactCol = Color::GREEN;
                    }
                    drawActionInfoPanel(detailRow, w, h - detailRow - 1,
                                        selNode->fileName + L" [" + selNode->getTypeString() + L"]",
                                        descText, impactText, impactCol);
                } else {
                    std::wstring detail = L"Selected: " + selNode->fullPath;
                    if (!selNode->parentPath.empty()) {
                        detail += L"\nBase    : " + selNode->parentPath;
                    }
                    drawWrappedText(listStartRow + maxRows, 4, (std::max)(3, w - 8), panelReserve, detail, Color::CYAN, 10);
                }
            }
        }

        drawFooterTiers(h - 1, w, {
            L" [C]New  [D]Sandbox  [R]Reset  [M]Merge  [E]Expand  [P]Compact  [L]Relink  [A]Mount  [U]Unmount  [O]Lock  [X]Del  [S]Scan  [H]elp  [Esc]",
            L" [C]New [D]Box [R]st [M]rg [E]xp [P]Cmp [L]nk [A]Mnt [U]Ejt [O]Lck [X]Del [S]can [H]elp [Esc]",
            L" [C]New [D]Box [E]xp [P]Cmp [A]Mnt [U]Ejt [O]Lck [S]can [H]elp [Esc]"
        });

        auto ev = readKey();
        auto showVhdxHelp = [&]() {
            std::vector<HelpEntry> vhdxHelp = {
                {
                    L"[C] Create New Virtual Disk",
                    L"Creates a blank Dynamic (~4 MB initial size) or Fixed (full size) virtual hard disk, with optional GPT + NTFS formatting.",
                    L"Creates a new .vhd or .vhdx file on your chosen drive.",
                    Color::GREEN,
                    Color::YELLOW
                },
                {
                    L"[D] Create Sandbox Copy (Differencing)",
                    L"Creates a lightweight Sandbox Copy that records only changes while leaving the Base Image untouched.",
                    L"Automatically locks the Base Image as Read-Only so it cannot be altered accidentally (boot the Sandbox Copy instead of the Base Image).",
                    Color::CYAN,
                    Color::YELLOW
                },
                {
                    L"[R] Reset Sandbox Copy",
                    L"Wipes all changes inside the selected Sandbox Copy and restores it cleanly back to its original Base Image state.",
                    L"Caution: Permanently erases all files and changes saved inside this Sandbox Copy; Base Image stays untouched.",
                    Color::RED,
                    Color::RED
                },
                {
                    L"[M] Save Sandbox Changes into Base (Merge)",
                    L"Commits changes from a Sandbox Copy permanently into its Base Image and creates a clean sandbox.",
                    L"Modifies the Base Image directly (blocked if other sandbox copies share the same base to protect them).",
                    Color::YELLOW,
                    Color::YELLOW
                },
                {
                    L"[E] Expand Virtual Disk Capacity",
                    L"Enlarges the maximum virtual capacity (GB) of a Dynamic or Fixed virtual disk and extends its trailing NTFS volume.",
                    L"Grows virtual disk size cleanly (non-differencing, childless, and unmounted disks only).",
                    Color::CYAN,
                    Color::YELLOW
                },
                {
                    L"[P] Shrink Unused Space (Compact)",
                    L"Reclaims unused space inside a Dynamic or Sandbox virtual disk to reduce its file size on your drive.",
                    L"Rewrites unused blocks in the file; data inside the virtual disk is preserved.",
                    Color::CYAN,
                    Color::YELLOW
                },
                {
                    L"[L] Reconnect to Base Image (Relink)   |   [S] Add Custom Folder",
                    L"[L] Points a Sandbox Copy to its Base Image again if moved or renamed. [S] Adds a custom folder (or unlettered Volume GUID path) to scan.",
                    L"[L] Updates parent link and locks Base Image Read-Only. [S] Scan is read-only.",
                    Color::YELLOW,
                    Color::GREEN
                },
                {
                    L"[A] Mount / [U] Unmount Drive",
                    L"Opens the virtual disk as a Windows drive letter to inspect or copy files, or safely disconnects it.",
                    L"View-Only mount makes no changes. Allow-Changes mount temporarily unlocks Read-Only while connected.",
                    Color::GREEN,
                    Color::YELLOW
                },
                {
                    L"[O] Toggle Read-Only Lock",
                    L"Locks or unlocks Read-Only protection on the selected virtual disk.",
                    L"Windows cannot start directly from a Read-Only virtual disk. Unlocking is blocked while Sandbox Copies depend on the disk.",
                    Color::YELLOW,
                    Color::YELLOW
                },
                {
                    L"[X] Delete Virtual Disk   |   [F5] Refresh",
                    L"[X] Unmounts (if connected) and deletes the selected file. [F5] Rescans all drives.",
                    L"Caution: Permanently deletes the file from disk (can break Sandbox Copies if deleting a Base Image).",
                    Color::RED,
                    Color::RED
                }
            };
            showHelpModal(L"Virtual Disk & Sandbox Manager - Help", vhdxHelp);
        };
        auto runResetSandboxAction = [&]() {
            if (flatList.empty()) return;
            auto target = flatList[static_cast<size_t>(selected)];
            if (target->linkStatus == vhdx::LinkStatus::ACTIVE_BOOT_OS) {
                showModalMessage(L"Blocked", L"Cannot reset the virtual disk that Windows is currently running from.", Color::RED);
                return;
            }
            if (target->type != vhdx::VhdxType::DIFFERENCING) {
                showModalMessage(L"Notice", L"Reset only applies to Differencing Sandbox Copies.", Color::YELLOW);
                return;
            }
            if (!target->children.empty()) {
                showModalMessage(L"Reset Blocked",
                                 L"Other sandbox copies depend on " + target->fileName +
                                 L".\nResetting it would break every sandbox copy below it.", Color::RED);
                return;
            }
            if (confirmAction(L"Reset " + target->fileName + L" back to its clean Base Image?\n\n"
                              L"Warning: Permanently erases all files and changes saved inside this sandbox copy.\n"
                              L"Its Base Image remains untouched.")) {
                drawScreenFrame(envBadge, bcdTarget, L"Resetting Sandbox Copy...",
                                L" Resetting sandbox copy... please wait.", false);
                drawWrappedText(5, 4, (std::max)(3, w - 8), (std::min)(3, (std::max)(1, (h - 1) - 5)),
                                L"Resetting " + target->fileName + L" to clean base state, please wait...", Color::YELLOW);
                std::wstring resetErr;
                if (mgr.resetDifferencingChild(target->fullPath, &resetErr)) {
                    showModalMessage(L"Success", L"Sandbox Copy restored cleanly to its Base Image state!", Color::GREEN);
                } else {
                    showModalMessage(L"Error", resetErr.empty() ? L"Reset failed. Check vhdbootmgr.log." : resetErr, Color::RED);
                }
                refreshTreeKeepSelection(target->fullPath);
            }
        };
        switch (ev.key) {
        case Key::UP: case Key::CHAR_K:
            if (!flatList.empty()) {
                selected = (selected - 1 + static_cast<int>(flatList.size())) % static_cast<int>(flatList.size());
            }
            break;
        case Key::DOWN: case Key::CHAR_J:
            if (!flatList.empty()) {
                selected = (selected + 1) % static_cast<int>(flatList.size());
            }
            break;
        case Key::HOME:
            if (!flatList.empty()) selected = 0;
            break;
        case Key::END:
            if (!flatList.empty()) selected = static_cast<int>(flatList.size()) - 1;
            break;
        case Key::PAGE_UP:
            if (!flatList.empty()) {
                selected = (std::max)(0, selected - 5);
            }
            break;
        case Key::PAGE_DOWN:
            if (!flatList.empty()) {
                selected = (std::min)(static_cast<int>(flatList.size()) - 1, selected + 5);
            }
            break;
        case Key::ESCAPE: case Key::CHAR_Q:
            inSubmenu = false;
            break;
        case Key::F5: {
            std::wstring prevPath = (!flatList.empty() && selected >= 0 && selected < static_cast<int>(flatList.size()))
                                        ? flatList[static_cast<size_t>(selected)]->fullPath : L"";
            refreshTreeKeepSelection(prevPath);
            break;
        }
        case Key::CHAR_R:
            runResetSandboxAction();
            break;
        case Key::CHAR_H:
            showVhdxHelp();
            break;
        case Key::ZOOM_IN:
        case Key::ZOOM_OUT:
        case Key::OTHER:
            if (handleFontResizeKey(ev)) {
                break;
            }
            if (ev.ch == L'?') {
                showVhdxHelp();
            } else if (ev.ch == L'c' || ev.ch == L'C') {
                // Create Standalone VHDX Form
                drawScreenFrame(envBadge, bcdTarget,
                                L"Create New Standalone VHDX (Press [Esc] anytime to cancel)",
                                L" Enter path/name/size   |   [Esc] Cancel", false);

                // Auto-detect convenient default folder: first fixed/removable drive with \vhd, else C:\vhd
                std::wstring defaultFolder = core::findDefaultVhdFolder();

                bool cancelled = false;
                auto formRow = [&](int ideal) {
                    int curR = getCursorRow(ideal - 2);
                    int r = (ideal == 5) ? (std::min)(ideal, (std::max)(4, h - 2))
                                         : std::clamp<int>((std::max)(ideal, curR + 2), 4, (std::max)(4, h - 2));
                    clearArea(r, h - 2);
                    return r;
                };

                moveCursor(formRow(5), 4);
                std::wstring folder = inputString(L"Target Folder (e.g. C:\\vhd, D:\\vhd): ", 260, defaultFolder, &cancelled);
                if (cancelled) break;
                auto normalizeVolGuidRoot = [](std::wstring& p) {
                    if (core::startsWithIgnoreCase(p, L"\\\\?\\Volume{")) {
                        auto braceEnd = p.find(L'}');
                        if (braceEnd != std::wstring::npos && p.size() == braceEnd + 1) {
                            p += L'\\';
                        }
                    }
                };
                folder = stripFolderTrailingSlashes(core::normalizeDriveRootInput(core::stripQuotesAndTrim(folder)));
                if (folder.empty()) break;
                normalizeVolGuidRoot(folder);

                // If user entered a full file path (ending in .vhdx or .vhd), parse out directory & filename
                std::wstring defaultDiskName = L"win11.vhdx";
                std::filesystem::path folderPath(folder);
                std::wstring ext = folderPath.extension().wstring();
                if (core::equalsIgnoreCase(ext, L".vhdx") || core::equalsIgnoreCase(ext, L".vhd")) {
                    defaultDiskName = folderPath.filename().wstring();
                    folder = stripFolderTrailingSlashes(core::normalizeDriveRootInput(folderPath.parent_path().wstring()));
                    normalizeVolGuidRoot(folder);
                    if (folder.empty()) folder = defaultFolder;
                }
                if (core::startsWithIgnoreCase(folder, L"\\\\?\\Volume{") && folder.find(L'}') == std::wstring::npos) {
                    showModalMessage(L"Invalid Folder", L"Malformed volume GUID path. Expected \\\\?\\Volume{GUID}\\\\", Color::YELLOW);
                    break;
                }
                if (isNetworkOrUncPath(folder)) {
                    showModalMessage(L"Unsupported Network Path", L"Native virtual disks require a local NTFS drive (network/UNC paths are unsupported).", Color::YELLOW);
                    break;
                }
                {
                    std::filesystem::path dirChk(folder);
                    if (!dirChk.has_root_name() || !dirChk.has_root_directory()) {
                        std::error_code ecAbs;
                        auto absDir = std::filesystem::absolute(dirChk, ecAbs);
                        if (ecAbs || !absDir.is_absolute()) {
                            showModalMessage(L"Invalid Folder", L"Enter a valid drive-rooted folder (e.g. C:\\vhd).", Color::YELLOW);
                            break;
                        }
                        folder = absDir.lexically_normal().wstring();
                    }
                    std::error_code ecType;
                    if (std::filesystem::exists(folder, ecType) && !ecType && !std::filesystem::is_directory(folder, ecType)) {
                        showModalMessage(L"Invalid Folder", L"Target folder path points to an existing file instead of a directory:\n" + folder, Color::YELLOW);
                        break;
                    }
                }
                if (sysInfo.isWinPE && core::isWinPeRamdiskPath(folder)) {
                    showModalMessage(L"WinPE RAMDisk Blocked",
                                     L"Cannot create a virtual disk on the volatile WinPE RAMDisk (" + folder + L").\n\n"
                                     L"Choose a physical fixed or USB NTFS drive (e.g. C:\\vhd or D:\\vhd) instead.",
                                     Color::RED);
                    break;
                }
                {
                    std::wstring hostErr;
                    if (!vhdx::VhdxManager::validateHostVolumeForPath(folder + L"\\probe.vhdx", 16ULL * 1024 * 1024, &hostErr)) {
                        showModalMessage(L"Unsupported Host Drive", hostErr, Color::RED);
                        break;
                    }
                }

                moveCursor(formRow(7), 4);
                std::wstring diskName = inputString(L"VHDX Disk Name (e.g. win11.vhdx): ", 260, defaultDiskName, &cancelled);
                diskName = core::stripQuotesAndTrim(diskName);
                if (cancelled || diskName.empty()) break;
                if (diskName.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos) {
                    showModalMessage(L"Invalid Name", L"Disk filename contains invalid characters (\\ / : * ? \" < > |).", Color::YELLOW);
                    break;
                }

                // Ensure .vhdx or .vhd extension and non-empty stem
                if (!core::hasExtensionIgnoreCase(diskName, L".vhdx") &&
                    !core::hasExtensionIgnoreCase(diskName, L".vhd")) {
                    diskName += L".vhdx";
                }
                if (std::filesystem::path(diskName).stem().empty()) {
                    showModalMessage(L"Invalid Name", L"Disk filename must have a non-empty name before .vhd/.vhdx.", Color::YELLOW);
                    break;
                }

                std::wstring fullPath = (std::filesystem::path(folder) / diskName).lexically_normal().wstring();
                std::error_code ecExist;
                if (std::filesystem::exists(fullPath, ecExist)) {
                    showModalMessage(L"File Already Exists", L"A virtual disk already exists at:\n" + fullPath, Color::YELLOW);
                    break;
                }

                bool isLegacyVhd = core::hasExtensionIgnoreCase(fullPath, L".vhd");
                uint64_t maxGb = isLegacyVhd ? 2040ULL : 65536ULL;

                moveCursor(formRow(9), 4);
                std::wstring sizeStr = inputString(L"Enter virtual size in GB (default: 64): ", 12, L"64", &cancelled);
                if (cancelled || sizeStr.empty()) break;
                uint64_t gb = 0;
                if (!core::parseBoundedUint64(sizeStr, 1, maxGb, gb)) {
                    showModalMessage(L"Invalid Size",
                                     L"Enter a positive integer size from 1 to " + std::to_wstring(maxGb) +
                                     L" GB" + (isLegacyVhd ? L" (legacy .vhd limit)." : L" (.vhdx 64 TB limit)."),
                                     Color::YELLOW);
                    break;
                }

                // Explicit selection of Disk Type (never defaulted to Fixed on Esc!)
                DiskTypeChoice typeChoice = promptDiskTypeChoice(gb);
                if (typeChoice == DiskTypeChoice::CANCEL) break;
                bool isDynamic = (typeChoice == DiskTypeChoice::DYNAMIC);

                if (!isDynamic) {
                    ULARGE_INTEGER freeBytes{}, totalBytes{}, totalFreeBytes{};
                    // Walk up to deepest existing directory so NTFS mount points (e.g. C:\mnt\nvme\vhd) check their mounted volume
                    std::wstring spaceCheckPath = findDeepestExistingDir(folder, fullPath);
                    uint64_t reqBytes = gb * 1024ULL * 1024ULL * 1024ULL;
                    if (!spaceCheckPath.empty() &&
                        GetDiskFreeSpaceExW(spaceCheckPath.c_str(), &freeBytes, &totalBytes, &totalFreeBytes) &&
                        freeBytes.QuadPart < reqBytes) {
                        showModalMessage(L"Insufficient Space for Fixed Disk",
                                         L"Requested Fixed size (" + std::to_wstring(gb) + L" GB) exceeds free space on " + spaceCheckPath +
                                         L" (" + core::formatBytes(freeBytes.QuadPart) + L").\n\nChoose a smaller size or Dynamic allocation.",
                                         Color::RED);
                        break;
                    }
                    if (!confirmAction(L"WARNING: Creating a Fixed " + std::to_wstring(gb) + L" GB VHDX will allocate " +
                                       std::to_wstring(gb) + L" GB immediately on disk.\nProceed with Fixed disk?")) {
                        break;
                    }
                }

                // Explicit selection of Partition/Format Scheme
                FormatChoice fmtChoice = promptFormatChoice();
                if (fmtChoice == FormatChoice::CANCEL) break;
                bool formatNtfs = (fmtChoice == FormatChoice::GPT_NTFS);

                std::wstring summary = L"Create virtual disk with these settings?\n"
                                       L"File Location : " + fullPath + L"\n"
                                       L"Storage Mode  : " + std::wstring(isDynamic ? L"Dynamic Size (Recommended)" : L"Fixed Size") + L"\n"
                                       L"Maximum Size  : " + std::to_wstring(gb) + L" GB\n"
                                       L"Formatting    : " + std::wstring(formatNtfs ? L"Ready to Use (GPT + NTFS)" : L"Blank Unformatted") + L"\n\n" +
                                       std::wstring(formatNtfs ? L"Note: Temporarily mounts and formats the new disk, then disconnects it."
                                                               : L"Note: Creates an empty disk without partitions.");
                if (!confirmAction(summary)) break;

                drawScreenFrame(envBadge, bcdTarget, L"Creating Virtual Disk...",
                                L" Creating virtual disk... please wait.", false);
                drawWrappedText(5, 4, (std::max)(3, w - 8), (std::min)(3, (std::max)(1, (h - 1) - 5)),
                                L"Creating VHDX (" + fullPath + L")...", Color::YELLOW);

                uint64_t bytes = gb * 1024ULL * 1024ULL * 1024ULL;
                std::wstring createErr;
                bool ok = isDynamic ? mgr.createDynamicVhdx(fullPath, bytes, formatNtfs, true, &createErr)
                                    : mgr.createFixedVhdx(fullPath, bytes, formatNtfs, true, &createErr);
                if (ok) {
                    showModalMessage(L"Success", L"VHDX created successfully:\n" + fullPath, Color::GREEN);
                } else {
                    showModalMessage(L"Error", createErr.empty() ? L"Failed to create VHDX. See vhdbootmgr.log." : createErr, Color::RED);
                }
                refreshTreeKeepSelection(ok ? fullPath : L"");
            } else if (ev.ch == L'd' || ev.ch == L'D') {
                if (flatList.empty()) {
                    showModalMessage(L"Notice", L"No parent VHDX selected. Create or scan one first.", Color::YELLOW);
                    break;
                }
                auto parent = flatList[static_cast<size_t>(selected)];
                drawScreenFrame(envBadge, bcdTarget,
                                L"Create Differencing Sandbox Child (Press [Esc] to cancel)",
                                L" Enter child filename/path   |   [Esc] Cancel", false);

                int row = 5;
                if ((h - 1) - row > 0) {
                    row += drawWrappedText(row, 4, (std::max)(3, w - 8), (std::min)(3, (h - 1) - row),
                                           L"Base Image: " + parent->fullPath, Color::WHITE);
                }
                if ((h - 1) - row > 0) {
                    row += drawWrappedText(row, 4, (std::max)(3, w - 8), (std::min)(3, (h - 1) - row),
                                           L"Note: The Base Image will be locked Read-Only so your Sandbox Copy stays clean. Always boot the Sandbox Copy, not the Base Image.",
                                           Color::YELLOW) + 1;
                }
                int childRow = std::clamp<int>(row, 5, (std::max)(5, h - 3));
                clearArea(childRow, h - 2);
                moveCursor(childRow, 4);

                bool parentLegacyVhd = core::hasExtensionIgnoreCase(parent->fullPath, L".vhd");
                std::wstring defaultChild = parentLegacyVhd ? L"sandbox.vhd" : L"sandbox.vhdx";

                bool cancelled = false;
                std::wstring childName = inputString(
                    L"Enter child filename (or full path) [default: " + defaultChild + L"]: ",
                    260, defaultChild, &cancelled);
                childName = core::stripQuotesAndTrim(childName);
                if (!cancelled && !childName.empty()) {
                    if (childName.back() == L'\\' || childName.back() == L'/') {
                        showModalMessage(L"Invalid Name", L"Child VHD/VHDX path cannot end with a slash.", Color::YELLOW);
                        break;
                    }
                    if (isNetworkOrUncPath(childName)) {
                        showModalMessage(L"Unsupported Network Path", L"Native virtual disks require a local NTFS drive (network/UNC paths are unsupported).", Color::YELLOW);
                        break;
                    }
                    auto pDir = std::filesystem::path(parent->fullPath).parent_path();
                    std::wstring childPath;
                    std::filesystem::path childP(childName);
                    if (childP.has_root_name() && childP.has_root_directory()) {
                        childPath = childP.lexically_normal().wstring();
                    } else if (childP.has_root_name()) {
                        std::error_code ecAbs;
                        auto absChild = std::filesystem::absolute(childP, ecAbs);
                        if (ecAbs || !absChild.is_absolute()) {
                            showModalMessage(L"Invalid Path", L"Enter a valid local file path or filename.", Color::YELLOW);
                            break;
                        }
                        childPath = absChild.lexically_normal().wstring();
                    } else if (childP.has_root_directory()) {
                        childPath = (pDir.root_name() / childP).lexically_normal().wstring();
                    } else {
                        childPath = (pDir / childName).lexically_normal().wstring();
                    }
                    if (sysInfo.isWinPE && core::isWinPeRamdiskPath(childPath)) {
                        showModalMessage(L"WinPE RAMDisk Blocked",
                                         L"Cannot create a differencing sandbox on the volatile WinPE RAMDisk (" + childPath + L").\n\n"
                                         L"Choose a path on a physical fixed or USB NTFS drive instead.",
                                         Color::RED);
                        break;
                    }
                    {
                        std::wstring hostErr;
                        if (!vhdx::VhdxManager::validateHostVolumeForPath(childPath, 16ULL * 1024 * 1024, &hostErr)) {
                            showModalMessage(L"Unsupported Host Drive", hostErr, Color::RED);
                            break;
                        }
                    }
                    std::wstring childLeaf = std::filesystem::path(childPath).filename().wstring();
                    if (childLeaf.empty() || childLeaf.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos) {
                        showModalMessage(L"Invalid Name", L"Child filename contains invalid characters (\\ / : * ? \" < > |).", Color::YELLOW);
                        break;
                    }
                    if (!core::hasExtensionIgnoreCase(childPath, L".vhdx") &&
                        !core::hasExtensionIgnoreCase(childPath, L".vhd")) {
                        childPath += parentLegacyVhd ? L".vhd" : L".vhdx";
                    }
                    if (std::filesystem::path(childPath).stem().empty()) {
                        showModalMessage(L"Invalid Name", L"Child filename must have a non-empty name before .vhd/.vhdx.", Color::YELLOW);
                        break;
                    }

                    std::wstring diffErr;
                    bool diffOk = mgr.createDifferencingChild(parent->fullPath, childPath, &diffErr);
                    if (diffOk) {
                        showModalMessage(L"Success", L"Sandbox Copy created and Base Image locked Read-Only!", Color::GREEN);
                    } else {
                        showModalMessage(L"Error", diffErr.empty() ? L"Failed to create Sandbox Copy. See vhdbootmgr.log." : diffErr, Color::RED);
                    }
                    refreshTreeKeepSelection(diffOk ? childPath : parent->fullPath);
                }
            } else if (ev.ch == L'm' || ev.ch == L'M') {
                if (flatList.empty()) break;
                auto target = flatList[static_cast<size_t>(selected)];
                if (target->type != vhdx::VhdxType::DIFFERENCING) {
                    showModalMessage(L"Notice", L"Merge only applies to Differencing Sandbox Copies.", Color::YELLOW);
                    break;
                }
                if (!confirmAction(L"Save changes from " + target->fileName + L" permanently into its Base Image?\n\n"
                                   L"Note: Writes sandbox changes into the Base Image and resets the sandbox copy.\n"
                                   L"(Automatically blocked if other sandboxes share the same Base Image.)")) {
                    break;
                }
                drawScreenFrame(envBadge, bcdTarget, L"Merging Sandbox Changes...",
                                L" Merging changes into base image... please wait.", false);
                drawWrappedText(5, 4, (std::max)(3, w - 8), (std::min)(3, (std::max)(1, (h - 1) - 5)),
                                L"Saving changes from " + target->fileName + L" into its Base Image (this may take a moment)...", Color::YELLOW);
                std::wstring blockReason;
                bool mergedIntoParent = false;
                if (!mgr.mergeDifferencingChild(target->fullPath, blockReason, &mergedIntoParent)) {
                    showModalMessage(mergedIntoParent ? L"Partial Merge Warning" : L"Merge Blocked",
                                     blockReason,
                                     mergedIntoParent ? Color::YELLOW : Color::RED);
                    refreshTreeKeepSelection(target->fullPath);
                } else {
                    showModalMessage(L"Success", L"Sandbox changes saved into Base Image cleanly!", Color::GREEN);
                    refreshTreeKeepSelection(target->fullPath);
                }
            } else if (ev.ch == L'p' || ev.ch == L'P') {
                if (flatList.empty()) break;
                auto target = flatList[static_cast<size_t>(selected)];
                if (target->type == vhdx::VhdxType::FIXED) {
                    showModalMessage(L"Notice", L"Fixed-size virtual disks always reserve their full size and cannot be compacted.", Color::YELLOW);
                    break;
                }
                if (!target->children.empty()) {
                    showModalMessage(L"Compact Blocked",
                                     L"Cannot compact " + target->fileName +
                                     L" while Sandbox Copies depend on it.\nCompacting updates internal disk IDs and would break linked sandboxes.",
                                     Color::RED);
                    break;
                }
                if (confirmAction(L"Shrink unused space inside " + target->fileName + L"?\n"
                                  L"Temporarily mounts the disk read-only and reclaims empty space on your drive.")) {
                    drawScreenFrame(envBadge, bcdTarget, L"Compacting Virtual Disk...",
                                    L" Compacting unused virtual disk blocks... please wait.", false);
                    drawWrappedText(5, 4, (std::max)(3, w - 8), (std::min)(3, (std::max)(1, (h - 1) - 5)),
                                    L"Compacting " + target->fileName + L", please wait...", Color::YELLOW);

                    std::wstring compactErr;
                    if (mgr.compactVhdx(target->fullPath, &compactErr)) {
                        showModalMessage(L"Success", L"VHDX compacted successfully!", Color::GREEN);
                    } else {
                        showModalMessage(L"Error", compactErr.empty() ? L"Compaction failed." : compactErr, Color::RED);
                    }
                    refreshTreeKeepSelection(target->fullPath);
                }
            } else if (ev.ch == L'l' || ev.ch == L'L') {
                if (flatList.empty()) break;
                auto target = flatList[static_cast<size_t>(selected)];
                if (target->type != vhdx::VhdxType::DIFFERENCING) {
                    showModalMessage(L"Notice", L"Relink is only applicable to Differencing sandboxes.", Color::YELLOW);
                    break;
                }

                drawScreenFrame(envBadge, bcdTarget,
                                L"Relink Differencing Sandbox to Parent VHDX (Press [Esc] to cancel)",
                                L" Enter parent path   |   [Esc] Cancel", false);

                int row = 5;
                if ((h - 1) - row > 0) {
                    row += drawWrappedText(row, 4, (std::max)(3, w - 8), (std::min)(3, (h - 1) - row),
                                           L"Differencing Sandbox: " + target->fullPath, Color::WHITE);
                }
                if ((h - 1) - row > 0) {
                    row += drawWrappedText(row, 4, (std::max)(3, w - 8), (std::min)(2, (h - 1) - row),
                                           L"Current Status: [" + target->getLinkStatusString() + L"]",
                                           target->linkStatus == vhdx::LinkStatus::OK ? Color::GREEN : Color::RED) + 1;
                }

                std::wstring defaultParent = target->parentPath;
                if (!defaultParent.empty() && !std::filesystem::path(defaultParent).is_absolute()) {
                    defaultParent = (std::filesystem::path(target->fullPath).parent_path() / defaultParent).lexically_normal().wstring();
                }
                std::error_code ecDefParent;
                if (defaultParent.empty() || !std::filesystem::exists(defaultParent, ecDefParent) || ecDefParent) {
                    std::wstring guessName = std::filesystem::path(target->parentPath).filename().wstring();
                    if (!guessName.empty()) {
                        for (const auto& n : flatList) {
                            if (n->type != vhdx::VhdxType::DIFFERENCING && _wcsicmp(n->fileName.c_str(), guessName.c_str()) == 0) {
                                defaultParent = n->fullPath;
                                break;
                            }
                        }
                    }
                }

                int relinkRow = std::clamp<int>(row, 5, (std::max)(5, h - 3));
                clearArea(relinkRow, h - 2);
                moveCursor(relinkRow, 4);
                bool cancelled = false;
                std::wstring parentInput = inputString(L"Enter Parent VHD/VHDX Path: ", 260, defaultParent, &cancelled);
                if (cancelled) break;
                parentInput = core::stripQuotesAndTrim(parentInput);

                if (!parentInput.empty()) {
                    std::error_code ecParent;
                    if (!std::filesystem::exists(parentInput, ecParent) || ecParent) {
                        showModalMessage(L"Error", L"Parent file does not exist: " + parentInput, Color::RED);
                    } else {
                        std::wstring relinkErr;
                        if (mgr.relinkDifferencingParent(target->fullPath, parentInput, &relinkErr)) {
                            showModalMessage(L"Success", L"Differencing child successfully relinked to parent!\nParent marked Read-Only.", Color::GREEN);
                        } else {
                            showModalMessage(L"Error", relinkErr.empty() ? L"Failed to relink parent. See vhdbootmgr.log." : relinkErr, Color::RED);
                        }
                    }
                    refreshTreeKeepSelection(target->fullPath);
                }
            } else if (ev.ch == L'a' || ev.ch == L'A') {
                if (flatList.empty()) break;
                auto target = flatList[static_cast<size_t>(selected)];
                bool isParent = !target->children.empty() || mgr.hasLocalChildren(target->fullPath);
                int childCount = !target->children.empty() ? static_cast<int>(target->children.size()) : (isParent ? 1 : 0);

                AccessMode accessMode = promptAccessMode(target->fullPath, isParent, childCount);
                if (accessMode == AccessMode::CANCEL) {
                    break;
                }
                bool readOnly = (accessMode == AccessMode::READ_ONLY);
                if (!readOnly && isParent) {
                    if (!confirmAction(L"WARNING: Mounting " + target->fileName + L" with changes allowed temporarily\n"
                                       L"unlocks its Read-Only protection while connected.\n"
                                       L"Any changes made will break linked Sandbox Copies!\n\n"
                                       L"Remember to run [U] Unmount and [O] Lock / [R] Reset on sandboxes afterward.\nProceed?")) {
                        break;
                    }
                }

                core::VirtualDiskGuard guard;
                std::wstring attachErr;
                wchar_t letter = mgr.attachVhdx(target->fullPath, readOnly, guard, &attachErr, true);
                if (letter != 0 || (guard.isAttached() && attachErr.empty())) {
                    mgr.retainPersistentMount(target->fullPath, std::move(guard));
                    std::wstring modeStr = readOnly ? L" [Read-Only]" : L" [Read-Write]";
                    if (letter != 0) {
                        showModalMessage(L"Attached", L"VHDX attached" + modeStr + L" to drive " + std::wstring(1, letter) + L":", Color::GREEN);
                    } else {
                        showModalMessage(L"Attached (Unlettered / RAW)", L"VHDX attached" + modeStr + L" without a drive letter (use Module [5] Drive Setup to inspect or partition).", Color::GREEN);
                    }
                } else {
                    if (guard.isAttached()) guard.detach();
                    showModalMessage(L"Error", attachErr.empty() ? L"Failed to attach VHDX. See vhdbootmgr.log." : attachErr, Color::RED);
                }
                refreshTreeKeepSelection(target->fullPath);
            } else if (ev.ch == L'e' || ev.ch == L'E') {
                if (flatList.empty()) break;
                auto target = flatList[static_cast<size_t>(selected)];
                if (target->linkStatus == vhdx::LinkStatus::ACTIVE_BOOT_OS) {
                    showModalMessage(L"Blocked", L"Cannot expand the currently running OS virtual disk.", Color::RED);
                    break;
                }
                if (target->type == vhdx::VhdxType::DIFFERENCING) {
                    showModalMessage(L"Notice", L"Differencing sandboxes cannot be expanded directly.", Color::YELLOW);
                    break;
                }
                if (target->isAttached) {
                    showModalMessage(L"Notice", L"Press [U] Unmount first before expanding this virtual disk.", Color::YELLOW);
                    break;
                }
                const uint64_t curGb = (std::max<uint64_t>)(1ULL, target->virtualSizeBytes / (1024ULL * 1024ULL * 1024ULL));
                const bool isVhd = core::hasExtensionIgnoreCase(target->fullPath, L".vhd");
                const uint64_t maxGb = isVhd ? 2040ULL : 65536ULL;
                if (curGb >= maxGb) {
                    showModalMessage(L"Maximum Size Reached",
                                     target->fileName + L" is already at the maximum supported virtual size (" +
                                     std::to_wstring(maxGb) + L" GB).",
                                     Color::YELLOW);
                    break;
                }
                drawScreenFrame(envBadge, bcdTarget, L"Expand Virtual Disk Capacity (Press [Esc] to cancel)",
                                L" Enter new size in GB   |   [Esc] Cancel", false);
                int row = 5;
                row += drawWrappedText(row, 4, (std::max)(3, w - 8), (std::min)(2, (std::max)(1, (h - 2) - row)),
                                       L"Target: " + target->fullPath + L" (Current Virtual Size: " + std::to_wstring(curGb) + L" GB)",
                                       Color::CYAN);
                row = std::clamp<int>(row + 1, 5, (std::max)(5, h - 3));
                moveCursor(row, 4);
                bool cancelled = false;
                std::wstring defGb = std::to_wstring((std::min)(maxGb, curGb + 10ULL));
                std::wstring szIn = inputString(L"New total virtual size in GB (" + std::to_wstring(curGb + 1) + L"-" + std::to_wstring(maxGb) + L"): ", 16, defGb, &cancelled);
                if (cancelled) break;
                uint64_t newGb = 0;
                if (!core::parseBoundedUint64(szIn, curGb + 1, maxGb, newGb)) {
                    showModalMessage(L"Invalid Size", L"Please enter a whole GB number between " + std::to_wstring(curGb + 1) + L" and " + std::to_wstring(maxGb) + L".", Color::YELLOW);
                    break;
                }
                bool extNtfs = confirmAction(L"Also extend the trailing NTFS partition inside the virtual disk after resizing?");
                int progRow = std::clamp<int>(row + 2, 5, (std::max)(5, h - 2));
                moveCursor(progRow, 4);
                writePadded(L"Expanding virtual disk... please wait.", (std::max)(3, w - 8), Color::YELLOW);
                std::wstring expErr;
                if (mgr.expandVhdx(target->fullPath, newGb * 1024ULL * 1024ULL * 1024ULL, extNtfs, &expErr)) {
                    showModalMessage(L"Success", L"Expanded " + target->fileName + L" to " + std::to_wstring(newGb) + L" GB!", Color::GREEN);
                } else {
                    showModalMessage(L"Expand Warning / Failed", expErr.empty() ? L"Could not expand virtual disk." : expErr, Color::YELLOW);
                }
                refreshTreeKeepSelection(target->fullPath);
            } else if (ev.ch == L's' || ev.ch == L'S') {
                drawScreenFrame(envBadge, bcdTarget, L"Scan Custom Folder for VHD/VHDX (Press [Esc] to cancel)",
                                L" Enter folder or \\\\?\\Volume{GUID}\\ path   |   [Esc] Cancel", false);
                int row = 5;
                moveCursor(row, 4);
                bool cancelled = false;
                std::wstring customDir = inputString(L"Folder path to scan: ", 260, L"", &cancelled);
                customDir = core::normalizeDriveRootInput(core::stripQuotesAndTrim(customDir));
                if (!cancelled && !customDir.empty()) {
                    if (customDir.size() == 2 && core::isAsciiDriveLetter(customDir[0]) && customDir[1] == L':') {
                        customDir += L'\\';
                    } else if (core::startsWithIgnoreCase(customDir, L"\\\\?\\Volume{")) {
                        auto braceEnd = customDir.find(L'}');
                        if (braceEnd != std::wstring::npos && customDir.size() == braceEnd + 1) {
                            customDir += L'\\';
                        }
                    }
                    std::filesystem::path chkPath(customDir);
                    if (!chkPath.has_root_name() || !chkPath.has_root_directory()) {
                        showModalMessage(L"Invalid Path", L"Enter a full drive-rooted folder path (e.g. D:\\vhd or \\\\?\\Volume{GUID}\\) rather than a relative path.", Color::YELLOW);
                    } else if (sysInfo.isWinPE && core::isWinPeRamdiskPath(customDir)) {
                        showModalMessage(L"WinPE RAMDisk Blocked",
                                         L"Cannot add volatile WinPE RAMDisk folder (" + customDir + L") to VHDX search paths.",
                                         Color::RED);
                    } else {
                        std::error_code ecDir;
                        if (!std::filesystem::is_directory(customDir, ecDir) || ecDir) {
                            showModalMessage(L"Not Found", L"Directory does not exist: " + customDir, Color::YELLOW);
                        } else {
                            mgr.addSearchDir(customDir);
                            std::wstring keepPath = (!flatList.empty() && selected >= 0 && selected < static_cast<int>(flatList.size()))
                                ? flatList[static_cast<size_t>(selected)]->fullPath : L"";
                            refreshTreeKeepSelection(keepPath);
                        }
                    }
                }
            } else if (ev.ch == L'u' || ev.ch == L'U') {
                if (flatList.empty()) break;
                auto target = flatList[static_cast<size_t>(selected)];
                std::wstring detachErr;
                if (mgr.detachVhdx(target->fullPath, &detachErr)) {
                    showModalMessage(L"Success", L"VHDX detached successfully.", Color::GREEN);
                } else {
                    showModalMessage(L"Error", detachErr.empty() ? L"Could not unmount VHDX." : detachErr, Color::RED);
                }
                refreshTreeKeepSelection(target->fullPath);
            } else if (ev.ch == L'o' || ev.ch == L'O') {
                if (flatList.empty()) break;
                auto target = flatList[static_cast<size_t>(selected)];
                if (target->linkStatus == vhdx::LinkStatus::ACTIVE_BOOT_OS) {
                    showModalMessage(L"Blocked",
                                     L"Cannot alter the Read-Only lock on " + target->fileName +
                                     L" while Windows is currently booted from it.",
                                     Color::RED);
                    break;
                }
                bool newRo = !target->isReadOnly;
                std::wstring prompt = newRo
                    ? (L"Lock " + target->fileName + L" as Read-Only?\n\n"
                       L"Note: Prevents accidental changes, but Windows cannot boot directly from a Read-Only disk\n"
                       L"(unless you boot via a Sandbox Copy or unlock it later).")
                    : (L"Remove Read-Only lock from " + target->fileName + L"?\n\n"
                       L"Allows writing changes and booting Windows directly (blocked if Sandbox Copies depend on it).");
                if (confirmAction(prompt)) {
                    std::wstring reason;
                    if (mgr.setReadOnlyAttribute(target->fullPath, newRo, reason)) {
                        showModalMessage(L"Success", reason, Color::GREEN);
                    } else {
                        showModalMessage(L"Blocked / Error", reason, Color::RED);
                    }
                    refreshTreeKeepSelection(target->fullPath);
                }
            } else if (ev.ch == L'x' || ev.ch == L'X') {
                if (flatList.empty()) break;
                auto target = flatList[static_cast<size_t>(selected)];
                if (target->linkStatus == vhdx::LinkStatus::ACTIVE_BOOT_OS) {
                    showModalMessage(L"Blocked", L"Cannot delete the currently booted active Windows OS VHDX.", Color::RED);
                    break;
                }
                bool hasDepChildren = !target->children.empty() || mgr.hasLocalChildren(target->fullPath);
                std::wstring delPrompt = target->isAttached
                    ? (L"WARNING: " + target->fileName + L" is currently MOUNTED!\nUnmount and PERMANENTLY DELETE " + target->fileName + L"?")
                    : (L"PERMANENTLY DELETE " + target->fileName + L"?");
                if (hasDepChildren) {
                    delPrompt += L"\nCRITICAL: Sandbox Copies depend on this Base Image and WILL STOP WORKING!";
                }
                delPrompt += L"\nNote: This removes the file permanently from your drive.";
                if (confirmAction(delPrompt)) {
                    bool hadChildren = false;
                    std::wstring delError;
                    bool delOk = mgr.deleteVhdx(target->fullPath, hadChildren, &delError);
                    if (delOk) {
                        if (hadChildren) {
                            showModalMessage(L"Warning", L"Deleted parent that had dependent children!", Color::YELLOW);
                        } else {
                            showModalMessage(L"Success", L"VHDX deleted successfully.", Color::GREEN);
                        }
                    } else {
                        std::wstring errMsg = delError.empty() ? L"Failed to delete VHDX (see vhdbootmgr.log)." : delError;
                        showModalMessage(L"Error", errMsg, Color::RED);
                    }
                    refreshTreeKeepSelection(delOk ? L"" : target->fullPath);
                }
            }
            break;
        default:
            break;
        }
    }
}

} // namespace ui
