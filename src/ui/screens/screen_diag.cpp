// ============================================================================
// screen_diag.cpp — Diagnostics & Pre-Flight Boot Validator Screen
// Part of vhdbootmgr / ui / screens
// ============================================================================

#include "ui/menus.hpp"
#include "ui/console.hpp"
#include "core/validator.hpp"
#include "core/logger.hpp"
#include "core/utils.hpp"
#include "vhdx/vhdx_mgr.hpp"

#include <vector>
#include <deque>
#include <string>
#include <fstream>
#include <algorithm>
#include <filesystem>
#include <memory>

namespace ui {

namespace {

void showDiagHelpModal() {
    std::vector<HelpEntry> diagHelp = {
        {
            L"[Enter / 1-9] Run 6-Point Boot Health Check",
            L"Checks NTFS drive format, Read-Only locks, free drive space for dynamic growth, BitLocker encryption, sandbox base links, and duplicate folder paths.",
            L"Safe (read-only): scans file properties and disk headers without modifying anything.",
            Color::CYAN, Color::GREEN
        },
        {
            L"[C] Check Any Custom File Path",
            L"Enter any .vhd / .vhdx path (including USB drives or custom folders) to run the 6-point health check.",
            L"Safe (read-only): makes no changes.",
            Color::GREEN, Color::GREEN
        },
        {
            L"[F] Unlock Read-Only Protection",
            L"Shown in health reports when Read-Only blocks startup: unlocks Read-Only so Windows can boot from the file (blocked if Sandbox Copies depend on it).",
            L"Clears Read-Only protection on standalone virtual disks so Windows can boot normally.",
            Color::YELLOW, Color::YELLOW
        },
        {
            L"[L] View Activity Log",
            L"Opens a scrollable log viewer (last 5,000 lines of vhdbootmgr.log) with full diagnostic history.",
            L"Safe (read-only): displays log file without editing it.",
            Color::CYAN, Color::GREEN
        }
    };
    showHelpModal(L"Boot Health Check & Logs - Help", diagHelp);
}

void showLogViewer(const std::wstring& envBadge, const std::wstring& bcdTarget) {
    std::wstring logP = core::Logger::instance().getLogPath();
    if (logP.empty()) logP = L"vhdbootmgr.log";

    auto loadRawLines = [&]() -> std::vector<std::wstring> {
        std::ifstream logFile(std::filesystem::path(logP), std::ios::binary);
        if (!logFile.is_open()) {
            return { L"[ Unable to open session log file (" + logP + L"). Check permissions or path. ]" };
        }
        constexpr size_t kMaxViewLines = 5000;
        std::deque<std::wstring> ring;
        std::string rawLine;
        while (std::getline(logFile, rawLine)) {
            rawLine.erase(std::remove(rawLine.begin(), rawLine.end(), '\r'), rawLine.end());
            std::wstring l;
            if (!rawLine.empty()) {
                int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, rawLine.data(), static_cast<int>(rawLine.size()), nullptr, 0);
                UINT cp = CP_UTF8;
                DWORD flags = MB_ERR_INVALID_CHARS;
                if (needed <= 0) {
                    DWORD sysAcp = 1252;
                    GetLocaleInfoW(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                                   reinterpret_cast<LPWSTR>(&sysAcp), sizeof(sysAcp) / sizeof(wchar_t));
                    cp = (sysAcp != 0 && sysAcp != CP_UTF8) ? sysAcp : CP_ACP;
                    flags = 0;
                    needed = MultiByteToWideChar(cp, flags, rawLine.data(), static_cast<int>(rawLine.size()), nullptr, 0);
                }
                if (needed > 0) {
                    l.resize(static_cast<size_t>(needed));
                    MultiByteToWideChar(cp, flags, rawLine.data(), static_cast<int>(rawLine.size()), &l[0], needed);
                }
            }
            std::wstring cleanLine = sanitizeConsoleText(l, true);
            if (ring.size() >= kMaxViewLines) {
                ring.pop_front();
            }
            ring.push_back(std::move(cleanLine));
        }
        std::vector<std::wstring> out(std::make_move_iterator(ring.begin()), std::make_move_iterator(ring.end()));
        if (out.empty()) {
            out.push_back(L"[ Session log is currently empty or contains no records. ]");
        }
        return out;
    };

    std::vector<std::wstring> rawLines = loadRawLines();

    int scroll = 0;
    int lastWrapW = -1;
    bool initializedScroll = false;
    std::vector<std::wstring> lines;

    bool viewingLog = true;
    while (viewingLog) {
        int w = getConsoleWidth();
        int h = getConsoleHeight();
        int wrapW = (std::max)(6, w - 8);
        int maxLines = (std::max)(1, h - 6);

        if (wrapW != lastWrapW) {
            lines.clear();
            for (const auto& rl : rawLines) {
                auto wrapped = wrapText(rl, wrapW);
                if (wrapped.empty()) {
                    lines.push_back(L"");
                } else {
                    for (auto& wl : wrapped) lines.push_back(std::move(wl));
                }
            }
            lastWrapW = wrapW;
            if (!initializedScroll) {
                scroll = (std::max)(0, static_cast<int>(lines.size()) - maxLines);
                initializedScroll = true;
            }
        }
        scroll = std::clamp<int>(scroll, 0, (std::max)(0, static_cast<int>(lines.size()) - maxLines));

        std::wstring headerTitle = L"Session Log (" + logP + L") - Wrapped Rows: " + std::to_wstring(lines.size());
        drawScreenFrame(envBadge, bcdTarget, headerTitle);

        for (int i = 0; i < maxLines; ++i) {
            int lineIdx = scroll + i;
            moveCursor(5 + i, 4);
            if (lineIdx >= 0 && lineIdx < static_cast<int>(lines.size())) {
                writePadded(lines[static_cast<size_t>(lineIdx)], wrapW, Color::WHITE);
            } else {
                clearLine(5 + i);
            }
        }

        drawFooterTiers(h - 1, w, {
            L" [\x2191\x2193/PgUp/PgDn] Scroll   [Home/End] Top/Bottom   [F5] Reload   [H] Help   [+/-] Text Size   [Esc] Back",
            L" [\x2191\x2193/PgUp/PgDn] Scroll  [F5] Reload  [H]elp  [+/-] Font  [Esc] Back"
        });
        auto lev = readKey();
        if (handleFontResizeKey(lev)) {
            continue;
        }
        if (lev.key == Key::ESCAPE || lev.key == Key::CHAR_Q) {
            viewingLog = false;
        } else if (lev.key == Key::CHAR_H || lev.ch == L'?') {
            showDiagHelpModal();
        } else if (lev.key == Key::F5) {
            rawLines = loadRawLines();
            lastWrapW = -1;
            initializedScroll = false;
        } else if (lev.key == Key::UP || lev.key == Key::CHAR_K) {
            if (scroll > 0) scroll--;
        } else if (lev.key == Key::DOWN || lev.key == Key::CHAR_J) {
            if (scroll + maxLines < static_cast<int>(lines.size())) scroll++;
        } else if (lev.key == Key::PAGE_UP) {
            scroll = (std::max)(0, scroll - 10);
        } else if (lev.key == Key::PAGE_DOWN) {
            scroll = (std::min)((std::max)(0, static_cast<int>(lines.size()) - maxLines), scroll + 10);
        } else if (lev.key == Key::HOME) {
            scroll = 0;
        } else if (lev.key == Key::END) {
            scroll = (std::max)(0, static_cast<int>(lines.size()) - maxLines);
        }
    }
}

struct AuditLine {
    std::wstring badge;
    Color badgeCol = Color::DEFAULT;
    std::wstring text;
    Color textCol = Color::WHITE;
    int col = 4;
};

void displayAuditReport(const std::wstring& targetPath, const std::wstring& envBadge, const std::wstring& bcdTarget) {
    core::PreFlightReport report = core::PreFlightValidator::validateVhdx(targetPath);
    int scroll = 0;
    bool viewing = true;

    while (viewing) {
        int w = getConsoleWidth();
        int h = getConsoleHeight();

        std::vector<AuditLine> lines;
        bool hasReadOnlyFailure = false;

        for (const auto& item : report.items) {
            if (!item.passed && item.details.find(L"Read-Only attribute") != std::wstring::npos) {
                hasReadOnlyFailure = true;
            }

            AuditLine hdr;
            hdr.col = 4;
            if (item.passed) {
                hdr.badge = L"[ PASS ] ";
                hdr.badgeCol = Color::GREEN;
            } else if (item.isCritical) {
                hdr.badge = L"[ FAIL ] ";
                hdr.badgeCol = Color::RED;
            } else {
                hdr.badge = L"[ WARN ] ";
                hdr.badgeCol = Color::YELLOW;
            }
            auto hdrWrapped = wrapText(item.checkName, (std::max)(6, w - 15));
            hdr.text = hdrWrapped.empty() ? item.checkName : hdrWrapped[0];
            hdr.textCol = Color::BRIGHT_WHITE;
            lines.push_back(hdr);
            for (size_t hi = 1; hi < hdrWrapped.size(); ++hi) {
                AuditLine hc;
                hc.col = 13;
                hc.text = hdrWrapped[hi];
                hc.textCol = Color::BRIGHT_WHITE;
                lines.push_back(hc);
            }

            auto detailLines = wrapText(item.details, (std::max)(6, w - 16));
            for (const auto& dl : detailLines) {
                AuditLine d;
                d.col = 13;
                d.text = dl;
                d.textCol = Color::WHITE;
                lines.push_back(d);
            }
            lines.push_back(AuditLine{});
        }

        auto overallWrapped = wrapText(
            report.overallPass
                ? L"[PASS] RESULT: READY TO BOOT - No startup problems found"
                : L"[FAIL] RESULT: PROBLEMS FOUND - Review the failed checks above before booting",
            (std::max)(6, w - 8));
        for (const auto& ol : overallWrapped) {
            AuditLine overall;
            overall.col = 4;
            overall.text = ol;
            overall.textCol = report.overallPass ? Color::GREEN : Color::RED;
            lines.push_back(overall);
        }

        int maxRows = (std::max)(2, h - 7);
        int maxScroll = (std::max)(0, static_cast<int>(lines.size()) - maxRows);
        if (scroll > maxScroll) scroll = maxScroll;
        if (scroll < 0) scroll = 0;

        drawScreenFrame(envBadge, bcdTarget, L"Boot Health Report: " + report.targetVhdxPath);

        for (int i = 0; i < maxRows; ++i) {
            int idx = scroll + i;
            moveCursor(5 + i, 0);
            clearLine(5 + i);
            if (idx >= 0 && idx < static_cast<int>(lines.size())) {
                const auto& al = lines[static_cast<size_t>(idx)];
                if (!al.badge.empty() || !al.text.empty()) {
                    int safeCol = (std::min)(al.col, (std::max)(0, w - 4));
                    moveCursor(5 + i, safeCol);
                    int remCols = (std::max)(0, w - 1 - safeCol);
                    if (!al.badge.empty() && remCols > 0) {
                        int bUsed = 0;
                        std::wstring bClip = clipToDisplayCells(al.badge, remCols, &bUsed);
                        setColor(al.badgeCol);
                        writeConsole(bClip);
                        remCols -= bUsed;
                    }
                    if (remCols > 0) {
                        setColor(al.textCol);
                        writeConsole(clipToDisplayCells(al.text, remCols));
                    }
                    resetColor();
                }
            }
        }

        if (hasReadOnlyFailure) {
            drawFooterTiers(h - 1, w, {
                L" [\x2191\x2193/PgUp/PgDn] Scroll   [F] Unlock Read-Only   [H] Help   [+/-] Text Size   [Enter/Esc] Back",
                L" [\x2191\x2193] Scroll  [F] Unlock RO  [H]elp  [+/-] Font  [Enter/Esc] Back"
            });
        } else {
            drawFooterTiers(h - 1, w, {
                L" [\x2191\x2193/PgUp/PgDn] Scroll   [H] Help   [+/-] Text Size   [Enter/Esc] Back",
                L" [\x2191\x2193] Scroll  [H]elp  [+/-] Font  [Enter/Esc] Back"
            });
        }

        auto ev = readKey();
        if (handleFontResizeKey(ev)) {
            continue;
        }
        if (ev.key == Key::ESCAPE || ev.key == Key::CHAR_Q || ev.key == Key::ENTER) {
            viewing = false;
        } else if (ev.key == Key::CHAR_H || ev.ch == L'?') {
            showDiagHelpModal();
        } else if (ev.key == Key::UP || ev.key == Key::CHAR_K) {
            if (scroll > 0) scroll--;
        } else if (ev.key == Key::DOWN || ev.key == Key::CHAR_J) {
            if (scroll < maxScroll) scroll++;
        } else if (ev.key == Key::PAGE_UP) {
            scroll = (std::max)(0, scroll - 6);
        } else if (ev.key == Key::PAGE_DOWN) {
            scroll = (std::min)(maxScroll, scroll + 6);
        } else if (ev.key == Key::HOME) {
            scroll = 0;
        } else if (ev.key == Key::END) {
            scroll = maxScroll;
        } else if (hasReadOnlyFailure && (ev.ch == L'f' || ev.ch == L'F')) {
            if (confirmAction(L"Unlock Read-Only protection on " + report.targetVhdxPath + L"?\n\n"
                              L"Allows Windows to boot directly from this file\n"
                              L"(automatically blocked if Sandbox Copies depend on it).")) {
                std::wstring reason;
                if (vhdx::VhdxManager::instance().setReadOnlyAttribute(report.targetVhdxPath, false, reason)) {
                    showModalMessage(L"Read-Only Cleared", reason, Color::GREEN);
                    report = core::PreFlightValidator::validateVhdx(report.targetVhdxPath);
                    scroll = 0;
                } else {
                    showModalMessage(L"Cannot Clear Read-Only", reason, Color::RED);
                }
            }
        }
    }
}

} // namespace

void runDiagnosticsMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, const std::wstring& bcdTarget) {
    auto& mgr = vhdx::VhdxManager::instance();
    std::vector<std::shared_ptr<vhdx::VhdxNode>> flat;
    auto refreshTreeKeepSelection = [&](const std::wstring& preferPath, int& selectedIdx) {
        auto roots = mgr.scanAndBuildTree();
        flat.clear();
        mgr.flattenNodes(roots, flat);
        if (!preferPath.empty()) {
            for (size_t k = 0; k < flat.size(); ++k) {
                if (_wcsicmp(flat[k]->fullPath.c_str(), preferPath.c_str()) == 0) {
                    selectedIdx = static_cast<int>(k);
                    return;
                }
            }
        }
        if (flat.empty()) {
            selectedIdx = 0;
        } else {
            selectedIdx = std::clamp<int>(selectedIdx, 0, static_cast<int>(flat.size()) - 1);
        }
    };

    int selectedIdx = 0;
    refreshTreeKeepSelection(L"", selectedIdx);
    bool inDiag = true;

    while (inDiag) {
        int w = getConsoleWidth();
        int h = getConsoleHeight();

        drawScreenFrame(envBadge, bcdTarget, L"Boot Health Check & Logs ([1-9] or Arrows to check a virtual disk):");

        int panelReserve = (!flat.empty() && h >= 21) ? 6 : ((!flat.empty() && h >= 18) ? 2 : 0);
        int maxList = (std::max)(1, h - 7 - panelReserve);

        if (!flat.empty()) {
            selectedIdx = std::clamp<int>(selectedIdx, 0, static_cast<int>(flat.size()) - 1);
            std::vector<MenuItem> diagMenu;
            diagMenu.reserve(flat.size());
            for (const auto& n : flat) {
                MenuItem mi;
                mi.label = n->fileName + L" (" + n->getTypeString() + L", " +
                           core::formatBytes(n->physicalSizeBytes) + L" / " +
                           core::formatBytes(n->virtualSizeBytes) + L")";
                if (n->isReadOnly) {
                    mi.badge = L"Read-Only";
                    mi.badgeColor = Color::YELLOW;
                } else if (n->linkStatus == vhdx::LinkStatus::BROKEN_PARENT ||
                           n->linkStatus == vhdx::LinkStatus::ID_MISMATCH) {
                    mi.badge = n->getLinkStatusString();
                    mi.badgeColor = Color::RED;
                } else {
                    mi.badge = L"Check Ready";
                    mi.badgeColor = Color::GREEN;
                }
                diagMenu.push_back(std::move(mi));
            }
            int rowsUsed = drawMenu(diagMenu, selectedIdx, 5, 4, maxList, true);

            if (panelReserve > 0 && selectedIdx >= 0 && selectedIdx < static_cast<int>(flat.size())) {
                const auto& cur = flat[static_cast<size_t>(selectedIdx)];
                int pRow = 5 + rowsUsed + 1;
                if (panelReserve >= 6 && pRow + 5 <= h - 1) {
                    drawActionInfoPanel(pRow, w, h - pRow - 1,
                                        L"6-Point Boot Health Check: " + cur->fileName,
                                        L"File: " + cur->fullPath + L"  |  Checks NTFS format, Read-Only locks, free space, BitLocker, sandbox links & duplicate paths.",
                                        L"Safe (read-only): scans disk status without making changes unless you unlock Read-Only.",
                                        Color::GREEN);
                } else {
                    drawWrappedText(5 + rowsUsed, 4, (std::max)(3, w - 8), panelReserve,
                                    L"Selected: " + cur->fullPath, Color::CYAN, 10);
                }
            }
        } else {
            std::wstring emptyMsg = sysInfo.isWinPE
                ? L"No virtual disks were discovered in \\vhd\\ folders (WinPE X: RAMDisk is excluded). Press [C] to check any file path, or [L] to view logs."
                : L"No virtual disks were discovered in \\vhd\\ folders. Press [C] to check any file path, or [L] to view logs.";
            drawWrappedText(5, 4, (std::max)(3, w - 8), (std::min)(3, (std::max)(1, (h - 1) - 5)),
                            emptyMsg,
                            Color::YELLOW);
        }

        drawFooterTiers(h - 1, w, {
            L" [\x2191\x2193] Move   [Enter/1-9] Run Health Check   [C] Custom File   [L] View Log   [H] Help   [F5] Refresh   [+/-] Font   [Esc] Back",
            L" [\x2191\x2193] Move  [Enter/1-9] Check  [C] Custom  [L] Log  [H]elp  [F5]  [+/-] Font  [Esc] Back"
        });

        auto ev = readKey();
        if (handleFontResizeKey(ev)) {
            continue;
        }
        bool triggerCustomPath = false;

        if (ev.key == Key::ESCAPE || ev.key == Key::CHAR_Q) {
            inDiag = false;
        } else if (ev.key == Key::CHAR_H || ev.ch == L'?') {
            showDiagHelpModal();
        } else if (ev.key == Key::F5) {
            std::wstring prevPath = (!flat.empty() && selectedIdx >= 0 && selectedIdx < static_cast<int>(flat.size()))
                                        ? flat[static_cast<size_t>(selectedIdx)]->fullPath : L"";
            refreshTreeKeepSelection(prevPath, selectedIdx);
        } else if (ev.key == Key::UP || ev.key == Key::CHAR_K) {
            if (!flat.empty()) selectedIdx = (selectedIdx - 1 + static_cast<int>(flat.size())) % static_cast<int>(flat.size());
        } else if (ev.key == Key::DOWN || ev.key == Key::CHAR_J) {
            if (!flat.empty()) selectedIdx = (selectedIdx + 1) % static_cast<int>(flat.size());
        } else if (ev.key == Key::HOME) {
            if (!flat.empty()) selectedIdx = 0;
        } else if (ev.key == Key::END) {
            if (!flat.empty()) selectedIdx = static_cast<int>(flat.size()) - 1;
        } else if (ev.key == Key::PAGE_UP) {
            if (!flat.empty()) selectedIdx = (std::max)(0, selectedIdx - 5);
        } else if (ev.key == Key::PAGE_DOWN) {
            if (!flat.empty()) selectedIdx = (std::min)(static_cast<int>(flat.size()) - 1, selectedIdx + 5);
        } else if (ev.key == Key::ENTER) {
            if (!flat.empty()) {
                std::wstring target = flat[static_cast<size_t>(selectedIdx)]->fullPath;
                displayAuditReport(target, envBadge, bcdTarget);
                refreshTreeKeepSelection(target, selectedIdx);
            } else {
                triggerCustomPath = true;
            }
        } else if (ev.ch == L'l' || ev.ch == L'L') {
            showLogViewer(envBadge, bcdTarget);
        } else if (ev.ch == L'c' || ev.ch == L'C') {
            triggerCustomPath = true;
        } else if (ev.ch >= L'1' && ev.ch <= L'9') {
            int digitIdx = ev.ch - L'1';
            if (digitIdx < static_cast<int>(flat.size())) {
                selectedIdx = digitIdx;
                std::wstring target = flat[static_cast<size_t>(selectedIdx)]->fullPath;
                displayAuditReport(target, envBadge, bcdTarget);
                refreshTreeKeepSelection(target, selectedIdx);
            }
        }

        if (triggerCustomPath) {
            drawScreenFrame(envBadge, bcdTarget,
                            L"Check Custom Virtual Disk Path (Press [Esc] to cancel):",
                            L" Enter full path to a .vhd or .vhdx file   |   [Esc] Cancel", false);
            moveCursor(5, 4);
            std::wstring defaultVal;
            if (!flat.empty() && selectedIdx >= 0 && selectedIdx < static_cast<int>(flat.size())) {
                defaultVal = flat[static_cast<size_t>(selectedIdx)]->fullPath;
            }
            bool customCancelled = false;
            std::wstring customPath = inputString(L"Enter VHD/VHDX path: ", 260, defaultVal, &customCancelled);
            if (!customCancelled) {
                customPath = core::stripQuotesAndTrim(customPath);
                if (!customPath.empty()) {
                    DWORD fattr = GetFileAttributesW(customPath.c_str());
                    if (fattr != INVALID_FILE_ATTRIBUTES && (fattr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                        showModalMessage(L"Folder Selected",
                                         L"Please enter a full .vhd or .vhdx file path, not a folder:\n" + customPath,
                                         Color::YELLOW);
                    } else if (!core::hasExtensionIgnoreCase(customPath, L".vhdx") &&
                               !core::hasExtensionIgnoreCase(customPath, L".vhd")) {
                        showModalMessage(L"Invalid Extension",
                                         L"Health checks require a .vhd or .vhdx virtual disk file:\n" + customPath,
                                         Color::YELLOW);
                    } else {
                        displayAuditReport(customPath, envBadge, bcdTarget);
                        refreshTreeKeepSelection(customPath, selectedIdx);
                    }
                } else {
                    showModalMessage(L"Invalid Path", L"VHD/VHDX path cannot be empty.", Color::YELLOW);
                }
            }
        }
    }
}

} // namespace ui
