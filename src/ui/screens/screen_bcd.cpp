// ============================================================================
// screen_bcd.cpp — BCD & Boot Options Manager Screen
// Part of vhdbootmgr / ui / screens
// ============================================================================

#include "ui/menus.hpp"
#include "ui/console.hpp"
#include "bcd/bcd_mgr.hpp"
#include "disk/disk_mgr.hpp"
#include "vhdx/vhdx_mgr.hpp"
#include "core/utils.hpp"

#include <vector>
#include <string>
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace ui {

namespace {

std::wstring formatFriendlyDevice(const bcd::BcdEntry& ent) {
    if (ent.isVhd) {
        if (ent.isLocate) {
            return L"Auto-Find: " + ent.vhdRelativePath;
        }
        std::wstring d = ent.cleanDisplayDevice;
        if (d.size() >= 5 && d[0] == L'[' && iswalpha(static_cast<wint_t>(d[1])) && d[2] == L':' && d[3] == L']') {
            return std::wstring(L"Drive ") + d.substr(1, 2) + d.substr(4);
        }
        return d;
    }
    return ent.cleanDisplayDevice;
}

bool pickVhdPathWithDiscovery(const std::wstring& envBadge, const std::wstring& bcdTarget,
                              const std::wstring& subTitle, const std::wstring& defaultPath,
                              std::wstring& outPath)
{
    auto roots = vhdx::VhdxManager::instance().scanAndBuildTree();
    std::vector<std::shared_ptr<vhdx::VhdxNode>> flat;
    vhdx::VhdxManager::instance().flattenNodes(roots, flat);

    auto promptManual = [&](const std::wstring& initial) -> bool {
        drawScreenFrame(envBadge, bcdTarget,
                        subTitle + L" (Press [Esc] to cancel):",
                        L" Enter .vhd / .vhdx path (e.g. \\vhd\\win11.vhdx)   |   [Esc] Cancel");
        moveCursor(5, 4);
        bool cancelled = false;
        std::wstring entered = inputString(L"Virtual disk path (e.g. \\vhd\\win11.vhdx): ", 260, initial, &cancelled);
        std::wstring cleanPath = core::stripQuotesAndTrim(entered);
        if (cancelled || cleanPath.empty()) return false;
        outPath = cleanPath;
        return true;
    };

    if (flat.empty()) {
        return promptManual(defaultPath);
    }

    std::vector<MenuItem> items;
    for (const auto& n : flat) {
        MenuItem mi;
        mi.label = n->fullPath;
        if (n->isReadOnly && !n->children.empty()) {
            mi.badge = L"Base Image [RO]";
            mi.badgeColor = Color::YELLOW;
        } else if (n->isReadOnly) {
            mi.badge = L"Read-Only";
            mi.badgeColor = Color::YELLOW;
        } else {
            mi.badge = n->getTypeString();
            mi.badgeColor = Color::GREEN;
        }
        items.push_back(std::move(mi));
    }
    items.push_back({ L"Enter Custom Path...", L"Custom", Color::CYAN });

    int sel = 0;
    for (;;) {
        int w = getConsoleWidth();
        int h = getConsoleHeight();
        clearArea(0, h - 1);
        drawHeader(L"vhdbootmgr v1.0", envBadge, bcdTarget, w);
        drawSubHeader(subTitle + L" ([1-9] or Arrows):", w);
        drawMenu(items, sel, 5, 4, (std::max)(2, h - 7), true);
        drawFooterTiers(h - 1, w, {
            L" [\x2191\x2193] Move   [Enter/1-9] Select   [C] Custom Path   [+/-] Text Size   [Esc] Cancel",
            L" [Enter/1-9] Select  [C] Custom  [+/-] Font  [Esc] Cancel"
        });
        auto ev = readKey();
        if (handleFontResizeKey(ev)) continue;
        if (ev.key == Key::UP || ev.key == Key::CHAR_K) {
            sel = (sel - 1 + static_cast<int>(items.size())) % static_cast<int>(items.size());
        } else if (ev.key == Key::DOWN || ev.key == Key::CHAR_J) {
            sel = (sel + 1) % static_cast<int>(items.size());
        } else if (ev.key == Key::HOME) {
            sel = 0;
        } else if (ev.key == Key::END) {
            sel = static_cast<int>(items.size()) - 1;
        } else if (ev.key == Key::PAGE_UP) {
            sel = (std::max)(0, sel - 5);
        } else if (ev.key == Key::PAGE_DOWN) {
            sel = (std::min)(static_cast<int>(items.size()) - 1, sel + 5);
        } else if (ev.key == Key::ESCAPE || ev.key == Key::CHAR_Q) {
            return false;
        } else if (ev.ch == L'c' || ev.ch == L'C') {
            return promptManual(defaultPath);
        } else if (ev.key == Key::ENTER || (ev.ch >= L'1' && ev.ch <= L'9')) {
            if (ev.ch >= L'1' && ev.ch <= L'9') {
                int dIdx = ev.ch - L'1';
                if (dIdx >= static_cast<int>(items.size())) continue;
                sel = dIdx;
            }
            if (sel < static_cast<int>(flat.size())) {
                outPath = flat[static_cast<size_t>(sel)]->fullPath;
                return true;
            }
            return promptManual(defaultPath);
        }
    }
}

bool selectBootEntryMode(const std::wstring& envBadge, const std::wstring& bcdTarget,
                         bool& outUseLocate, bool& outIsWin7)
{
    auto& bcd = bcd::BcdManager::instance();
    bool isMbrMode = bcd.isExternalMbrStore() ||
                     (bcd.getStoreType() == bcd::StoreType::ACTIVE_SYSTEM && !core::isUefiFirmware());
    std::wstring fwModeTag = isMbrMode ? L"Legacy BIOS MBR" : L"UEFI VHDX";
    std::vector<MenuItem> opts = {
        { L"Windows 8 / 10 / 11 (" + fwModeTag + L") - Auto-Find Drive",       L"Recommended", Color::GREEN },
        { L"Windows 8 / 10 / 11 (" + fwModeTag + L") - Specific Drive Letter", L"Fixed Drive", Color::CYAN },
        { L"Windows 7 Legacy VHD - Auto-Find Drive",                           L"Win7 VHD",    Color::YELLOW },
        { L"Windows 7 Legacy VHD - Specific Drive Letter",                     L"Win7 Fixed",  Color::YELLOW }
    };
    std::vector<HelpEntry> modeHelp = {
        {
            L"[1] Windows 8 / 10 / 11 (" + fwModeTag + L") - Auto-Find Drive",
            L"Automatically searches drives for your .vhdx file at startup. Best choice for USB drives or when drive letters might change.",
            L"Creates a portable " + std::wstring(isMbrMode ? L"Legacy BIOS MBR" : L"UEFI") + L" boot entry (no hardcoded drive letter needed).",
            Color::GREEN, Color::GREEN
        },
        {
            L"[2] Windows 8 / 10 / 11 (" + fwModeTag + L") - Specific Drive Letter",
            L"Pins startup to a fixed drive letter (such as C: or D:). Only recommended if multiple copies share the same folder path.",
            L"Entry stops booting if Windows assigns a different drive letter.",
            Color::CYAN, Color::YELLOW
        },
        {
            L"[3] Windows 7 Legacy VHD - Auto-Find Drive",
            L"Configures startup settings compatible with Windows 7 .vhd virtual disks using automatic drive search.",
            L"Uses Legacy Windows 7 boot settings; works with .vhd files only.",
            Color::YELLOW, Color::YELLOW
        },
        {
            L"[4] Windows 7 Legacy VHD - Specific Drive Letter",
            L"Configures Windows 7 .vhd startup pinned to a specific fixed drive letter.",
            L"Entry stops booting if the hosting drive letter changes.",
            Color::YELLOW, Color::YELLOW
        }
    };

    MenuPickerConfig cfg;
    cfg.envBadge = envBadge;
    cfg.bcdTarget = bcdTarget;
    cfg.subTitle = L"Choose Windows Version & Drive Detection ([1-4] or Arrows):";
    cfg.helpTitle = L"Boot Entry Type - Help";
    cfg.helpEntries = modeHelp;
    cfg.maxRowsWithPanelOffset = 13;
    cfg.maxRowsWithoutPanelOffset = 8;
    cfg.panelMinHeight = 19;
    cfg.footerTiers = {
        L" [\x2191\x2193] Move   [Enter] Select   [1-4] Quick Select   [H] Help   [+/-] Text Size   [Esc] Cancel",
        L" [\x2191\x2193] Move  [Enter] Select  [1-4]  [H]elp  [+/-] Font  [Esc] Cancel"
    };
    for (size_t i = 0; i < opts.size(); ++i) {
        cfg.items.push_back({
            opts[i], opts[i].label, modeHelp[i].description,
            modeHelp[i].sideEffect, modeHelp[i].sideEffectColor
        });
    }

    int sel = runMenuPicker(cfg);
    if (sel < 0) return false;
    outUseLocate = (sel == 0 || sel == 2);
    outIsWin7    = (sel == 2 || sel == 3);
    return true;
}

bool promptFixedDriveLetterIfNeeded(const std::wstring& envBadge, const std::wstring& bcdTarget,
                                    const std::wstring& vhdPath, wchar_t& outLetter)
{
    std::wstring previewTarget;
    wchar_t detected = 0;
    if (!bcd::BcdManager::buildVhdDeviceTarget(vhdPath, false, 0, previewTarget, &detected)) {
        showModalMessage(L"Invalid VHD/VHDX Path",
                         L"Cannot construct a valid BCD locator for:\n" + vhdPath +
                         L"\nEnsure it is a local path without invalid characters (<>:\"|?*), UNC shares, or '..' segments.",
                         Color::RED);
        return false;
    }
    if (detected != 0) {
        outLetter = detected;
        return true;
    }

    drawScreenFrame(envBadge, bcdTarget,
                    L"Fixed Partition Drive Letter (Esc to cancel):",
                    L" Enter drive letter hosting VHD/VHDX (e.g. D or D:)   |   [Esc] Cancel");
    moveCursor(5, 4);
    bool cancelled = false;
    std::wstring drv = inputString(L"Enter Drive Letter hosting VHDX (e.g. D or D:): ", 4, L"C", &cancelled);
    if (cancelled) return false;
    drv = core::trim(drv);
    bool validFmt = (drv.size() == 1) || (drv.size() == 2 && drv[1] == L':');
    if (!validFmt || !iswalpha(static_cast<wint_t>(drv[0])) || drv[0] >= 128) {
        showModalMessage(L"Invalid Drive Letter", L"Please enter a single A-Z drive letter (e.g. D or D:).", Color::YELLOW);
        return false;
    }
    outLetter = static_cast<wchar_t>(towupper(static_cast<wint_t>(drv[0])));
    return true;
}

void runEditEntrySubmenu(const std::wstring& envBadge, std::wstring& bcdTarget,
                         bcd::BcdBootMgr& mgr, std::vector<bcd::BcdEntry>& entries,
                         int& selected, bool& loadOk, std::wstring& inOutTargetId)
{
    if (selected < 0 || selected >= static_cast<int>(entries.size())) return;
    auto& bcd = bcd::BcdManager::instance();
    std::wstring& targetId = inOutTargetId;
    targetId = entries[static_cast<size_t>(selected)].identifier;

    bool editing = true;
    int esel = 0;
    while (editing) {
        // Re-locate entry by GUID after mutations
        int curIdx = -1;
        for (size_t i = 0; i < entries.size(); ++i) {
            if (_wcsicmp(entries[i].identifier.c_str(), targetId.c_str()) == 0) {
                curIdx = static_cast<int>(i);
                break;
            }
        }
        if (curIdx < 0) {
            if (!loadOk) {
                showModalMessage(L"Store Query Failed",
                                 L"Could not reload BCD store after modification. See vhdbootmgr.log.",
                                 Color::RED);
            }
            break;
        }
        selected = curIdx;
        const auto& ent = entries[static_cast<size_t>(curIdx)];

        std::vector<MenuItem> items = {
            { L"Rename Boot Menu Entry",                 L"Name",     Color::CYAN },
            { L"Change Virtual Disk Path / Detection",   ent.isVhd ? (ent.isLocate ? L"Auto-Find" : L"Fixed Drive") : L"Set VHD", Color::GREEN },
            { L"Auto-Detect Hardware on Boot (HAL)",     ent.detectHal ? L"On" : L"Off", ent.detectHal ? Color::GREEN : Color::YELLOW },
            { L"Boot Menu Style",                        ent.menuPolicy == bcd::BootMenuPolicy::LEGACY ? L"Classic Text" : L"Modern Blue", Color::YELLOW },
            { L"Duplicate (Copy) Boot Entry",            L"Clone",    Color::CYAN },
            { L"Move Up in Boot Menu Order",             ent.displayOrderIndex >= 0 ? (L"#" + std::to_wstring(ent.displayOrderIndex + 1)) : L"Hidden", Color::DEFAULT },
            { L"Move Down in Boot Menu Order",           ent.displayOrderIndex >= 0 ? (L"#" + std::to_wstring(ent.displayOrderIndex + 1)) : L"Hidden", Color::DEFAULT }
        };

        std::vector<HelpEntry> editHelp = {
            { L"[1] Rename Boot Menu Entry", L"Changes the text shown for this Windows installation on your startup boot menu.", L"Updates Boot Menu entry name (saves an automatic backup first).", Color::CYAN, Color::YELLOW },
            { L"[2] Change Virtual Disk Path / Detection", L"Points this entry to a different .vhd/.vhdx file or switches between Auto-Find and Fixed Drive.", L"Updates startup target file and checks for Read-Only lock.", Color::GREEN, Color::YELLOW },
            { L"[3] Auto-Detect Hardware on Boot (HAL)", L"Lets Windows re-detect CPU/chipset hardware at startup (helpful when booting the same disk on multiple PCs).", L"Toggles hardware auto-detection for this entry.", Color::YELLOW, Color::YELLOW },
            { L"[4] Boot Menu Style", L"Switches between Modern Blue graphical menu and fast Classic Text menu (which allows pressing F8 for Safe Mode).", L"Changes how this boot choice appears on restart.", Color::YELLOW, Color::YELLOW },
            { L"[5] Duplicate (Copy) Boot Entry", L"Creates an identical copy of this entry so you can test different startup settings or sandbox disks safely.", L"Adds a new entry copy (saves an automatic backup first).", Color::CYAN, Color::YELLOW },
            { L"[6] Move Up in Boot Menu Order", L"Moves this entry higher in the startup menu list.", L"Reorders your visible Boot Menu entries.", Color::CYAN, Color::YELLOW },
            { L"[7] Move Down in Boot Menu Order", L"Moves this entry lower in the startup menu list.", L"Reorders your visible Boot Menu entries.", Color::CYAN, Color::YELLOW }
        };

        int w = getConsoleWidth();
        int h = getConsoleHeight();
        bcdTarget = bcd.getStoreDescription();
        drawScreenFrame(envBadge, bcdTarget, L"Edit Boot Entry: " + (ent.description.empty() ? L"(Untitled)" : ent.description));
        int maxMenuH = (h >= 21) ? (std::max)(2, h - 13) : (std::max)(2, h - 7);
        int menuRows = drawMenu(items, esel, 5, 4, maxMenuH, true);
        if (h >= 21) {
            int pRow = 5 + menuRows + 1;
            drawActionInfoPanel(pRow, w, h - pRow - 1,
                                items[static_cast<size_t>(esel)].label,
                                editHelp[static_cast<size_t>(esel)].description,
                                editHelp[static_cast<size_t>(esel)].sideEffect,
                                editHelp[static_cast<size_t>(esel)].sideEffectColor);
        }
        drawFooterTiers(h - 1, w, {
            L" [\x2191\x2193] Move   [Enter] Edit   [1-7] Quick Select   [H] Help   [+/-] Text Size   [Esc] Back",
            L" [\x2191\x2193] Move  [Enter] Edit  [1-7]  [H]elp  [+/-] Font  [Esc] Back"
        });

        auto ev = readKey();
        if (handleFontResizeKey(ev)) continue;

        bool triggerAction = false;
        if (ev.key == Key::UP || ev.key == Key::CHAR_K) {
            esel = (esel - 1 + static_cast<int>(items.size())) % static_cast<int>(items.size());
        } else if (ev.key == Key::DOWN || ev.key == Key::CHAR_J) {
            esel = (esel + 1) % static_cast<int>(items.size());
        } else if (ev.key == Key::HOME) {
            esel = 0;
        } else if (ev.key == Key::END) {
            esel = static_cast<int>(items.size()) - 1;
        } else if (ev.key == Key::PAGE_UP) {
            esel = (std::max)(0, esel - 5);
        } else if (ev.key == Key::PAGE_DOWN) {
            esel = (std::min)(static_cast<int>(items.size()) - 1, esel + 5);
        } else if (ev.key == Key::CHAR_H || ev.ch == L'?') {
            showHelpModal(L"Edit Boot Entry - Help", editHelp);
        } else if (ev.key == Key::ESCAPE || ev.key == Key::CHAR_Q) {
            editing = false;
        } else if (ev.key == Key::ENTER) {
            triggerAction = true;
        } else if (ev.ch >= L'1' && ev.ch <= L'7') {
            esel = ev.ch - L'1';
            triggerAction = true;
        }

        if (triggerAction) {
            switch (esel) {
            case 0: {
                drawScreenFrame(envBadge, bcdTarget,
                                L"Rename Boot Menu Entry (Press [Esc] to cancel):",
                                L" Enter new display name   |   [Esc] Cancel", false);
                moveCursor(5, 4);
                bool cancelled = false;
                std::wstring newDesc = inputString(L"New name: ", 128, ent.description, &cancelled);
                if (!cancelled && !core::trim(newDesc).empty()) {
                    if (bcd::BcdManager::sanitizeDescription(newDesc).empty()) {
                        showModalMessage(L"Invalid Name",
                                         L"Boot menu description contains only unsupported characters.",
                                         Color::YELLOW);
                    } else {
                        bool declined = false;
                        if (runBcdMutationWithBackupGate([&]() { return bcd.updateEntryDescription(ent.identifier, newDesc); }, &declined)) {
                            showModalMessage(L"Updated", L"Boot menu name updated.", Color::GREEN);
                            loadOk = bcd.loadAndParse(mgr, entries);
                        } else if (!declined) {
                            showModalMessage(L"Error", L"Could not update name. See vhdbootmgr.log.", Color::RED);
                        }
                    }
                }
                break;
            }
            case 1: {
                if (ent.isRamdisk) {
                    showModalMessage(L"WinPE / WinRE RAMDisk Entry Protected",
                                     L"This entry boots a WinPE / WinRE RAMDisk image (device ramdisk=...).\n\n"
                                     L"Replacing its target with a VHDX path would corrupt the WinPE/WinRE boot entry. "
                                     L"Press [A] on the Boot Menu screen to add a new VHDX entry instead.",
                                     Color::YELLOW);
                    break;
                }
                std::wstring defRel = ent.vhdRelativePath.empty() ? L"\\vhd\\win11.vhdx" : ent.vhdRelativePath;
                std::wstring newPath;
                if (pickVhdPathWithDiscovery(envBadge, bcdTarget, L"Choose New Virtual Disk Target", defRel, newPath)) {
                    MenuPickerConfig locCfg;
                    locCfg.envBadge = envBadge;
                    locCfg.bcdTarget = bcdTarget;
                    locCfg.subTitle = L"How Should Windows Find This Disk? ([1-2] or Arrows):";
                    locCfg.initialSelected = ent.isLocate ? 0 : 1;
                    locCfg.fixedMaxRowsNoPanel = 4;
                    locCfg.items = {
                        { { L"Auto-Find Drive at Startup (Recommended for USB / Portable)", L"Recommended", Color::GREEN }, L"", L"", L"", Color::CYAN },
                        { { L"Specific Drive Letter Only (e.g. C: / D:)",                  L"Fixed Drive", Color::CYAN },  L"", L"", L"", Color::CYAN }
                    };
                    locCfg.footerTiers = {
                        L" [\x2191\x2193] Move   [Enter/1-2] Select   [+/-] Text Size   [Esc] Cancel",
                        L" [Enter/1-2] Select  [+/-] Font  [Esc] Cancel"
                    };
                    const int locPick = runMenuPicker(locCfg);
                    if (locPick >= 0) {
                        const bool chosenLoc = (locPick == 0);
                        wchar_t drv = 0;
                        if (chosenLoc || promptFixedDriveLetterIfNeeded(envBadge, bcdTarget, newPath, drv)) {
                            bool declined = false;
                            if (runBcdMutationWithBackupGate([&]() { return bcd.updateEntryDevice(ent.identifier, newPath, chosenLoc, drv); }, &declined)) {
                                showModalMessage(L"Updated", L"Boot target virtual disk path updated!", Color::GREEN);
                                wchar_t checkDrv = chosenLoc ? 0 : drv;
                                checkAndPromptReadOnlyVhd(newPath, checkDrv);
                                loadOk = bcd.loadAndParse(mgr, entries);
                            } else if (!declined) {
                                showModalMessage(L"Error", L"Could not update boot disk path. See vhdbootmgr.log.", Color::RED);
                            }
                        }
                    }
                }
                break;
            }
            case 2: {
                bool nextHal = !ent.detectHal;
                if (confirmAction(std::wstring(nextHal ? L"Turn ON" : L"Turn OFF") +
                                  L" automatic hardware detection on startup for \"" + ent.description + L"\"?\n\n"
                                  L"Recommended if booting this virtual disk on different PCs.\n"
                                  L"(Automatically saves a backup of your Boot Menu first.)")) {
                    bool declined = false;
                    if (runBcdMutationWithBackupGate([&]() { return bcd.toggleDetectHal(ent.identifier, nextHal); }, &declined)) {
                        loadOk = bcd.loadAndParse(mgr, entries);
                    } else if (!declined) {
                        showModalMessage(L"Error", L"Could not update hardware detection setting.", Color::RED);
                    }
                }
                break;
            }
            case 3: {
                auto nextPol = (ent.menuPolicy == bcd::BootMenuPolicy::LEGACY)
                               ? bcd::BootMenuPolicy::STANDARD
                               : bcd::BootMenuPolicy::LEGACY;
                std::wstring polName = (nextPol == bcd::BootMenuPolicy::LEGACY)
                                       ? L"Classic Text Menu (F8 Safe Mode Enabled)"
                                       : L"Modern Blue Boot Menu";
                if (confirmAction(L"Switch \"" + ent.description + L"\" to:\n" + polName + L"?\n\n"
                                  L"(Automatically saves a backup of your Boot Menu first.)")) {
                    bool declined = false;
                    if (runBcdMutationWithBackupGate([&]() { return bcd.toggleBootMenuPolicy(ent.identifier, nextPol); }, &declined)) {
                        loadOk = bcd.loadAndParse(mgr, entries);
                    } else if (!declined) {
                        showModalMessage(L"Error", L"Could not update boot menu style.", Color::RED);
                    }
                }
                break;
            }
            case 4: {
                drawScreenFrame(envBadge, bcdTarget,
                                L"Duplicate Boot Entry (Press [Esc] to cancel):",
                                L" Enter name for the copied entry   |   [Esc] Cancel", false);
                moveCursor(5, 4);
                bool cancelled = false;
                std::wstring copyDesc = inputString(L"Copy name: ", 128, ent.description + L" (Copy)", &cancelled);
                if (!cancelled && !core::trim(copyDesc).empty()) {
                    if (bcd::BcdManager::sanitizeDescription(copyDesc).empty()) {
                        showModalMessage(L"Invalid Name",
                                         L"Boot menu description contains only unsupported characters.",
                                         Color::YELLOW);
                    } else {
                        std::wstring copiedGuid;
                        bool declined = false;
                        if (runBcdMutationWithBackupGate([&]() { return bcd.copyEntry(ent.identifier, copyDesc, copiedGuid); }, &declined)) {
                            // Also add duplicated entry to display order if user confirms
                            if (confirmAction(L"Boot entry copied successfully.\nAdd this copy to the visible startup Boot Menu?")) {
                                std::vector<std::wstring> order = mgr.displayOrder;
                                order.push_back(copiedGuid);
                                bool ordDeclined = false;
                                if (!runBcdMutationWithBackupGate([&]() { return bcd.setDisplayOrder(order); }, &ordDeclined) && !ordDeclined) {
                                    showModalMessage(L"Partial Success",
                                                     L"Entry copied, but could not add it to the visible Boot Menu order.",
                                                     Color::YELLOW);
                                }
                            }
                            loadOk = bcd.loadAndParse(mgr, entries);
                            targetId = copiedGuid;
                        } else if (!declined) {
                            showModalMessage(L"Error", L"Could not duplicate boot entry. See vhdbootmgr.log.", Color::RED);
                        }
                    }
                }
                break;
            }
            case 5: // Move Up
            case 6: { // Move Down
                bool moveUp = (esel == 5);
                int pos = ent.displayOrderIndex;
                if (pos < 0 || pos >= static_cast<int>(mgr.displayOrder.size())) {
                    if (confirmAction(L"This entry is currently hidden from the startup Boot Menu.\nAdd it to the visible menu list now?")) {
                        std::vector<std::wstring> nextOrder = mgr.displayOrder;
                        nextOrder.push_back(ent.identifier);
                        bool declined = false;
                        if (runBcdMutationWithBackupGate([&]() { return bcd.setDisplayOrder(nextOrder); }, &declined)) {
                            loadOk = bcd.loadAndParse(mgr, entries);
                        } else if (!declined) {
                            showModalMessage(L"Error", L"Could not update Boot Menu order. See vhdbootmgr.log.", Color::RED);
                        }
                    }
                    break;
                }
                if (mgr.displayOrder.size() < 2) {
                    showModalMessage(L"Notice", L"Need at least 2 entries on the Boot Menu to reorder them.", Color::YELLOW);
                    break;
                }
                int swapPos = moveUp ? (pos - 1) : (pos + 1);
                if (swapPos < 0 || swapPos >= static_cast<int>(mgr.displayOrder.size())) {
                    showModalMessage(L"Notice", moveUp ? L"Entry is already at the top of the Boot Menu." : L"Entry is already at the bottom of the Boot Menu.", Color::CYAN);
                    break;
                }
                std::vector<std::wstring> nextOrder = mgr.displayOrder;
                std::swap(nextOrder[static_cast<size_t>(pos)], nextOrder[static_cast<size_t>(swapPos)]);
                bool declined = false;
                if (runBcdMutationWithBackupGate([&]() { return bcd.setDisplayOrder(nextOrder); }, &declined)) {
                    loadOk = bcd.loadAndParse(mgr, entries);
                } else if (!declined) {
                    showModalMessage(L"Error", L"Could not update Boot Menu order. See vhdbootmgr.log.", Color::RED);
                }
                break;
            }
            default:
                break;
            }
        }
    }
}

void runBackupRestoreSubmenu(const std::wstring& envBadge, std::wstring& bcdTarget,
                             bcd::BcdBootMgr& mgr, std::vector<bcd::BcdEntry>& entries,
                             bool& loadOk)
{
    auto& bcd = bcd::BcdManager::instance();
    bool inMenu = true;
    int sel = 0;

    auto makeManualBackupFileName = []() -> std::wstring {
        auto now = std::chrono::system_clock::now();
        std::time_t tt = std::chrono::system_clock::to_time_t(now);
        std::tm localTm{};
        localtime_s(&localTm, &tt);
        std::wstringstream ss;
        ss << L"manual_" << std::put_time(&localTm, L"%Y%m%d_%H%M%S") << L".bcd.bak";
        return ss.str();
    };

    while (inMenu) {
        bcdTarget = bcd.getStoreDescription();
        auto backups = bcd.listBackups();
        std::vector<MenuItem> items;
        items.push_back({ L"Save New Quick Backup Now (Backups Folder)", L"Quick Save", Color::GREEN });
        for (const auto& b : backups) {
            items.push_back({ L"Restore: " + b.fileName, b.timestampStr, Color::YELLOW });
        }
        if (sel >= static_cast<int>(items.size())) sel = static_cast<int>(items.size()) - 1;
        if (sel < 0) sel = 0;

        int w = getConsoleWidth();
        int h = getConsoleHeight();
        drawScreenFrame(envBadge, bcdTarget,
                        L"Boot Menu Backup & Restore (" + std::to_wstring(backups.size()) + L" backups saved):");

        int maxMenuH = (h >= 20) ? (std::max)(2, h - 14) : (std::max)(2, h - 7);
        int rowsDrawn = drawMenu(items, sel, 5, 4, maxMenuH, true);

        if (h >= 20) {
            int pRow = 5 + rowsDrawn + 1;
            if (sel == 0) {
                drawActionInfoPanel(pRow, w, h - pRow - 1,
                                    L"Save Quick Backup Now",
                                    L"Exports a timestamped backup inside the app's backups/ folder ([2]-[9] show the latest 8 for 1-key restore). Press [S] to save to any custom folder/file, or [L] to load a manual backup file.",
                                    L"Safe read-only snapshot. Does not alter your active Boot Menu.",
                                    Color::GREEN);
            } else {
                const auto& b = backups[static_cast<size_t>(sel - 1)];
                drawActionInfoPanel(pRow, w, h - pRow - 1,
                                    L"Restore: " + b.fileName,
                                    L"Saved: " + b.timestampStr + L"   |   File: " + b.filePath,
                                    L"Saves a safety backup of your current Boot Menu first, then replaces it. Or use [S] Save As / [L] Load File.",
                                    Color::YELLOW);
            }
        }

        drawFooterTiers(h - 1, w, {
            L" [\x2191\x2193] Move   [Enter/1-9] Quick Backup/Restore   [S] Save to Location   [L] Load File   [H] Help   [+/-] Text Size   [Esc] Back",
            L" [Enter/1-9] Run   [S] Save As   [L] Load File   [H] Help   [Esc] Back"
        });

        auto ev = readKey();
        if (handleFontResizeKey(ev)) continue;

        bool activate = false;
        if (ev.key == Key::UP || ev.key == Key::CHAR_K) {
            sel = (sel - 1 + static_cast<int>(items.size())) % static_cast<int>(items.size());
        } else if (ev.key == Key::DOWN || ev.key == Key::CHAR_J) {
            sel = (sel + 1) % static_cast<int>(items.size());
        } else if (ev.key == Key::HOME) {
            sel = 0;
        } else if (ev.key == Key::END) {
            sel = static_cast<int>(items.size()) - 1;
        } else if (ev.key == Key::PAGE_UP) {
            sel = (std::max)(0, sel - 5);
        } else if (ev.key == Key::PAGE_DOWN) {
            sel = (std::min)(static_cast<int>(items.size()) - 1, sel + 5);
        } else if (ev.key == Key::ESCAPE || ev.key == Key::CHAR_Q) {
            inMenu = false;
        } else if (ev.key == Key::CHAR_H || ev.ch == L'?') {
            showHelpModal(L"Boot Menu Backup & Restore Help", {
                {
                    L"[1] Quick Save & [2-9] Latest 8 Backups",
                    L"Press [1] to save an automatic timestamped backup, or [2]-[9] to quickly restore any of the 8 newest backups (scroll down for older ones).",
                    L"Automatic backups are stored next to vhdbootmgr.exe (or %TEMP% on read-only media).",
                    Color::GREEN, Color::GREEN
                },
                {
                    L"[S] Save Backup to Manual Location",
                    L"Export the current Boot Menu to any folder or custom file path (e.g. USB drive, desktop, or D:\\my_boot.bcd.bak). Paste paths with Ctrl+V or Right-Click.",
                    L"Non-destructive; asks before overwriting an existing file.",
                    Color::CYAN, Color::GREEN
                },
                {
                    L"[L] Load & Restore Backup from Manual File",
                    L"Restore Boot Menu settings from any saved .bcd or .bcd.bak file at a custom location.",
                    L"Saves an automatic safety backup of your current Boot Menu first before restoring.",
                    Color::YELLOW, Color::YELLOW
                }
            });
        } else if (ev.ch == L's' || ev.ch == L'S') {
            drawScreenFrame(envBadge, bcdTarget,
                            L"Save Boot Menu Backup to Manual Location (Press [Esc] to cancel):",
                            L" Enter destination file or folder path   |   [Ctrl+V / Right-Click] Paste   |   [Esc] Cancel",
                            false);
            int infoRows = drawWrappedText(5, 4, (std::max)(3, w - 8), (std::min)(3, (std::max)(0, (h - 2) - 5)),
                                           L"Target Boot Menu: " + bcdTarget +
                                           L"\nEnter a full file path (e.g. D:\\backups\\boot_backup.bcd.bak) or folder path (e.g. D:\\backups). Use Ctrl+V or Right-Click to paste.",
                                           Color::WHITE);
            int promptRow = std::clamp<int>(5 + infoRows + 1, 5, (std::max)(5, h - 3));
            clearArea(promptRow, h - 2);
            moveCursor(promptRow, 4);
            bool sCancelled = false;
            std::wstring rawDest = inputString(L"Save backup path: ", 260, L"", &sCancelled);
            std::wstring finalDest = core::normalizeDriveRootInput(core::stripQuotesAndTrim(rawDest));
            if (sCancelled || finalDest.empty()) continue;

            std::error_code ec;
            bool endsWithSep = (finalDest.back() == L'\\' || finalDest.back() == L'/');
            std::filesystem::path destFs(finalDest);
            if (endsWithSep || (std::filesystem::is_directory(destFs, ec) && !ec)) {
                finalDest = (destFs / makeManualBackupFileName()).lexically_normal().wstring();
                destFs = std::filesystem::path(finalDest);
            } else {
                finalDest = destFs.lexically_normal().wstring();
                destFs = std::filesystem::path(finalDest);
            }

            if (std::filesystem::exists(destFs, ec) && !ec) {
                if (!confirmAction(L"A file already exists at this location:\n" + finalDest +
                                   L"\n\nOverwrite it with a new Boot Menu backup?",
                                   L"Overwrite", L"Cancel")) {
                    continue;
                }
            }

            std::wstring backupErr;
            if (bcd.createBackupToFile(finalDest, &backupErr)) {
                showModalMessage(L"Manual Backup Saved", L"Boot Menu backup saved to:\n" + finalDest, Color::GREEN);
            } else {
                showModalMessage(L"Backup Failed",
                                 backupErr.empty() ? L"Could not save Boot Menu backup. See vhdbootmgr.log." : backupErr,
                                 Color::RED);
            }
        } else if (ev.ch == L'l' || ev.ch == L'L') {
            drawScreenFrame(envBadge, bcdTarget,
                            L"Load & Restore Backup from Manual File (Press [Esc] to cancel):",
                            L" Enter backup file path to restore   |   [Ctrl+V / Right-Click] Paste   |   [Esc] Cancel",
                            false);
            int infoRows = drawWrappedText(5, 4, (std::max)(3, w - 8), (std::min)(3, (std::max)(0, (h - 2) - 5)),
                                           L"Target Boot Menu: " + bcdTarget +
                                           L"\nEnter the full path to a saved .bcd or .bcd.bak file. Use Ctrl+V or Right-Click to paste.",
                                           Color::WHITE);
            int promptRow = std::clamp<int>(5 + infoRows + 1, 5, (std::max)(5, h - 3));
            clearArea(promptRow, h - 2);
            moveCursor(promptRow, 4);
            bool lCancelled = false;
            std::wstring rawSrc = inputString(L"Backup file path: ", 260, L"", &lCancelled);
            std::wstring srcPath = core::stripQuotesAndTrim(rawSrc);
            if (lCancelled || srcPath.empty()) continue;

            std::error_code ec;
            std::filesystem::path srcFs(srcPath);
            if (!std::filesystem::is_regular_file(srcFs, ec) || ec) {
                showModalMessage(L"File Not Found",
                                 L"Backup file does not exist or is not a readable file:\n" + srcPath,
                                 Color::YELLOW);
                continue;
            }
            srcPath = srcFs.lexically_normal().wstring();

            if (confirmAction(L"Restore Boot Menu settings from:\n" + srcPath + L"\n\n"
                              L"Target Boot Menu: " + bcdTarget + L"\n"
                              L"Saves a safety backup of your current settings first, then restores this file.",
                              L"Restore", L"Cancel")) {
                bool declined = false;
                if (runBcdMutationWithBackupGate([&]() { return bcd.restoreBackup(srcPath); }, &declined)) {
                    loadOk = bcd.loadAndParse(mgr, entries);
                    showModalMessage(L"Restored", L"Boot Menu settings restored from:\n" + srcPath, Color::GREEN);
                } else if (!declined) {
                    showModalMessage(L"Restore Failed",
                                     L"Could not restore Boot Menu from:\n" + srcPath +
                                     L"\nMake sure it is a valid BCD backup file. See vhdbootmgr.log.",
                                     Color::RED);
                }
            }
        } else if (ev.key == Key::ENTER) {
            activate = true;
        } else if (ev.ch >= L'1' && ev.ch <= L'9') {
            int digitIdx = ev.ch - L'1';
            if (digitIdx < static_cast<int>(items.size())) {
                sel = digitIdx;
                activate = true;
            }
        }

        if (activate) {
            if (sel == 0) {
                std::wstring outPath;
                if (bcd.createBackup(outPath)) {
                    showModalMessage(L"Backup Saved", L"Boot Menu backup saved to:\n" + outPath, Color::GREEN);
                } else {
                    showModalMessage(L"Error", L"Could not save Boot Menu backup. See vhdbootmgr.log.", Color::RED);
                }
            } else {
                const auto& b = backups[static_cast<size_t>(sel - 1)];
                if (confirmAction(L"Restore Boot Menu settings from \"" + b.fileName + L"\"?\n\n"
                                  L"Target: " + bcdTarget + L"\n"
                                  L"Note: Saves a safety backup of your current settings first, then restores this copy.",
                                  L"Restore", L"Cancel")) {
                    bool declined = false;
                    if (runBcdMutationWithBackupGate([&]() { return bcd.restoreBackup(b.filePath); }, &declined)) {
                        loadOk = bcd.loadAndParse(mgr, entries);
                        showModalMessage(L"Restored", L"Boot Menu settings restored from:\n" + b.fileName, Color::GREEN);
                    } else if (!declined) {
                        showModalMessage(L"Restore Failed", L"Could not restore backup. See vhdbootmgr.log.", Color::RED);
                    }
                }
            }
        }
    }
}

} // namespace

void runBcdManagerMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, std::wstring& bcdTarget) {
    auto& bcd = bcd::BcdManager::instance();
    bcd::BcdBootMgr mgr;
    std::vector<bcd::BcdEntry> entries;
    bool loadOk = bcd.loadAndParse(mgr, entries);

    int selected = 0;
    int scrollOffset = 0;
    bool inBcd = true;

    while (inBcd) {
        if (entries.empty()) {
            selected = 0;
            scrollOffset = 0;
        } else {
            selected = std::clamp<int>(selected, 0, static_cast<int>(entries.size()) - 1);
        }

        int w = getConsoleWidth();
        int h = getConsoleHeight();
        bcdTarget = bcd.getStoreDescription();
        drawScreenFrame(envBadge, bcdTarget,
                        loadOk
                            ? (L"Boot Menu & Startup Entries (Menu Wait Time: " + std::to_wstring(mgr.timeout) + L"s)")
                            : L"Boot Menu & Startup Entries (Could not load settings)");

        int listStartRow = 5;
        int panelReserve = (!entries.empty() && h >= 21) ? 6 : ((!entries.empty() && h >= 18) ? 3 : 0);
        int maxRows = (std::max)(1, h - 7 - panelReserve);

        if (!entries.empty()) {
            if (selected < scrollOffset) scrollOffset = selected;
            if (selected >= scrollOffset + maxRows) scrollOffset = selected - maxRows + 1;
            int maxOff = (std::max)(0, static_cast<int>(entries.size()) - maxRows);
            scrollOffset = std::clamp<int>(scrollOffset, 0, maxOff);
        }

        if (entries.empty()) {
            int msgRows = 0;
            int emptyAvailRows = (std::max)(1, (h - 1) - listStartRow);
            if (!loadOk) {
                if (sysInfo.isWinPE && bcd.getStoreType() == bcd::StoreType::ACTIVE_SYSTEM) {
                    msgRows = drawWrappedText(listStartRow, 6, (std::max)(3, w - 8), (std::min)(5, emptyAvailRows),
                                              L"No Active System Boot Menu exists in this WinPE environment yet (normal on a blank disk).\n"
                                              L"Press [S] to open an External EFI partition or .bcd file, or return to [2] Install Windows / [5] Drive Setup.",
                                              Color::YELLOW);
                } else {
                    msgRows = drawWrappedText(listStartRow, 6, (std::max)(3, w - 8), (std::min)(4, emptyAvailRows),
                                              L"Failed to query this BCD store (check Administrator privileges or store path; see vhdbootmgr.log).",
                                              Color::RED);
                }
            } else {
                msgRows = drawWrappedText(listStartRow, 6, (std::max)(3, w - 8), (std::min)(3, emptyAvailRows),
                                          L"No boot entries yet (clean 0-entry Windows Boot Manager) — press [A] to add a VHD/VHDX entry or [S] to switch stores.",
                                          Color::YELLOW);
            }
            for (int r = listStartRow + msgRows; r <= h - 2; ++r) {
                clearLine(r);
            }
        } else {
            int rowBudget = (std::max)(4, w - 6);
            int contentBudget = (std::max)(1, rowBudget - 2);
            int badgeReserve = (rowBudget >= 64) ? 29 : ((rowBudget >= 40) ? 16 : ((rowBudget >= 24) ? 6 : 0));
            int descCol = (contentBudget >= 9) ? (std::max)(3, (std::min)(24, rowBudget / 3)) : contentBudget;
            int devCol  = (contentBudget - descCol >= 3)
                          ? (std::max)(3, (std::min)(28, contentBudget - descCol - badgeReserve))
                          : 0;
            int badgesBudget = (std::max)(0, contentBudget - descCol - devCol);

            moveCursor(4, 4);
            setColor(Color::CYAN);
            auto fitBcdHdr = [](const std::wstring& s, int colW) {
                int used = 0;
                std::wstring c = clipToDisplayCells(s, (std::max)(1, colW - 1), &used);
                if (used < colW) c.append(static_cast<size_t>(colW - used), L' ');
                return c;
            };
            std::wstring bhdr = L"  " + fitBcdHdr(L"Menu Name", descCol);
            if (devCol > 0) bhdr += fitBcdHdr((devCol >= 14) ? L"Disk Location" : L"Disk", devCol);
            if (badgesBudget >= 2) bhdr += L"Status";
            writePadded(bhdr, rowBudget);
            resetColor();

            for (int row = 0; row < maxRows; ++row) {
                int i = scrollOffset + row;
                moveCursor(listStartRow + row, 4);
                if (i >= 0 && i < static_cast<int>(entries.size())) {
                    const auto& ent = entries[static_cast<size_t>(i)];

                    if (i == selected) {
                        setColor(Color::CYAN);
                        writeConsole(L"> ");
                    } else {
                        writeConsole(L"  ");
                    }

                    std::wstring desc = ent.description.empty() ? L"(Untitled)" : ent.description;
                    writePadded(desc, descCol, (i == selected) ? Color::BRIGHT_WHITE : Color::WHITE);
                    if (devCol > 0) {
                        writePadded(formatFriendlyDevice(ent), devCol, ent.isLocate ? Color::GREEN : Color::DEFAULT);
                    }

                    if (badgesBudget > 0) {
                        int badgesLen = 0;
                        auto tryWriteBadge = [&](const std::wstring& tag, Color col) {
                            if (badgesLen + static_cast<int>(tag.size()) <= badgesBudget) {
                                setColor(col);
                                writeConsole(tag);
                                badgesLen += static_cast<int>(tag.size());
                            }
                        };
                        if (ent.displayOrderIndex >= 0) {
                            tryWriteBadge(L"#" + std::to_wstring(ent.displayOrderIndex + 1) + L" ", Color::DEFAULT);
                        }
                        if (ent.isDefault) tryWriteBadge(L"[DEFAULT] ", Color::CYAN);
                        if (ent.isCurrent) tryWriteBadge(L"[CURRENT] ", Color::GREEN);
                        if (ent.menuPolicy == bcd::BootMenuPolicy::LEGACY) tryWriteBadge(L"[Classic] ", Color::YELLOW);
                        if (ent.detectHal) tryWriteBadge(L"[Auto-HW] ", Color::GREEN);
                        resetColor();

                        int rem = badgesBudget - badgesLen;
                        if (rem > 0) {
                            writeConsole(std::wstring(static_cast<size_t>(rem), L' '));
                        }
                    }
                } else {
                    clearLine(listStartRow + row);
                }
            }

            if (panelReserve > 0 && selected >= 0 && selected < static_cast<int>(entries.size())) {
                const auto& sel = entries[static_cast<size_t>(selected)];
                std::wstring polLabel = (sel.menuPolicy == bcd::BootMenuPolicy::LEGACY) ? L"Classic Text (F8 Enabled)"
                                      : ((sel.menuPolicy == bcd::BootMenuPolicy::STANDARD) ? L"Modern Blue" : L"System Default");
                int pRow = listStartRow + maxRows + 1;
                if (panelReserve >= 6 && pRow + 5 <= h - 1) {
                    std::wstring summaryDesc = L"Disk: " + formatFriendlyDevice(sel) +
                                               L"  |  Menu Style: " + polLabel +
                                               L"  |  Auto-Hardware: " + (sel.detectHal ? L"On" : L"Off");
                    std::wstring statusNote = sel.isCurrent
                        ? L"Currently running Windows entry (protected from deletion). Press [E] or [Enter] to view/edit."
                        : (sel.isDefault
                            ? L"Default startup OS when your PC turns on. Press [E] Edit, [B] Restart Into, or [H] Help."
                            : L"Press [Enter] or [E] to edit/reorder, [D] to make Default, [B] to Restart Into, or [H] Help.");
                    drawActionInfoPanel(pRow, w, h - pRow - 1,
                                        sel.description.empty() ? L"(Untitled Entry)" : sel.description,
                                        summaryDesc,
                                        statusNote,
                                        sel.isDefault ? Color::CYAN : Color::GREEN);
                } else {
                    std::wstring detail = L"Selected: " + (sel.description.empty() ? L"(Untitled)" : sel.description)
                                        + L"  [" + polLabel + L"]"
                                        + L"\nLocation: " + formatFriendlyDevice(sel);
                    drawWrappedText(listStartRow + maxRows, 4, (std::max)(3, w - 8), panelReserve, detail, Color::CYAN, 10);
                }
            }
        }

        drawFooterTiers(h - 1, w, {
            L" [S]Store  [A]Add  [E]Edit  [D]Default  [T]Wait Time  [L]Boot Style  [B]Boot Once  [X]Del  [U]Backup  [H]elp  [Esc]",
            L" [S]Store [A]Add [E]Edit [D]Default [T]Time [L]Style [B]Boot [X]Del [U]Bkup [H]elp [F5] [Esc]",
            L" [S]Str [A]Add [E]Edt [D]Def [T]Tm [L]Sty [B]Bt [X]Del [U]Bk [H]lp [Esc]"
        });

        auto ev = readKey();
        auto reloadKeepSelection = [&](const std::wstring& preferGuid) {
            loadOk = bcd.loadAndParse(mgr, entries);
            if (!preferGuid.empty()) {
                for (size_t k = 0; k < entries.size(); ++k) {
                    if (_wcsicmp(entries[k].identifier.c_str(), preferGuid.c_str()) == 0) {
                        selected = static_cast<int>(k);
                        return;
                    }
                }
            }
            if (!entries.empty()) {
                selected = std::clamp<int>(selected, 0, static_cast<int>(entries.size()) - 1);
            } else {
                selected = 0;
            }
        };

        auto showBcdHelp = [&]() {
            std::vector<HelpEntry> bcdHelp = {
                {
                    L"[S] Switch Target Boot Menu (Store)",
                    L"Choose between this PC's active Boot Menu, another drive's EFI boot partition, or a saved .bcd file.",
                    L"Temporarily opens any external EFI partition while viewing/editing it.",
                    Color::CYAN, Color::GREEN
                },
                {
                    L"[A] Add Virtual Disk to Boot Menu",
                    L"Creates a new startup option for a .vhdx or Windows 7 .vhd disk (with automatic drive search or fixed letter).",
                    L"Saves a backup first, adds the new boot menu option, and checks if Read-Only protection blocks booting.",
                    Color::GREEN, Color::YELLOW
                },
                {
                    L"[Enter / E] Edit Boot Entry & Order",
                    L"Rename an entry, change its virtual disk path, toggle hardware auto-detection or Classic F8 style, copy, or reorder.",
                    L"Automatically saves a backup before each change.",
                    Color::CYAN, Color::YELLOW
                },
                {
                    L"[D] Make Default OS   |   [T] Set Menu Wait Time",
                    L"[D] Sets which Windows starts automatically. [T] Sets how long the Boot Menu waits (0-9999 seconds).",
                    L"Automatically saves a backup first, then updates startup menu defaults.",
                    Color::YELLOW, Color::YELLOW
                },
                {
                    L"[L] Classic Text Boot Menu (F8 Safe Mode)",
                    L"Switches the default Windows entry to the fast text-mode boot menu with classic F8 Safe Mode support.",
                    L"Automatically saves a backup first, then replaces the slower modern blue menu screen.",
                    Color::YELLOW, Color::YELLOW
                },
                {
                    L"[B] Restart Once into Selected Entry",
                    L"Boots directly into the highlighted OS on the very next restart without changing your normal default OS.",
                    L"Caution: Saves a backup, sets a one-time boot target, and immediately restarts Windows!",
                    Color::RED, Color::RED
                },
                {
                    L"[U] Backup & Restore   |   [X] Delete Entry",
                    L"[U] Manually save or restore Boot Menu backups. [X] Permanently removes the selected menu entry.",
                    L"[U] Restoring overwrites current settings after saving a safety copy. [X] Permanently deletes the entry.",
                    Color::RED, Color::RED
                }
            };
            showHelpModal(L"Boot Menu & Startup Options - Help", bcdHelp);
        };

        switch (ev.key) {
        case Key::UP: case Key::CHAR_K:
            if (!entries.empty()) {
                selected = (selected - 1 + static_cast<int>(entries.size())) % static_cast<int>(entries.size());
            }
            break;
        case Key::DOWN: case Key::CHAR_J:
            if (!entries.empty()) {
                selected = (selected + 1) % static_cast<int>(entries.size());
            }
            break;
        case Key::HOME:
            if (!entries.empty()) selected = 0;
            break;
        case Key::END:
            if (!entries.empty()) selected = static_cast<int>(entries.size()) - 1;
            break;
        case Key::PAGE_UP:
            if (!entries.empty()) selected = (std::max)(0, selected - 5);
            break;
        case Key::PAGE_DOWN:
            if (!entries.empty()) selected = (std::min)(static_cast<int>(entries.size()) - 1, selected + 5);
            break;
        case Key::ESCAPE: case Key::CHAR_Q:
            inBcd = false;
            break;
        case Key::F5:
            reloadKeepSelection(!entries.empty() ? entries[static_cast<size_t>(selected)].identifier : L"");
            break;
        case Key::CHAR_H:
            showBcdHelp();
            break;
        case Key::ENTER:
            if (!entries.empty()) {
                std::wstring selId = entries[static_cast<size_t>(selected)].identifier;
                runEditEntrySubmenu(envBadge, bcdTarget, mgr, entries, selected, loadOk, selId);
                reloadKeepSelection(selId);
            }
            break;
        case Key::ZOOM_IN:
        case Key::ZOOM_OUT:
        case Key::OTHER:
            if (handleFontResizeKey(ev)) {
                break;
            }
            if (ev.ch == L'?') {
                showBcdHelp();
            } else if (ev.ch == L's' || ev.ch == L'S') {
                auto esps = disk::enumerateBootStorePartitions(true);
                MenuPickerConfig storeCfg;
                storeCfg.envBadge = envBadge;
                storeCfg.bcdTarget = bcdTarget;
                storeCfg.targetContext = L"Active Target: " + bcdTarget;
                storeCfg.subTitle = L"Select Target Boot Menu Store ([1-9] or Arrows):";
                storeCfg.maxRowsWithPanelOffset = 13;
                storeCfg.maxRowsWithoutPanelOffset = 7;
                storeCfg.panelMinHeight = 19;
                storeCfg.footerTiers = {
                    L" [\x2191\x2193] Move   [Enter/1-9] Select Store   [+/-] Text Size   [Esc] Cancel",
                    L" [Enter/1-9] Select  [+/-] Font  [Esc] Cancel"
                };

                bool activeIsCur = (bcd.getStoreType() == bcd::StoreType::ACTIVE_SYSTEM);
                if (sysInfo.isWinPE) {
                    storeCfg.items.push_back({
                        { L"Active System Boot Menu (WinPE RAMDisk / Boot Media)", activeIsCur ? L"Current (WinPE)" : L"WinPE Only", Color::YELLOW },
                        L"",
                        L"In WinPE, this points to WinPE's temporary RAMDisk or boot-media BCD — NOT your target PC's installed Windows Boot Menu.",
                        L"Use an External EFI option below to manage a real drive's Boot Menu.",
                        Color::YELLOW
                    });
                } else {
                    storeCfg.items.push_back({
                        { L"Active System Boot Menu (This PC's Running Boot Store)", activeIsCur ? L"Current" : L"Recommended", Color::GREEN },
                        L"",
                        L"Manages the active Boot Menu used when this PC turns on (automatically backed up before any change).",
                        L"No Boot Menu changes made until you add/edit entries.",
                        Color::GREEN
                    });
                }
                for (const auto& esp : esps) {
                    if (esp.isActiveLockedBcd) {
                        storeCfg.items.push_back({
                            { L"Disk " + std::to_wstring(esp.diskNumber) + L" — " + esp.diskModel + L" | Part " +
                              std::to_wstring(esp.partitionNumber) + L" (" + core::formatBytes(esp.sizeBytes) +
                              (esp.isMbrBootStore ? L" MBR Boot) - Live Store" : L" EFI) - Live Store"),
                              L"Use Option 1", Color::CYAN },
                            L"Target: Disk " + std::to_wstring(esp.diskNumber) + L" — " + esp.diskModel +
                            L" | Part " + std::to_wstring(esp.partitionNumber) +
                            (esp.isMbrBootStore ? L" (Live System MBR Boot)" : L" (Live System EFI)"),
                            L"This is the live boot partition currently booting Windows. Selecting it switches safely to Option [1] Active System Boot Menu.",
                            L"No Boot Menu changes made until you add/edit entries.",
                            Color::GREEN
                        });
                    } else {
                        std::wstring ltrNote = esp.currentDriveLetter ? (std::wstring(1, esp.currentDriveLetter) + L":") : L"Hidden";
                        std::wstring storePrefix = esp.isMbrBootStore ? L"External MBR Boot: Disk " : L"External EFI: Disk ";
                        std::wstring storeTag = esp.isMbrBootStore ? L"MBR BIOS" : L"External EFI";
                        std::wstring storeSub = esp.isMbrBootStore ? L" MBR \\Boot\\BCD)" : L" EFI)";
                        std::wstring descNote = esp.isMbrBootStore
                            ? L"Opens this external Legacy BIOS MBR partition's \\Boot\\BCD menu (prompts to initialize a clean 0-entry store if empty), then hides the letter when done."
                            : L"Opens this external drive's EFI Boot Menu for viewing/editing (prompts to initialize a clean 0-entry store if empty), then hides the letter when done.";
                        storeCfg.items.push_back({
                            { storePrefix + std::to_wstring(esp.diskNumber) + L" — " + esp.diskModel +
                              L" | Part " + std::to_wstring(esp.partitionNumber) + L" (" + core::formatBytes(esp.sizeBytes) + L", " + ltrNote + L")",
                              storeTag, esp.isMbrBootStore ? Color::CYAN : Color::YELLOW },
                            L"Target: Disk " + std::to_wstring(esp.diskNumber) + L" — " + esp.diskModel +
                            L" | Part " + std::to_wstring(esp.partitionNumber) + L" (" + core::formatBytes(esp.sizeBytes) + storeSub,
                            descNote,
                            L"Non-destructive; host NVRAM and other OS folders stay untouched.",
                            Color::GREEN
                        });
                    }
                }
                storeCfg.items.push_back({
                    { L"Open Custom Boot Menu File (.bcd)...", L"File", Color::CYAN },
                    L"",
                    L"Open a standalone .bcd file saved on disk or from a backup.",
                    L"No Boot Menu changes made until you add/edit entries.",
                    Color::GREEN
                });

                const int storeSel = runMenuPicker(storeCfg);
                if (storeSel >= 0) {
                    bcd::StoreSelectionSnapshot prevSnapshot = bcd.getStoreSelection();
                    bool switched = false;
                    bool committedSwitch = false;
                    bool userCancelledInit = false;
                    bool handledInitFailure = false;
                    if (storeSel == 0) {
                        switched = bcd.selectActiveSystemStore();
                        committedSwitch = true;
                    } else if (storeSel <= static_cast<int>(esps.size())) {
                        const auto& esp = esps[static_cast<size_t>(storeSel - 1)];
                        std::wstring espCtx = L"Target: Disk " + std::to_wstring(esp.diskNumber) + L" — " + esp.diskModel +
                                              L" | Part " + std::to_wstring(esp.partitionNumber) +
                                              (esp.isMbrBootStore ? L": MBR Boot (" : L": EFI System (") +
                                              core::formatBytes(esp.sizeBytes) + L", " +
                                              (esp.currentDriveLetter ? (std::wstring(1, esp.currentDriveLetter) + L":") : L"Hidden") + L")";
                        if (esp.isActiveLockedBcd) {
                            switched = bcd.selectActiveSystemStore();
                            committedSwitch = true;
                            showModalMessage(L"Active System Boot Menu",
                                             espCtx + L"\n\nHolds the live boot partition for your running Windows.\n"
                                             L"Switched cleanly to [1] Active System Boot Menu so edits apply safely.",
                                             Color::CYAN);
                        } else {
                            switched = bcd.selectExternalBootStore(esp.volumeDevicePath,
                                                                   static_cast<int>(esp.diskNumber),
                                                                   static_cast<int>(esp.partitionNumber),
                                                                   esp.isMbrBootStore);
                            committedSwitch = true;
                            if (!switched && bcd.wasLastStoreMissingBcd()) {
                                std::wstring kindPrompt = esp.isMbrBootStore
                                    ? L"This MBR Boot partition does not have a Windows Boot Manager (\\Boot\\BCD) store yet.\n"
                                      L"Writing Legacy BIOS boot files keeps all existing files intact.\n\n"
                                      L"Initialize a clean empty Legacy BIOS Boot Manager (0 OS entries) now and open it?"
                                    : L"This EFI System Partition does not have a Windows Boot Manager (BCD) store yet.\n"
                                      L"All third-party \\EFI\\* folders (e.g. Linux/GRUB/rEFInd) stay completely untouched.\n\n"
                                      L"Initialize a clean empty Windows Boot Manager (0 OS entries, /nofirmwaresync) now and open it?";
                                if (confirmAction(espCtx + L"\n\n" + kindPrompt,
                                                  L"Initialize & Open", L"Cancel")) {
                                    std::wstring initErr;
                                    switched = bcd.initializeEmptyExternalBootStore(
                                        esp.volumeDevicePath,
                                        static_cast<int>(esp.diskNumber),
                                        static_cast<int>(esp.partitionNumber),
                                        esp.isMbrBootStore,
                                        &initErr);
                                    if (switched) {
                                        showModalMessage(L"Empty Boot Manager Initialized",
                                                         espCtx + L"\n\nCreated clean 0-entry Windows Boot Manager and opened it!\n"
                                                         L"Press [A] to add VHD/VHDX boot entries.",
                                                         Color::GREEN);
                                    } else {
                                        handledInitFailure = true;
                                        showModalMessage(L"Initialization Failed",
                                                         espCtx + L"\n\n" +
                                                         (initErr.empty() ? L"Could not initialize empty Windows Boot Manager. See vhdbootmgr.log." : initErr),
                                                         Color::RED);
                                    }
                                } else {
                                    userCancelledInit = true;
                                }
                            }
                        }
                    } else {
                        drawScreenFrame(envBadge, bcdTarget,
                                        L"Open Custom Boot Store File (Press [Esc] to cancel):",
                                        L" Enter full path to a .bcd store file   |   [Esc] Cancel",
                                        false, L"Target: Custom .bcd File Store");
                        moveCursor(6, 4);
                        bool cCancelled = false;
                        std::wstring customPath = core::stripQuotesAndTrim(inputString(L"Custom BCD file path: ", 260, L"", &cCancelled));
                        if (!cCancelled && !customPath.empty()) {
                            switched = bcd.selectCustomFileStore(customPath);
                            committedSwitch = true;
                        }
                    }
                    if (committedSwitch && !switched) {
                        bool wasLocked = bcd.wasLastStoreActiveLocked();
                        std::wstring errDetail = bcd.getLastStoreError();
                        if (wasLocked) {
                            bcd.selectActiveSystemStore();
                            switched = true;
                            showModalMessage(L"Active System Boot Menu",
                                             L"That boot partition holds your running Windows Boot Menu, so it was switched safely to [1] Active System Boot Menu.",
                                             Color::CYAN);
                        } else {
                            if (!bcd.restoreStoreSelection(prevSnapshot)) {
                                bcd.selectActiveSystemStore();
                                loadOk = bcd.loadAndParse(mgr, entries);
                                selected = 0;
                            }
                            if (!userCancelledInit && !handledInitFailure && !bcd.wasLastStoreMissingBcd()) {
                                showModalMessage(L"Could Not Open Store",
                                                 (errDetail.empty() ? L"Could not open that Boot Menu store." : errDetail) +
                                                 L"\n\nReturned to previous Boot Menu store.",
                                                 Color::YELLOW);
                            }
                        }
                    }
                    if (committedSwitch && switched) {
                        loadOk = bcd.loadAndParse(mgr, entries);
                        selected = 0;
                    }
                }
            } else if (ev.ch == L'a' || ev.ch == L'A') {
                if (sysInfo.isWinPE && bcd.getStoreType() == bcd::StoreType::ACTIVE_SYSTEM &&
                    !confirmAction(L"Notice: In WinPE, [Active System Boot Menu] is the temporary RAMDisk/WinPE store.\n\n"
                                   L"Press [S] Store Switcher to select your target PC's External EFI or MBR Boot partition instead.\n"
                                   L"Continue editing the volatile WinPE store anyway?",
                                   L"Edit WinPE Store", L"Cancel (Use [S])")) {
                    break;
                }
                drawScreenFrame(envBadge, bcdTarget,
                                L"Add Virtual Disk to Boot Menu (Press [Esc] to cancel):",
                                L" Enter startup menu name   |   [Esc] Cancel");

                moveCursor(5, 4);
                bool cancelled = false;
                std::wstring desc = inputString(L"Boot Menu Display Name (e.g. Windows 11 Sandbox): ", 128, L"", &cancelled);
                if (!cancelled && !core::trim(desc).empty()) {
                    if (bcd::BcdManager::sanitizeDescription(desc).empty()) {
                        showModalMessage(L"Invalid Name",
                                         L"Boot menu description contains only unsupported characters.",
                                         Color::YELLOW);
                    } else {
                        std::wstring vhdPath;
                        if (pickVhdPathWithDiscovery(envBadge, bcdTarget, L"Choose Virtual Disk to Add", L"\\vhd\\win11.vhdx", vhdPath)) {
                            bool useLocate = true;
                            bool isWin7 = false;
                            if (selectBootEntryMode(envBadge, bcdTarget, useLocate, isWin7)) {
                                wchar_t explicitDrv = 0;
                                if (useLocate || promptFixedDriveLetterIfNeeded(envBadge, bcdTarget, vhdPath, explicitDrv)) {
                                    std::wstring testDev;
                                    wchar_t detectedDrv = 0;
                                    if (!bcd::BcdManager::buildVhdDeviceTarget(vhdPath, useLocate, explicitDrv, testDev, &detectedDrv) || testDev.empty()) {
                                        showModalMessage(L"Invalid Virtual Disk Target",
                                                         L"Could not construct a BCD device path for:\n" + vhdPath +
                                                         (useLocate ? L"" : L"\nEnsure the path has a drive root or select Auto-Find."),
                                                         Color::RED);
                                    } else {
                                        std::wstring newGuid;
                                        bool declined = false;
                                        if (runBcdMutationWithBackupGate([&]() { return bcd.addVhdxBootEntry(desc, vhdPath, useLocate, explicitDrv, newGuid, isWin7); }, &declined)) {
                                            showModalMessage(L"Added to Boot Menu", L"Startup entry added successfully!\nEntry ID: " + newGuid, Color::GREEN);
                                            wchar_t roDrv = useLocate ? 0 : (explicitDrv ? explicitDrv : detectedDrv);
                                            checkAndPromptReadOnlyVhd(vhdPath, roDrv);
                                            reloadKeepSelection(newGuid);
                                        } else if (!declined) {
                                            showModalMessage(L"Error", L"Could not add boot entry. Check vhdbootmgr.log.", Color::RED);
                                        }
                                    }
                                }
                            }
                        }
                    }
                } else if (!cancelled) {
                    showModalMessage(L"Invalid Name", L"Boot Menu display name cannot be empty.", Color::YELLOW);
                }
            } else if (ev.ch == L'e' || ev.ch == L'E') {
                if (!entries.empty()) {
                    std::wstring selId = entries[static_cast<size_t>(selected)].identifier;
                    runEditEntrySubmenu(envBadge, bcdTarget, mgr, entries, selected, loadOk, selId);
                    reloadKeepSelection(selId);
                }
            } else if (ev.ch == L'd' || ev.ch == L'D') {
                if (entries.empty()) break;
                const auto& ent = entries[static_cast<size_t>(selected)];
                if (confirmAction(L"Set \"" + ent.description + L"\" as your default startup OS?\n\n"
                                  L"(Automatically saves a backup of your Boot Menu first.)")) {
                    std::wstring targetId = ent.identifier;
                    bool declined = false;
                    if (runBcdMutationWithBackupGate([&]() { return bcd.setDefaultEntry(targetId); }, &declined)) {
                        showModalMessage(L"Success", L"Default startup OS set to: " + ent.description, Color::GREEN);
                        reloadKeepSelection(targetId);
                    } else if (!declined) {
                        showModalMessage(L"Error", L"Could not set default startup entry. See vhdbootmgr.log.", Color::RED);
                    }
                }
            } else if (ev.ch == L't' || ev.ch == L'T') {
                drawScreenFrame(envBadge, bcdTarget,
                                L"Set Boot Menu Wait Time (Press [Esc] to cancel):",
                                L" Enter seconds to wait before default OS starts   |   [Esc] Cancel");
                moveCursor(5, 4);
                bool tCancelled = false;
                std::wstring tStr = inputString(L"Wait time in seconds (0-9999): ", 5, std::to_wstring(mgr.timeout), &tCancelled);
                if (!tCancelled && !core::trim(tStr).empty()) {
                    uint64_t t64 = 0;
                    if (!core::parseBoundedUint64(tStr, 0, 9999, t64)) {
                        showModalMessage(L"Invalid Wait Time", L"Please enter a whole number from 0 to 9999 seconds.", Color::YELLOW);
                    } else {
                        uint32_t t = static_cast<uint32_t>(t64);
                        bool declined = false;
                        if (runBcdMutationWithBackupGate([&]() { return bcd.setTimeout(t); }, &declined)) {
                            showModalMessage(L"Success", L"Boot Menu wait time set to " + std::to_wstring(t) + L" seconds.", Color::GREEN);
                            reloadKeepSelection(!entries.empty() ? entries[static_cast<size_t>(selected)].identifier : L"");
                        } else if (!declined) {
                            showModalMessage(L"Error", L"Could not update Boot Menu wait time. See vhdbootmgr.log.", Color::RED);
                        }
                    }
                }
            } else if (ev.ch == L'l' || ev.ch == L'L') {
                if (confirmAction(L"Switch the default OS to the Classic Text Boot Menu (enables F8 Safe Mode)?\n\n"
                                  L"(Automatically saves a backup of your Boot Menu first.)")) {
                    bool declined = false;
                    if (runBcdMutationWithBackupGate([&]() { return bcd.setFastPreBootMenu(); }, &declined)) {
                        showModalMessage(L"Success", L"Classic Text Boot Menu enabled on your default Windows entry!", Color::GREEN);
                        reloadKeepSelection(!entries.empty() ? entries[static_cast<size_t>(selected)].identifier : L"");
                    } else if (!declined) {
                        showModalMessage(L"Error", L"Could not enable Classic Text Boot Menu. See vhdbootmgr.log.", Color::RED);
                    }
                }
            } else if (ev.ch == L'b' || ev.ch == L'B') {
                if (entries.empty()) break;
                const auto& ent = entries[static_cast<size_t>(selected)];
                if (bcd.getStoreType() != bcd::StoreType::ACTIVE_SYSTEM) {
                    if (!confirmAction(L"Notice: You are editing an External/Custom Boot Menu, not this PC's active Boot Menu.\n"
                                       L"One-time reboot only boots this entry if your firmware starts from that external drive.\nContinue?")) {
                        break;
                    }
                }
                if (confirmAction(L"Restart now and boot once into \"" + ent.description + L"\"?\n\n"
                                  L"Saves a backup, schedules this OS for the next startup only (your normal default stays unchanged),\n"
                                  L"and IMMEDIATELY RESTARTS Windows. Save any open work first!")) {
                    bool declined = false;
                    std::wstring entId = ent.identifier;
                    if (runBcdMutationWithBackupGate([&]() { return bcd.setOneShotBoot(entId); }, &declined)) {
                        if (bcd.triggerReboot()) {
                            inBcd = false;
                        } else {
                            reloadKeepSelection(entId);
                            showModalMessage(L"Reboot Failed",
                                             L"One-shot bootsequence was updated, but Windows reboot initiation failed.\nSee vhdbootmgr.log or reboot manually.",
                                             Color::RED);
                        }
                    } else if (!declined) {
                        showModalMessage(L"Error", L"Failed to set one-shot boot sequence. Reboot aborted; see vhdbootmgr.log.", Color::RED);
                    }
                }
            } else if (ev.ch == L'x' || ev.ch == L'X') {
                if (entries.empty()) break;
                const auto& ent = entries[static_cast<size_t>(selected)];
                if (ent.isRamdisk) {
                    if (!confirmAction(L"CRITICAL WARNING: \"" + ent.description +
                                       L"\" is a WinPE / WinRE RAMDisk recovery/boot entry!\n\n"
                                       L"Deleting it can prevent Windows PE or Recovery Environment from booting.\n"
                                       L"Are you sure you want to delete this RAMDisk boot entry?",
                                       L"Delete RAMDisk Entry", L"Keep Entry")) {
                        break;
                    }
                }
                std::wstring delMsg = ent.isDefault
                    ? (L"WARNING: \"" + ent.description + L"\" is currently your DEFAULT startup OS!\n\n"
                       L"Saves a backup first, then permanently removes it from the Boot Menu.\nDelete it anyway?")
                    : (L"Remove \"" + ent.description + L"\" from the Boot Menu?\n\n"
                       L"Saves a backup first, then permanently deletes this menu entry.");
                if (confirmAction(delMsg)) {
                    bool declined = false;
                    if (runBcdMutationWithBackupGate([&]() { return bcd.deleteEntry(ent.identifier); }, &declined)) {
                        showModalMessage(L"Success", L"Entry deleted.", Color::GREEN);
                    } else if (!declined) {
                        showModalMessage(L"Error", L"Failed to delete BCD entry (protected identifier or store error; see vhdbootmgr.log).", Color::RED);
                    }
                    loadOk = bcd.loadAndParse(mgr, entries);
                    if (!entries.empty()) {
                        selected = std::clamp<int>(selected, 0, static_cast<int>(entries.size()) - 1);
                    } else {
                        selected = 0;
                    }
                }
            } else if (ev.ch == L'u' || ev.ch == L'U') {
                runBackupRestoreSubmenu(envBadge, bcdTarget, mgr, entries, loadOk);
            }
            break;
        default:
            break;
        }
    }
}

} // namespace ui
