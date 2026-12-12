// ============================================================================
// screen_iso.cpp — ISO OS Installer Screen (VHDX Virtual Disk & Bare-Metal)
// Part of vhdbootmgr / ui / screens
// ============================================================================

#include "ui/menus.hpp"
#include "ui/console.hpp"
#include "os/dism_mgr.hpp"
#include "os/reg_off.hpp"
#include "os/unattend.hpp"
#include "vhdx/vhdx_mgr.hpp"
#include "bcd/bcd_mgr.hpp"
#include "disk/disk_mgr.hpp"
#include "core/guards.hpp"
#include "core/logger.hpp"
#include "core/utils.hpp"

#include <vector>
#include <string>
#include <filesystem>
#include <algorithm>
#include <cwctype>

namespace ui {

namespace {

enum class IsoInstallMode {
    VHDX_VIRTUAL,
    STANDARD_DRIVE
};

enum class OobeSetupMode {
    AUTO_LOCAL_ADMIN,
    STANDARD_OOBE_LOCAL_OK,
    STOCK_WINDOWS_OOBE
};

enum class DriverSourceMode {
    NONE,
    FOLDER_OR_INF,
    MASTER_PC_HARVEST
};

struct DeploymentOptions {
    OobeSetupMode oobeMode = OobeSetupMode::AUTO_LOCAL_ADMIN;
    std::wstring adminUsername = L"Admin";
    std::wstring adminPassword;
    std::wstring computerName;
    bool win11BypassesAndNoBitLocker = true;
    DriverSourceMode driverMode = DriverSourceMode::NONE;
    std::wstring driverFolderPath;
    std::wstring harvestedTempDir;
    uint32_t offlineHarvestDisk = UINT32_MAX;
    uint32_t offlineHarvestPart = 0;
    std::wstring offlineHarvestVolPath;
    wchar_t offlineHarvestDrive = 0;
    std::wstring offlineHarvestLabel;
    bool usbExternalBootTweaks = false;

    // Standard Bare-Metal Drive specifics
    disk::BareMetalLayoutStyle layoutStyle = disk::BareMetalLayoutStyle::GPT_UEFI;
    bool createRecoveryPartition = true;
    bool syncUefiFirmware = false;
    std::wstring osPartitionLabel = L"Windows";
};

struct HarvestTempCleaner {
    DeploymentOptions& opts;
    ~HarvestTempCleaner() {
        if (!opts.harvestedTempDir.empty()) {
            try {
                std::lock_guard<std::mutex> tlk(core::EmergencyRegistry::instance().teardownMutex());
                std::error_code ec;
                std::filesystem::remove_all(opts.harvestedTempDir, ec);
                core::EmergencyRegistry::instance().unregister(opts.harvestedTempDir);
            } catch (...) {}
            opts.harvestedTempDir.clear();
        }
    }
};

struct SelectedIsoEdition {
    std::wstring inputPath;
    std::wstring imageFile;
    core::IsoMountGuard isoGuard;
    dism::WimImageInfo edition;
    dism::WindowsVersionFamily versionFamily = dism::WindowsVersionFamily::UNKNOWN;
    bool isWin7 = false;
    bool isWin11OrNewer = false;
};

auto makeCleanDismProgress(int anchorRow, const std::wstring& barTitle,
                           const std::wstring& activeMsg, const std::wstring& doneMsg) {
    return [anchorRow, barTitle, activeMsg, doneMsg](double pct, const std::wstring& msg) {
        int curH = getConsoleHeight();
        int progRow = (std::min)(anchorRow, (std::max)(4, curH - 5));
        int statusRow = (std::min)(progRow + 2, (std::max)(4, curH - 3));
        std::wstring statusText = msg;
        if (dism::DismManager::parseProgressPercent(msg) >= 0.0) {
            statusText = (pct >= 1.0) ? doneMsg : activeMsg;
        }
        renderProgressStatus(progRow, statusRow, barTitle, pct, statusText);
    };
}

std::vector<uint32_t> collectBlockedSourceDisks(const std::wstring& inputPath,
                                                const std::wstring& imageFile)
{
    std::vector<uint32_t> blocked;
    auto appendFromPath = [&](const std::wstring& p) {
        if (p.empty()) return;
        for (uint32_t dn : disk::getPhysicalDiskNumbersForPath(p)) {
            if (std::find(blocked.begin(), blocked.end(), dn) == blocked.end()) {
                blocked.push_back(dn);
            }
        }
    };

    std::vector<wchar_t> exeBuf(MAX_PATH, L'\0');
    DWORD len = GetModuleFileNameW(nullptr, exeBuf.data(), static_cast<DWORD>(exeBuf.size()));
    if (len > 0 && len < exeBuf.size()) {
        appendFromPath(std::wstring(exeBuf.data(), len));
    }
    appendFromPath(inputPath);
    appendFromPath(imageFile);
    return blocked;
}

bool promptIsoInstallMode(const core::SystemInfo& sysInfo,
                          const std::wstring& envBadge,
                          const std::wstring& bcdTarget,
                          IsoInstallMode& outMode)
{
    std::vector<MenuItem> items = {
        { L"VHDX Install — Create Bootable Virtual Disk (.vhdx / .vhd)", L"Virtual Disk", Color::CYAN },
        { L"Standard Install — Install Clean Windows onto a Drive",        L"Bare Metal",   Color::YELLOW }
    };
    std::vector<HelpEntry> details = {
        {
            L"VHDX Install (Virtual Hard Disk)",
            L"Creates a portable .vhdx (or Windows 7 .vhd) inside any existing NTFS folder, applies Windows, configures setup/drivers, and lets you choose which Boot Menu gets the entry.",
            L"Safe for existing files on the drive: creates one virtual disk file without wiping partitions.",
            Color::CYAN, Color::GREEN
        },
        {
            L"Standard Install (Bare-Metal Physical Drive)",
            L"Wipes & creates official Windows partitions on one selected drive (EFI Boot + MSR + Windows + 1 GB Recovery), applies Windows, stages WinRE & bootloader — ready to boot directly.",
            sysInfo.isWinPE
                ? L"WinPE Mode: Configures clean drive & registers UEFI Boot Manager so this PC boots directly after restart."
                : L"Master PC Mode: Pre-builds a bootable drive while keeping this Master PC's Boot Menu untouched.",
            Color::YELLOW, Color::RED
        }
    };

    MenuPickerConfig cfg;
    cfg.envBadge = envBadge;
    cfg.bcdTarget = bcdTarget;
    cfg.subTitle = L"Install Windows from ISO — Choose Installation Mode ([1-2] or Arrows):";
    cfg.helpTitle = L"Install Windows from ISO — Modes Help";
    cfg.helpEntries = details;
    cfg.maxRowsWithPanelOffset = 13;
    cfg.maxRowsWithoutPanelOffset = 7;
    cfg.panelMinHeight = 19;
    cfg.footerTiers = {
        L" [\x2191\x2193] Move   [Enter/1-2] Select Mode   [H] Help   [+/-] Text Size   [Esc] Back",
        L" [Enter/1-2] Select   [H] Help   [+/-] Font   [Esc] Back"
    };
    for (size_t i = 0; i < items.size(); ++i) {
        cfg.items.push_back({
            items[i], details[i].keyAction, details[i].description,
            details[i].sideEffect, details[i].sideEffectColor
        });
    }
    const int sel = runMenuPicker(cfg);
    if (sel < 0) return false;
    outMode = (sel == 0) ? IsoInstallMode::VHDX_VIRTUAL : IsoInstallMode::STANDARD_DRIVE;
    return true;
}

bool selectIsoSourceAndEdition(const std::wstring& envBadge,
                               const std::wstring& bcdTarget,
                               IsoInstallMode mode,
                               SelectedIsoEdition& out)
{
    auto& dism = dism::DismManager::instance();
    int w = getConsoleWidth();
    int h = getConsoleHeight();
    bool isStd = (mode == IsoInstallMode::STANDARD_DRIVE);

    drawScreenFrame(envBadge, bcdTarget,
                    isStd ? L"Standard Bare-Metal Install — Select Windows Image ([Esc] to cancel)"
                          : L"VHDX Virtual Disk Install — Select Windows Image ([Esc] to cancel)");

    std::wstring defaultIso;
    try {
        std::vector<std::filesystem::path> searchDirs;
        searchDirs.push_back(L"iso");

        wchar_t exePathBuf[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exePathBuf, MAX_PATH)) {
            std::filesystem::path exeDir = std::filesystem::path(exePathBuf).parent_path();
            searchDirs.push_back(exeDir / L"iso");
            searchDirs.push_back(exeDir.parent_path() / L"iso");
        }
        searchDirs.push_back(L".");

        for (const auto& sDir : searchDirs) {
            std::error_code ecDir;
            if (!std::filesystem::is_directory(sDir, ecDir) || ecDir) continue;
            std::filesystem::directory_iterator it(sDir, std::filesystem::directory_options::skip_permission_denied, ecDir);
            std::filesystem::directory_iterator end;
            while (!ecDir && it != end) {
                std::error_code ecFile;
                if (it->is_regular_file(ecFile) && !ecFile &&
                    _wcsicmp(it->path().extension().c_str(), L".iso") == 0) {
                    defaultIso = std::filesystem::absolute(it->path(), ecFile).lexically_normal().wstring();
                    break;
                }
                it.increment(ecDir);
            }
            if (!defaultIso.empty()) break;
        }
    } catch (...) {}

    auto mountedInstallImgs = dism::DismManager::discoverMountedInstallImages();
    if (defaultIso.empty() && mountedInstallImgs.size() == 1) {
        defaultIso = mountedInstallImgs[0];
    } else if (defaultIso.empty() && mountedInstallImgs.size() > 1) {
        MenuPickerConfig imgCfg;
        imgCfg.envBadge = envBadge;
        imgCfg.bcdTarget = bcdTarget;
        imgCfg.subTitle = L"Multiple Windows Setup Images Detected — Choose Source ([1-9] or [Esc] to Enter Custom):";
        for (const auto& img : mountedInstallImgs) {
            imgCfg.items.push_back({ { img, L"Setup Image", Color::CYAN }, L"", L"", L"", Color::CYAN });
        }
        imgCfg.items.push_back({ { L"Enter Custom .ISO / .WIM / .ESD Path...", L"Custom", Color::YELLOW }, L"", L"", L"", Color::YELLOW });
        imgCfg.maxRowsWithoutPanelOffset = 8;
        imgCfg.footerTiers = {
            L" [\x2191\x2193] Move   [Enter/1-9] Select Source   [+/-] Text Size   [Esc] Custom Path",
            L" [Enter/1-9] Select  [+/-] Font  [Esc] Custom"
        };
        int imgSel = runMenuPicker(imgCfg);
        if (imgSel >= 0 && static_cast<size_t>(imgSel) < mountedInstallImgs.size()) {
            defaultIso = mountedInstallImgs[static_cast<size_t>(imgSel)];
        } else {
            defaultIso.clear();
        }
    }
    std::wstring sourceTip =
        L"Tip: In File Explorer hold Shift + Right-Click -> 'Copy as path' (or Ctrl+Shift+C), then paste here with Ctrl+V or Right-Click. Press [Enter] for detected path.";
    if (!mountedInstallImgs.empty()) {
        std::wstring detectedList;
        for (size_t i = 0; i < mountedInstallImgs.size() && i < 3; ++i) {
            if (i > 0) detectedList += L" , ";
            detectedList += mountedInstallImgs[i];
        }
        sourceTip = L"Detected Windows Setup media: " + detectedList +
                    L". Press [Enter] for default or type another .ISO / install.wim path.";
    }

    std::vector<HelpEntry> isoHelp = {
        {
            L"Step 1: Choose Source Image (.iso / Drive / .wim / .esd)",
            L"Temporarily mounts a Windows .ISO file (automatically ejected on finish or cancel) or reads install.wim / install.esd directly.",
            L"No changes made to your ISO file; mounted drive letter is released automatically when done.",
            Color::GREEN, Color::GREEN
        },
        {
            isStd ? L"Step 2: Choose Target Physical Drive" : L"Step 2: Create Target Virtual Disk",
            isStd ? L"Pick one non-system SSD/NVMe/HDD/USB drive. Protected system drives, pagefiles, mounted virtual disks, and install source drives are blocked."
                  : L"Creates a Dynamic (~4 MB start) or Fixed virtual hard disk (.vhdx for Win 8-11, .vhd for Win 7).",
            isStd ? L"Requires typing 'WIPE DISK N' before erasing partitions."
                  : L"Non-destructive to existing files on your host drive.",
            Color::CYAN, Color::YELLOW
        },
        {
            L"Step 3: Deployment Features, Drivers & Setup",
            L"Customize Local Admin creation, OOBE screens, PC Name, Windows 11 hardware & BitLocker checks, and offline .inf / Master-PC driver injection.",
            L"Validated and staged before installing Windows onto your target.",
            Color::YELLOW, Color::YELLOW
        },
        {
            isStd ? L"Step 4: Install, WinRE Recovery & Bootloader" : L"Step 4: Choose Target Boot Menu",
            isStd ? L"Creates EFI + MSR + Windows + 1 GB Recovery partitions, applies Windows, registers offline WinRE, writes bcdboot, and hides boot/recovery letters."
                  : L"Choose Active System Boot Menu, External EFI partition, Custom .bcd file, or Skip.",
            isStd ? L"All temporary boot & recovery drive letters hide automatically when finished."
                  : L"Saves a backup of the chosen Boot Menu first before adding the startup entry.",
            Color::CYAN, Color::GREEN
        }
    };

    std::wstring sourceDefault = defaultIso;
    int infoRowAfterMount = 7;
    for (;;) {
        drawScreenFrame(envBadge, bcdTarget, L"Select Windows ISO or Image (Press [Esc] to cancel)",
                        L" Type path and press [Enter] (or Enter for default)   |   [Esc] Cancel", false);
        int promptLines = drawWrappedText(5, 4, (std::max)(3, w - 6), (std::min)(2, (std::max)(1, (h - 1) - 5)),
                                        L"Windows .ISO file path, mounted drive (e.g. E:), or install.wim path:", Color::CYAN);
        int inputRow = (std::min)(5 + promptLines, (std::max)(5, h - 2));
        if (h >= 16) {
            drawActionInfoPanel(inputRow + 2, w, (std::max)(4, (h - 1) - (inputRow + 2)),
                                isStd ? L"Windows Standard Installer (Master PC / WinPE)" : L"Windows VHDX Installer",
                                isStd ? L"Installs a full, bootable bare-metal Windows OS onto any target drive with official partitions, WinRE recovery, setup bypasses & drivers."
                                      : L"Creates a bootable Windows 7, 8/8.1, 10, or 11 virtual disk from an .ISO file with optional USB drivers, setup automation & Win11 bypasses.",
                                sourceTip,
                                Color::CYAN);
        }
        drawFooterTiers(h - 1, w, {
            L" Enter .ISO path, drive letter (e.g. E:), or install.wim path   |   [Ctrl+V / Right-Click] Paste   |   [Esc] Cancel",
            L" Enter .ISO / drive letter (E:) / .wim path   |   [Esc] Cancel"
        });

        moveCursor(inputRow, 4);
        bool pathCancelled = false;
        std::wstring rawInput = inputString(L"> ", 260, sourceDefault, &pathCancelled);
        clearArea(inputRow + 1, h - 2);
        if (pathCancelled) return false;

        std::wstring inputPath = core::normalizeDriveRootInput(core::stripQuotesAndTrim(rawInput));
        if (inputPath.empty()) return false;

        if (GetFileAttributesW(inputPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            LOG_ERR(L"Specified image or path does not exist: " + inputPath);
            showModalMessage(L"Error", L"The specified file or path does not exist:\n" + inputPath, Color::RED);
            sourceDefault = inputPath;
            continue;
        }

        out.isoGuard.detach();
        out.imageFile.clear();

        if (core::hasExtensionIgnoreCase(inputPath, L".iso")) {
            drawScreenFrame(envBadge, bcdTarget, L"Opening ISO Image...",
                            L" Mounting ISO image temporarily...", false);
            int mountRows = drawWrappedText(5, 4, (std::max)(3, w - 8), (std::min)(3, (std::max)(1, (h - 1) - 5)),
                                            L"Opening ISO file: " + inputPath, Color::YELLOW);
            infoRowAfterMount = (std::min)(5 + mountRows + 1, (std::max)(5, h - 4));

            std::wstring mountErr;
            wchar_t isoDrive = dism.mountIso(inputPath, out.isoGuard, &mountErr);
            if (isoDrive != 0) {
                out.imageFile = dism.findInstallImage(std::wstring(1, isoDrive) + L":\\");
            } else {
                // Check if extracted sources\install.{wim,esd,swm} sits alongside the ISO as an immediate fallback
                std::wstring nearbyImg;
                std::filesystem::path isoParent = std::filesystem::path(inputPath).parent_path();
                if (!isoParent.empty()) {
                    nearbyImg = dism.findInstallImage(isoParent.wstring());
                }
                std::wstring msg = mountErr.empty()
                    ? L"Failed to open ISO image or assign a drive letter.\nMake sure vhdbootmgr is running as Administrator."
                    : mountErr;
                if (!nearbyImg.empty()) {
                    if (confirmAction(msg + L"\n\nFound extracted install image nearby:\n  " + nearbyImg +
                                      L"\n\nUse this install image instead?",
                                      L"Use Found Image", L"Enter Another Path")) {
                        out.inputPath = nearbyImg;
                        out.imageFile = nearbyImg;
                        infoRowAfterMount = 5;
                        break;
                    }
                    sourceDefault = nearbyImg;
                } else {
                    showModalMessage(L"ISO Mount Failed",
                                     msg + L"\n\nTip: Enter an extracted folder, mounted drive (e.g. D:\\), or sources\\install.wim directly.",
                                     Color::RED);
                    sourceDefault = isoParent.empty() ? L"" : isoParent.wstring();
                }
                continue;
            }
        } else {
            drawScreenFrame(envBadge, bcdTarget, L"Reading Windows Image...",
                            L" Reading Windows editions from image...", false);
            infoRowAfterMount = 5;
            out.imageFile = dism.findInstallImage(inputPath);
        }

        if (out.imageFile.empty()) {
            LOG_ERR(L"Could not find install image (install.wim/esd/swm) in: " + inputPath);
            out.isoGuard.detach();
            showModalMessage(L"Error", L"Could not find Windows install image (install.wim, install.esd, or install.swm) in:\n" + inputPath, Color::RED);
            sourceDefault = inputPath;
            continue;
        }
        out.inputPath = inputPath;
        break;
    }

    if ((h - 1) - infoRowAfterMount > 0) {
        clearArea(infoRowAfterMount, h - 2);
        drawWrappedText(infoRowAfterMount, 4, (std::max)(3, w - 8), (std::min)(3, (h - 1) - infoRowAfterMount),
                        L"Reading Windows editions from: " + out.imageFile, Color::YELLOW);
    }

    std::wstring wimErr;
    auto editions = dism.getWimInfo(out.imageFile, &wimErr);
    if (editions.empty()) {
        showModalMessage(L"Error",
                         wimErr.empty()
                             ? (L"Could not read Windows editions from " + out.imageFile + L"\nMake sure you are running as Administrator.")
                             : wimErr,
                         Color::RED);
        return false;
    }

    MenuPickerConfig edCfg;
    edCfg.envBadge = envBadge;
    edCfg.bcdTarget = bcdTarget;
    edCfg.subTitle = L"Select Windows Edition to Install ([1-9] or Arrow Keys):";
    edCfg.helpTitle = L"Install Windows from ISO - Help";
    edCfg.helpEntries = isoHelp;
    edCfg.maxRowsWithPanelOffset = 13;
    edCfg.maxRowsWithoutPanelOffset = 7;
    edCfg.panelMinHeight = 20;
    edCfg.footerTiers = {
        L" [\x2191\x2193] Move   [Enter] Select   [1-9] Quick Select   [H] Help   [+/-] Text Size   [Esc] Cancel",
        L" [\x2191\x2193] Move  [Enter] Select  [H]elp  [+/-] Font  [Esc] Cancel"
    };
    for (const auto& ed : editions) {
        std::wstring archTag = !ed.architecture.empty() ? (L" (" + ed.architecture + L")") : L"";
        MenuItem item{ ed.name + archTag + L" - " + ed.getFormattedSize(),
                       L"Image #" + std::to_wstring(ed.index), Color::GREEN };
        std::wstring archLabel = ed.architecture.empty() ? L"Unknown architecture" : ed.architecture;
        std::wstring famName = ed.getVersionFamilyName();
        bool willBeWin7 = (ed.getVersionFamily() == dism::WindowsVersionFamily::WINDOWS_7);
        std::wstring sideNote = isStd
            ? (willBeWin7 ? L"Standard Install: Windows 7 recommends Legacy BIOS / MBR layout."
                          : L"Standard Install: Will partition and install cleanly to physical drive.")
            : (willBeWin7 ? L"VHDX Install: Will create a Windows 7 compatible .vhd disk (MBR)."
                          : L"VHDX Install: Will create a modern UEFI .vhdx virtual disk (GPT).");
        edCfg.items.push_back({
            item,
            ed.name,
            L"Architecture: " + archLabel + L"  |  Size: " + ed.getFormattedSize() +
                (famName != L"Windows (Unknown Version)" ? (L"  |  Version: " + famName) : L""),
            sideNote,
            Color::CYAN
        });
    }

    const int selectedEd = runMenuPicker(edCfg);
    if (selectedEd < 0) return false;

    const size_t edIdx = static_cast<size_t>(selectedEd);
    uint32_t chosenIndex = editions[edIdx].index;

    dism::WimImageInfo detailedEd;
    if (dism.getEditionDetail(out.imageFile, chosenIndex, detailedEd)) {
        if (!detailedEd.name.empty()) editions[edIdx].name = detailedEd.name;
        if (!detailedEd.description.empty()) editions[edIdx].description = detailedEd.description;
        if (detailedEd.sizeBytes > 0) editions[edIdx].sizeBytes = detailedEd.sizeBytes;
        if (!detailedEd.architecture.empty()) editions[edIdx].architecture = detailedEd.architecture;
        if (!detailedEd.versionStr.empty()) editions[edIdx].versionStr = detailedEd.versionStr;
        if (detailedEd.majorVersion > 0) {
            editions[edIdx].majorVersion = detailedEd.majorVersion;
            editions[edIdx].minorVersion = detailedEd.minorVersion;
        }
        if (detailedEd.buildNumber > 0) editions[edIdx].buildNumber = detailedEd.buildNumber;
    } else {
        LOG_WARN(L"dism.getEditionDetail failed for index " + std::to_wstring(chosenIndex) + L"; using /Get-WimInfo summary metadata.");
    }

    out.edition = editions[edIdx];
    out.versionFamily = out.edition.getVersionFamily();
    out.isWin7 = (out.versionFamily == dism::WindowsVersionFamily::WINDOWS_7);
    out.isWin11OrNewer = (out.versionFamily == dism::WindowsVersionFamily::WINDOWS_11 ||
                          out.versionFamily == dism::WindowsVersionFamily::WINDOWS_FUTURE);
    return true;
}

struct TargetDiskCandidate {
    disk::PhysicalDiskInfo disk;
    disk::BareMetalDiskValidation validation;
};

std::vector<TargetDiskCandidate> enumerateTargetDiskCandidates(const std::vector<uint32_t>& blockedSourceDisks) {
    auto rawDisks = disk::enumerateDisks();
    std::vector<TargetDiskCandidate> out(rawDisks.size());
    for (size_t i = 0; i < rawDisks.size(); ++i) {
        out[i].disk = std::move(rawDisks[i]);
        out[i].validation = disk::inspectBareMetalTargetDisk(out[i].disk, blockedSourceDisks);
    }
    return out;
}

bool selectStandardTargetDisk(const std::wstring& envBadge,
                              const std::wstring& bcdTarget,
                              const SelectedIsoEdition& selEd,
                              const std::vector<uint32_t>& blockedSourceDisks,
                              disk::PhysicalDiskInfo& outDisk,
                              disk::BareMetalDiskValidation& outValidation)
{
    auto candidates = enumerateTargetDiskCandidates(blockedSourceDisks);

    int selected = 0;
    while (true) {
        if (candidates.empty()) selected = 0;
        else if (selected >= static_cast<int>(candidates.size())) selected = static_cast<int>(candidates.size()) - 1;

        int w = getConsoleWidth();
        int h = getConsoleHeight();
        drawScreenFrame(envBadge, bcdTarget, L"Select Target Drive for Clean Windows Install ([1-9] or Arrows):");

        std::vector<MenuItem> items(candidates.size());
        for (size_t i = 0; i < candidates.size(); ++i) {
            const auto& d = candidates[i].disk;
            const auto& val = candidates[i].validation;
            std::wstring label = L"Disk " + std::to_wstring(d.diskNumber) + L": " + d.model +
                                 L" [" + d.getBusTypeString() + L", " + d.getFormattedSize() +
                                 L", " + d.getPartStyleString() + L"]";
            std::wstring badge;
            Color badgeClr = Color::GREEN;
            if (d.isSystemOrBoot) {
                badge = L"SYSTEM DRIVE";
                badgeClr = Color::YELLOW;
            } else if (!val.allowed && val.hasPagefile) {
                badge = L"PAGEFILE";
                badgeClr = Color::RED;
            } else if (!val.allowed && val.hasAttachedVirtualDisk) {
                badge = L"VHDX HOST";
                badgeClr = Color::RED;
            } else if (!val.allowed) {
                badge = L"INSTALL SOURCE";
                badgeClr = Color::RED;
            } else {
                badge = L"Ready";
                badgeClr = Color::GREEN;
            }
            items[i] = { std::move(label), std::move(badge), badgeClr };
        }

        if (items.empty()) {
            drawWrappedText(5, 4, (std::max)(3, w - 8), (std::min)(3, (std::max)(1, (h - 1) - 5)),
                            L"No physical drives detected. Connect a drive and press [F5] Refresh.",
                            Color::YELLOW);
        } else {
            int maxMenuH = (h >= 21) ? (std::max)(2, h - 14) : (std::max)(2, h - 8);
            int rowsDrawn = drawMenu(items, selected, 5, 4, maxMenuH, true);
            if (h >= 21 && selected >= 0 && selected < static_cast<int>(candidates.size())) {
                const auto& d = candidates[static_cast<size_t>(selected)].disk;
                const auto& val = candidates[static_cast<size_t>(selected)].validation;
                std::wstring desc;
                if (!val.allowed) {
                    desc = L"BLOCKED: " + val.blockReason;
                } else if (val.existingWarnings.empty()) {
                    desc = L"Disk " + std::to_wstring(d.diskNumber) + L" has no existing partitions (blank / unallocated). Ready for clean Windows install.";
                } else {
                    desc = L"Existing partitions (WILL BE ERASED): ";
                    for (size_t wi = 0; wi < val.existingWarnings.size() && wi < 4; ++wi) {
                        if (wi > 0) desc += L"; ";
                        desc += val.existingWarnings[wi];
                    }
                    if (val.existingWarnings.size() > 4) desc += L"; ...";
                }
                std::wstring side = val.allowed
                    ? L"Selecting this drive opens the Features Checklist (nothing is erased until you type 'WIPE DISK " +
                      std::to_wstring(d.diskNumber) + L"')."
                    : L"Protected drive: cannot be wiped in Standard Install mode.";
                int pRow = 5 + rowsDrawn + 1;
                drawActionInfoPanel(pRow, w, h - pRow - 1,
                                    L"Drive " + std::to_wstring(d.diskNumber) + L" (" + d.getFormattedSize() + L")",
                                    desc, side,
                                    val.allowed ? Color::CYAN : Color::RED);
            }
        }

        drawFooterTiers(h - 1, w, {
            L" [\x2191\x2193] Move   [Enter/1-9] Select Drive   [F5] Refresh Drives   [H] Help   [+/-] Text Size   [Esc] Cancel",
            L" [Enter/1-9] Select  [F5] Refresh  [H] Help  [Esc] Cancel"
        });

        auto ev = readKey();
        if (handleFontResizeKey(ev)) continue;

        bool pickDrive = false;
        if (ev.key == Key::UP || ev.key == Key::CHAR_K) {
            if (!candidates.empty()) selected = (selected - 1 + static_cast<int>(candidates.size())) % static_cast<int>(candidates.size());
        } else if (ev.key == Key::DOWN || ev.key == Key::CHAR_J) {
            if (!candidates.empty()) selected = (selected + 1) % static_cast<int>(candidates.size());
        } else if (ev.key == Key::HOME) {
            selected = 0;
        } else if (ev.key == Key::END) {
            if (!candidates.empty()) selected = static_cast<int>(candidates.size()) - 1;
        } else if (ev.key == Key::PAGE_UP) {
            if (!candidates.empty()) selected = (std::max)(0, selected - 5);
        } else if (ev.key == Key::PAGE_DOWN) {
            if (!candidates.empty()) selected = (std::min)(static_cast<int>(candidates.size()) - 1, selected + 5);
        } else if (ev.key == Key::F5 || ev.key == Key::CHAR_R) {
            uint32_t prevNum = candidates.empty() ? 0 : candidates[static_cast<size_t>(selected)].disk.diskNumber;
            candidates = enumerateTargetDiskCandidates(blockedSourceDisks);
            selected = 0;
            for (size_t i = 0; i < candidates.size(); ++i) {
                if (candidates[i].disk.diskNumber == prevNum) { selected = static_cast<int>(i); break; }
            }
        } else if (ev.key == Key::CHAR_H || ev.ch == L'?') {
            showHelpModal(L"Choosing Target Physical Drive — Help", {
                {
                    L"Protected Drives (Blocked Automatically)",
                    L"Any drive containing your active Windows OS, pagefile, a mounted virtual disk, vhdbootmgr.exe, or the setup .ISO/.WIM source is blocked automatically.",
                    L"Zero chance of wiping the PC's running disk or WinPE setup USB.",
                    Color::GREEN, Color::GREEN
                },
                {
                    L"What Gets Erased Later",
                    L"Choosing a drive here does NOT modify anything yet. You will review features and type 'WIPE DISK N' before any partition changes occur.",
                    L"Requires confirmation before diskpart clean runs.",
                    Color::YELLOW, Color::YELLOW
                }
            });
        } else if (ev.key == Key::ESCAPE || ev.key == Key::CHAR_Q) {
            return false;
        } else if (ev.key == Key::ENTER && !candidates.empty()) {
            pickDrive = true;
        } else if (ev.ch >= L'1' && ev.ch <= L'9') {
            int dIdx = ev.ch - L'1';
            if (dIdx < static_cast<int>(candidates.size())) {
                selected = dIdx;
                pickDrive = true;
            }
        }

        if (!pickDrive) continue;

        const auto& chosen = candidates[static_cast<size_t>(selected)].disk;
        const auto& val = candidates[static_cast<size_t>(selected)].validation;
        if (!val.allowed) {
            showModalMessage(L"Drive Protected", L"Cannot install onto Disk " + std::to_wstring(chosen.diskNumber) +
                             L":\n\n" + val.blockReason, Color::RED);
            continue;
        }

        constexpr uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
        if (chosen.sizeBytes < 4ULL * kGiB) {
            showModalMessage(L"Drive Too Small",
                             L"Disk " + std::to_wstring(chosen.diskNumber) + L" (" + chosen.getFormattedSize() +
                             L") is smaller than 4 GB and cannot hold Windows.",
                             Color::RED);
            continue;
        }

        uint64_t minRecGb = selEd.isWin7 ? 10ULL : 16ULL;
        if (selEd.edition.sizeBytes > 0) {
            uint64_t edNeededGb = (selEd.edition.sizeBytes + (3ULL * kGiB) + (kGiB - 1)) / kGiB;
            if (edNeededGb > minRecGb) minRecGb = edNeededGb;
        }
        if (chosen.sizeBytes < minRecGb * kGiB) {
            if (!confirmAction(L"Disk " + std::to_wstring(chosen.diskNumber) + L" (" + chosen.getFormattedSize() +
                               L") is smaller than the recommended " + std::to_wstring(minRecGb) +
                               L" GB for " + selEd.edition.name + L".\nDISM may run out of space. Continue anyway?",
                               L"Continue", L"Choose Another")) {
                continue;
            }
        }

        if (chosen.busType == disk::BusType::USB) {
            if (!confirmAction(L"Disk " + std::to_wstring(chosen.diskNumber) +
                               L" is connected over USB (" + chosen.model + L").\n\n"
                               L"If this is an SSD in a USB adapter destined for another PC (or external USB boot), that works cleanly.\n"
                               L"Older removable-bit USB flash sticks may fail on Windows 7/8 multi-partition setups.\n\nUse this USB drive?",
                               L"Use This Drive", L"Choose Another")) {
                continue;
            }
        }

        outDisk = chosen;
        outValidation = val;
        return true;
    }
}

bool configureDeploymentFeatures(const core::SystemInfo& sysInfo,
                                 const std::wstring& envBadge,
                                 const std::wstring& bcdTarget,
                                 IsoInstallMode mode,
                                 const SelectedIsoEdition& selEd,
                                 const disk::PhysicalDiskInfo* targetDisk,
                                 DeploymentOptions& opts)
{
    bool isStd = (mode == IsoInstallMode::STANDARD_DRIVE);
    opts = DeploymentOptions{};
    opts.oobeMode = OobeSetupMode::AUTO_LOCAL_ADMIN;
    opts.adminUsername = L"Admin";
    opts.win11BypassesAndNoBitLocker = selEd.isWin11OrNewer;
    opts.usbExternalBootTweaks = !isStd || (targetDisk && targetDisk->busType == disk::BusType::USB);
    constexpr uint64_t kMaxMbrBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    bool diskExceedsMbrLimit = (isStd && targetDisk != nullptr && targetDisk->sizeBytes > kMaxMbrBytes);
    if (isStd) {
        bool hostUefi = core::isUefiFirmware();
        if (diskExceedsMbrLimit) {
            opts.layoutStyle = disk::BareMetalLayoutStyle::GPT_UEFI;
            if (selEd.isWin7) {
                showModalMessage(L"2 TB+ Drive Requires GPT",
                                 L"Disk " + std::to_wstring(targetDisk->diskNumber) + L" (" + targetDisk->getFormattedSize() +
                                 L") exceeds the 2 TiB MBR partition limit.\n\n"
                                 L"Layout has been set to UEFI (GPT). Note: Windows 7 requires UEFI-capable firmware/CSM support or a <= 2 TB drive for Legacy BIOS MBR.",
                                 Color::YELLOW);
            }
        } else {
            bool isX86Edition = (core::toLower(core::trim(selEd.edition.architecture)) == L"x86");
            opts.layoutStyle = (!hostUefi || selEd.isWin7 || isX86Edition)
                ? disk::BareMetalLayoutStyle::MBR_BIOS
                : disk::BareMetalLayoutStyle::GPT_UEFI;
        }
        opts.createRecoveryPartition = disk::isReagentcAvailable();
        opts.syncUefiFirmware = sysInfo.isWinPE && core::isUefiFirmware() &&
                                (opts.layoutStyle == disk::BareMetalLayoutStyle::GPT_UEFI);
        opts.osPartitionLabel = L"Windows";
    }

    auto cycleOobeLabel = [](OobeSetupMode m) -> std::wstring {
        switch (m) {
        case OobeSetupMode::AUTO_LOCAL_ADMIN:       return L"Auto Local Admin + Skip Setup";
        case OobeSetupMode::STANDARD_OOBE_LOCAL_OK: return L"Standard OOBE (Local Account Allowed)";
        case OobeSetupMode::STOCK_WINDOWS_OOBE:     return L"Stock Windows Setup (Unmodified)";
        }
        return L"Auto Local Admin";
    };

    auto& dism = dism::DismManager::instance();
    std::wstring hostArch = core::getHostArchitecture();
    std::wstring edArch = core::normalizeArchToken(selEd.edition.architecture);
    bool archCompatibleForHarvest = sysInfo.isWinPE ||
                                    (edArch.empty() || hostArch.empty() || edArch == hostArch);
    bool isWin8Family = (selEd.versionFamily == dism::WindowsVersionFamily::WINDOWS_8);
    bool isWin10Family = (selEd.versionFamily == dism::WindowsVersionFamily::WINDOWS_10);
    bool isWin7Or8 = (selEd.isWin7 || isWin8Family);
    bool isWin11_24H2Plus = (selEd.isWin11OrNewer &&
                             (selEd.edition.buildNumber >= 26100 || selEd.edition.majorVersion >= 11));
    if (isWin7Or8) {
        opts.win11BypassesAndNoBitLocker = false;
    }

    int sel = 0;
    while (true) {
        std::vector<MenuItem> items;
        std::vector<std::wstring> notes;

        // [1] First-time setup mode
        items.push_back({
            L"First-Time Setup: " + cycleOobeLabel(opts.oobeMode),
            opts.oobeMode == OobeSetupMode::AUTO_LOCAL_ADMIN ? L"Auto Admin"
                : (opts.oobeMode == OobeSetupMode::STANDARD_OOBE_LOCAL_OK ? L"OOBE + Local" : L"Stock"),
            Color::GREEN
        });
        notes.push_back(L"Cycles between automatic Local Admin login, standard Windows Welcome screens allowing local accounts (BypassNRO), and unmodified Stock Setup.");

        // [2] Admin Username & Password
        bool acctEnabled = (opts.oobeMode == OobeSetupMode::AUTO_LOCAL_ADMIN) ||
                           (opts.oobeMode == OobeSetupMode::STANDARD_OOBE_LOCAL_OK && isWin11_24H2Plus);
        std::wstring acctVal = acctEnabled
            ? (opts.adminUsername + (opts.adminPassword.empty() ? L" (no password)" : L" (password set)"))
            : L"(Ignored unless Auto Local Admin / Win11 24H2+)";
        items.push_back({
            L"Local Admin Account: " + acctVal,
            acctEnabled ? L"Edit" : L"Auto Only",
            acctEnabled ? Color::CYAN : Color::DEFAULT
        });
        notes.push_back(isWin11_24H2Plus && opts.oobeMode == OobeSetupMode::STANDARD_OOBE_LOCAL_OK
            ? L"Windows 11 24H2+ (Build 26100+) blocks BypassNRO: Standard OOBE mode will provision this local admin via minimal oobeSystem unattend.xml."
            : L"Customize the local Administrator username and optional login password used during Auto Local Admin first-time setup.");

        // [3] PC Name
        std::wstring pcLabel = opts.computerName.empty() ? L"Auto-Generated (DESKTOP-XXXXXX)" : opts.computerName;
        items.push_back({
            L"Custom PC Name: " + pcLabel,
            opts.computerName.empty() ? L"Auto" : L"Custom",
            Color::CYAN
        });
        notes.push_back(L"Optional Windows computer name (max 15 letters/numbers/hyphens) applied via unattend.xml & offline SYSTEM hive.");

        // [4] Win11 bypasses & BitLocker
        std::wstring bypassTitle = isWin7Or8
            ? (selEd.isWin7 ? L"Win11 Hardware / BitLocker Bypass: N/A (Windows 7)"
                            : L"Win11 Hardware / BitLocker Bypass: N/A (Windows 8/8.1)")
            : (selEd.isWin11OrNewer
                   ? L"Win11 Hardware Bypass & No Auto-BitLocker"
                   : L"Disable Automatic BitLocker Encryption (Win10)");
        items.push_back({
            bypassTitle,
            isWin7Or8 ? L"N/A" : (opts.win11BypassesAndNoBitLocker ? L"ON" : L"OFF"),
            isWin7Or8 ? Color::DEFAULT : (opts.win11BypassesAndNoBitLocker ? Color::GREEN : Color::YELLOW)
        });
        notes.push_back(isWin7Or8
            ? L"Windows 7 / 8.x do not use LabConfig, MoSetup, BypassNRO, or modern Device Encryption."
            : (isWin10Family
                   ? L"Windows 10 skips LabConfig/MoSetup; prevents automatic Device Encryption and hides online account screens."
                   : L"Bypasses setup checks (TPM/Secure Boot/RAM/CPU) and disables Device Encryption. Advisory: Windows 11 24H2+ (Build 26100+) still requires hardware POPCNT & SSE4.2 CPU instructions at the kernel level."));

        // [5] Add Drivers
        std::wstring drvText = L"None";
        std::wstring drvBadge = L"None";
        Color drvColor = Color::DEFAULT;
        if (opts.driverMode == DriverSourceMode::FOLDER_OR_INF) {
            drvText = L"Folder/.inf: " + opts.driverFolderPath;
            drvBadge = L"Custom";
            drvColor = Color::GREEN;
        } else if (opts.driverMode == DriverSourceMode::MASTER_PC_HARVEST) {
            drvText = sysInfo.isWinPE
                ? (opts.offlineHarvestLabel.empty() ? L"Harvest Offline Windows Drivers" : (L"Harvest from " + opts.offlineHarvestLabel))
                : L"Copy Non-Microsoft Drivers from Master PC";
            drvBadge = sysInfo.isWinPE ? L"Offline PC" : L"Master PC";
            drvColor = Color::YELLOW;
        }
        items.push_back({ L"Add Drivers During Install: " + drvText, drvBadge, drvColor });
        notes.push_back(L"Inject storage (Intel VMD/NVMe), LAN/Wi-Fi, or chipset .inf drivers offline before first boot, or harvest drivers from this Master PC for identical models.");

        // [6] USB & External Boot Drivers
        items.push_back({
            L"USB & External Boot Support (BootDriverFlags / No Fast Startup)",
            opts.usbExternalBootTweaks ? L"ON" : L"OFF",
            opts.usbExternalBootTweaks ? Color::GREEN : Color::DEFAULT
        });
        notes.push_back(selEd.isWin7
            ? L"Configures Windows 7 USB storage services and drive polling timeout for external/USB startup."
            : L"Loads USB/NVMe boot drivers early and disables Fast Startup so external USB or moved drives boot reliably.");

        if (isStd) {
            bool isGpt = (opts.layoutStyle == disk::BareMetalLayoutStyle::GPT_UEFI);
            items.push_back({
                std::wstring(L"Partition & Boot Mode: ") + (isGpt ? L"UEFI (GPT Layout)" : L"Legacy BIOS (MBR Layout)"),
                isGpt ? L"UEFI GPT" : L"BIOS MBR",
                Color::CYAN
            });
            notes.push_back(isGpt
                ? (diskExceedsMbrLimit
                       ? L"Official Windows UEFI layout: 500 MB FAT32 EFI + 16 MB MSR + Windows NTFS (+ optional 1 GB Recovery). Legacy BIOS (MBR) is disabled because this drive exceeds 2 TiB."
                       : L"Official Windows UEFI layout: 500 MB FAT32 EFI + 16 MB MSR + Windows NTFS (+ optional 1 GB Recovery).")
                : L"Legacy BIOS layout: 500 MB System Reserved (Active) + Windows NTFS (+ optional 1 GB Recovery). Ideal for older non-UEFI target PCs.");

            uint32_t recMb = targetDisk ? disk::computeBareMetalRecoveryMb(targetDisk->sizeBytes, true) : 1000;
            std::wstring recLabel = !opts.createRecoveryPartition
                ? L"OFF (WinRE stays inside Windows folder)"
                : (recMb > 0 ? (L"ON (" + std::to_wstring(recMb) + L" MB hidden Recovery Partition)")
                             : L"Auto-Skipped (Drive < 18 GB)");
            items.push_back({
                L"WinRE Recovery Partition: " + recLabel,
                (opts.createRecoveryPartition && recMb > 0) ? L"ON" : L"OFF",
                (opts.createRecoveryPartition && recMb > 0) ? Color::GREEN : Color::YELLOW
            });
            notes.push_back(L"Creates a dedicated hidden WinRE Recovery partition matching standard Windows Setup and registers Winre.wim cleanly offline.");

            std::wstring syncLabel = isGpt
                ? (opts.syncUefiFirmware ? L"Sync UEFI Boot" : L"Master PC Safe")
                : L"MBR Active";
            items.push_back({
                L"Partition Label: '" + opts.osPartitionLabel + L"' | Boot Menu: " +
                    (isGpt ? (opts.syncUefiFirmware ? L"Update PC NVRAM" : L"Keep Master PC Untouched") : L"Target MBR"),
                syncLabel,
                (isGpt && opts.syncUefiFirmware) ? Color::YELLOW : Color::GREEN
            });
            notes.push_back(L"Edit NTFS volume label (default 'Windows') and toggle whether UEFI bcdboot writes a firmware entry to THIS PC's NVRAM (OFF keeps Master PC untouched).");
        }

        if (sel >= static_cast<int>(items.size())) sel = static_cast<int>(items.size()) - 1;

        int w = getConsoleWidth();
        int h = getConsoleHeight();
        drawScreenFrame(envBadge, bcdTarget,
                        isStd
                            ? (L"Configure Features — Disk " + std::to_wstring(targetDisk ? targetDisk->diskNumber : 0) + L" (" + selEd.edition.name + L")")
                            : (L"Configure Features — Virtual Disk (" + selEd.edition.name + L")"));

        int maxMenuH = (h >= 21) ? (std::max)(2, h - 14) : (std::max)(2, h - 8);
        int rowsDrawn = drawMenu(items, sel, 5, 4, maxMenuH, true);

        if (h >= 21 && sel >= 0 && sel < static_cast<int>(notes.size())) {
            int pRow = 5 + rowsDrawn + 1;
            drawActionInfoPanel(pRow, w, h - pRow - 1,
                                items[static_cast<size_t>(sel)].label,
                                notes[static_cast<size_t>(sel)],
                                L"Press [1-9] or [Enter] to edit/toggle an option, then press [S] when ready to continue.",
                                Color::CYAN);
        }

        drawFooterTiers(h - 1, w, {
            L" [1-9] Toggle/Edit Option   [Enter] Edit Highlighted   [S] Start / Next ->   [H] Help   [+/-] Text Size   [Esc] Cancel",
            L" [1-9/Enter] Toggle/Edit   [S] Continue ->   [H] Help   [Esc] Cancel"
        });

        auto ev = readKey();
        if (handleFontResizeKey(ev)) continue;

        int editIdx = -1;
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
        } else if (ev.key == Key::CHAR_H || ev.ch == L'?') {
            showHelpModal(L"Deployment Features Checklist — Help", {
                {
                    L"Setup Mode & Accounts ([1]-[3])",
                    L"'Auto Local Admin' logs straight into a clean local account without internet. 'Standard OOBE + Local OK' runs the Windows Welcome wizard with Microsoft Account bypass enabled.",
                    L"Applies via unattend.xml & offline SYSTEM/SOFTWARE hives.",
                    Color::GREEN, Color::GREEN
                },
                {
                    L"Windows 11 Bypasses & BitLocker ([4])",
                    L"Injects TPM/Secure Boot/RAM/CPU/Storage LabConfig bypasses and disables automatic Device Encryption. Note: LabConfig bypasses setup checks, while Win11 24H2+ (Build 26100+) still requires hardware POPCNT & SSE4.2 CPU instructions.",
                    L"Recommended ON for portability across different hardware (skipped on Win 7/8/10 as appropriate).",
                    Color::CYAN, Color::GREEN
                },
                {
                    L"Drivers & Boot Firmware ([5]-[9])",
                    L"Inject target NVMe/LAN/chipset .inf drivers offline before first boot, choose UEFI GPT vs BIOS MBR layout, stage size-tiered WinRE Recovery (up to 1 GB, skipped < 18 GiB), and keep Master PC NVRAM clean when prepping external drives.",
                    L"All driver folders and Master-PC driver exports are verified BEFORE wiping any drive.",
                    Color::YELLOW, Color::GREEN
                }
            });
        } else if (ev.ch == L's' || ev.ch == L'S') {
            // Proceed to validation & execution
            if (isStd && opts.layoutStyle == disk::BareMetalLayoutStyle::MBR_BIOS && diskExceedsMbrLimit) {
                showModalMessage(L"MBR 2 TiB Limit Exceeded",
                                 L"Disk " + std::to_wstring(targetDisk->diskNumber) + L" (" + targetDisk->getFormattedSize() +
                                 L") exceeds the 2 TiB MBR partition limit.\n\n"
                                 L"Switch Option [7] Partition & Boot Mode to UEFI (GPT), or choose a drive <= 2 TB.",
                                 Color::RED);
                continue;
            }
            std::wstring cleanLabel = disk::sanitizeVolumeLabel(opts.osPartitionLabel, L"Windows");
            if (isStd && !core::isAnsiCodepageRepresentable(cleanLabel)) {
                showModalMessage(L"Invalid Partition Label",
                                 L"The volume label '" + cleanLabel + L"' contains characters incompatible with diskpart.",
                                 Color::YELLOW);
                continue;
            }
            opts.osPartitionLabel = cleanLabel;

            if (opts.driverMode == DriverSourceMode::FOLDER_OR_INF) {
                std::error_code ecDrv;
                if (opts.driverFolderPath.empty() || !std::filesystem::exists(opts.driverFolderPath, ecDrv) || ecDrv) {
                    showModalMessage(L"Driver Path Missing",
                                     L"Driver folder or .inf file does not exist:\n" + opts.driverFolderPath,
                                     Color::YELLOW);
                    continue;
                }
                if (isStd && targetDisk != nullptr) {
                    auto drvDisks = disk::getPhysicalDiskNumbersForPath(opts.driverFolderPath);
                    if (std::find(drvDisks.begin(), drvDisks.end(), targetDisk->diskNumber) != drvDisks.end()) {
                        showModalMessage(L"Blocked: Drivers Inside Target Disk",
                                         L"Driver path '" + opts.driverFolderPath + L"' is stored on Disk " +
                                         std::to_wstring(targetDisk->diskNumber) +
                                         L", which is about to be erased!\nCopy drivers to a different USB/drive or choose Driver Harvest / None.",
                                         Color::RED);
                        continue;
                    }
                }
            } else if (opts.driverMode == DriverSourceMode::MASTER_PC_HARVEST) {
                if (!opts.harvestedTempDir.empty()) {
                    std::lock_guard<std::mutex> tlk(core::EmergencyRegistry::instance().teardownMutex());
                    std::error_code ecDel;
                    std::filesystem::remove_all(opts.harvestedTempDir, ecDel);
                    core::EmergencyRegistry::instance().unregister(opts.harvestedTempDir);
                    opts.harvestedTempDir.clear();
                }
                std::vector<uint32_t> excludedHarvestDisks;
                if (isStd && targetDisk != nullptr) {
                    excludedHarvestDisks.push_back(targetDisk->diskNumber);
                }
                std::vector<wchar_t> excludedHarvestDrives;
                if (sysInfo.isWinPE && opts.offlineHarvestDrive != 0) {
                    excludedHarvestDrives.push_back(opts.offlineHarvestDrive);
                }
                std::wstring harvestDir = dism::DismManager::selectDriverHarvestStagingDir(
                    0, excludedHarvestDisks, excludedHarvestDrives);
                if (harvestDir.empty()) {
                    showModalMessage(L"No Safe Staging Drive",
                                     L"Could not find a writable drive (excluding Disk " +
                                     (targetDisk ? std::to_wstring(targetDisk->diskNumber) : L"target") +
                                     L" and WinPE X: RAMDisk) with at least 256 MB free to stage exported drivers.\n"
                                     L"Connect a writable USB/drive or choose a Driver Folder / None.",
                                     Color::RED);
                    continue;
                }
                clearArea(3, h - 2);
                drawSubHeader(L"Pre-Staging Driver Harvest (Before Any Disk Writes)", w);
                drawStatusBar(L" Exporting non-Microsoft drivers via DISM...", h - 1, w);
                moveCursor(5, 4);
                writePadded(L"Exporting drivers via DISM before modifying any drive... please wait.",
                            (std::max)(3, w - 8), Color::YELLOW);
                core::EmergencyRegistry::instance().registerMount(
                    { core::MountRecord::Type::TEMP_DIR, harvestDir, INVALID_HANDLE_VALUE, L"", 0, 0, L"" });
                std::wstring expErr;
                auto prog = makeCleanDismProgress(6, L"DISM Export-Driver:",
                                                  L"Exporting drivers... please wait.",
                                                  L"Drivers exported cleanly.");
                bool expOk = false;
                if (sysInfo.isWinPE) {
                    disk::EspMountGuard srcMountGuard;
                    wchar_t srcDrv = opts.offlineHarvestDrive;
                    if (srcDrv == 0 && opts.offlineHarvestDisk != UINT32_MAX && opts.offlineHarvestPart != 0) {
                        srcDrv = srcMountGuard.mountOrReuse(opts.offlineHarvestDisk, opts.offlineHarvestPart,
                                                            0, opts.offlineHarvestVolPath);
                    }
                    if (srcDrv == 0) {
                        expErr = L"Could not mount the selected offline Windows partition for driver export.";
                    } else {
                        expOk = dism.exportOfflineDrivers(srcDrv, harvestDir, prog, &expErr);
                    }
                    srcMountGuard.unmount();
                } else {
                    expOk = dism.exportHostDrivers(harvestDir, prog, &expErr);
                }
                if (!expOk) {
                    std::lock_guard<std::mutex> tlk(core::EmergencyRegistry::instance().teardownMutex());
                    std::error_code ecDel;
                    std::filesystem::remove_all(harvestDir, ecDel);
                    core::EmergencyRegistry::instance().unregister(harvestDir);
                    showModalMessage(L"Driver Export Failed",
                                     (expErr.empty() ? L"Could not export drivers." : expErr) +
                                     L"\n\nTarget drive was NOT touched. Choose None or a Driver Folder instead.",
                                     Color::RED);
                    continue;
                }
                opts.harvestedTempDir = harvestDir;
            }
            return true;
        } else if (ev.key == Key::ENTER) {
            editIdx = sel;
        } else if (ev.ch >= L'1' && ev.ch <= L'9') {
            int digitIdx = ev.ch - L'1';
            if (digitIdx < static_cast<int>(items.size())) {
                sel = digitIdx;
                editIdx = digitIdx;
            }
        }

        if (editIdx < 0) continue;

        if (editIdx == 0) {
            if (opts.oobeMode == OobeSetupMode::AUTO_LOCAL_ADMIN) {
                opts.oobeMode = OobeSetupMode::STANDARD_OOBE_LOCAL_OK;
            } else if (opts.oobeMode == OobeSetupMode::STANDARD_OOBE_LOCAL_OK) {
                opts.oobeMode = OobeSetupMode::STOCK_WINDOWS_OOBE;
            } else {
                opts.oobeMode = OobeSetupMode::AUTO_LOCAL_ADMIN;
            }
        } else if (editIdx == 1) {
            bool canEditAcct = (opts.oobeMode == OobeSetupMode::AUTO_LOCAL_ADMIN) ||
                               (opts.oobeMode == OobeSetupMode::STANDARD_OOBE_LOCAL_OK && isWin11_24H2Plus);
            if (!canEditAcct) {
                showModalMessage(L"Notice",
                                 isWin11_24H2Plus
                                     ? L"Switch Option [1] Setup Mode to 'Auto Local Admin' or 'Standard OOBE' to configure a pre-created user account."
                                     : L"Switch Option [1] Setup Mode to 'Auto Local Admin' to configure a pre-created user account.",
                                 Color::CYAN);
                continue;
            }
            drawScreenFrame(envBadge, bcdTarget,
                            L"Configure Local Admin Account ([Esc] keeps current):",
                            L" Enter Windows local username and optional password   |   [Esc] Cancel", false);
            moveCursor(5, 4);
            bool cUser = false;
            std::wstring newUser = core::stripQuotesAndTrim(inputString(L"Local Admin Username: ", 32, opts.adminUsername, &cUser));
            if (cUser) continue;
            if (newUser.empty() || newUser.find_first_of(L"\\/:*?\"<>|@+=[],;") != std::wstring::npos) {
                showModalMessage(L"Invalid Username", L"Username cannot be empty or contain invalid Windows characters (\\ / : * ? \" < > | @ + = , ;).", Color::YELLOW);
                continue;
            }
            if (unattend::UnattendGenerator::hasComputerUserNameCollision(opts.computerName, newUser)) {
                showModalMessage(L"Username / PC Name Collision",
                                 L"Windows Setup forbids the Local Admin Username ('" + newUser +
                                 L"') from matching the PC Name ('" + opts.computerName +
                                 L"').\nChoose a different username or change PC Name.",
                                 Color::YELLOW);
                continue;
            }
            opts.adminUsername = newUser;
            const int passRow = std::clamp<int>(getCursorRow(5) + 2, 5, (std::max)(5, h - 2));
            clearArea(passRow, h - 2);
            moveCursor(passRow, 4);
            bool cPass = false;
            std::wstring newPass = inputString(L"Password (leave empty for blank): ", 64, opts.adminPassword, &cPass);
            if (!cPass) opts.adminPassword = newPass;
        } else if (editIdx == 2) {
            clearArea(3, h - 2);
            drawSubHeader(L"Custom PC Name ([Esc] cancels, blank uses Auto-Generated):", w);
            drawStatusBar(L" Enter PC name (max 15 letters/numbers/-)   |   [Esc] Cancel", h - 1, w);
            moveCursor(5, 4);
            bool cName = false;
            std::wstring rawPc = core::stripQuotesAndTrim(inputString(L"PC Name (leave blank for Auto): ", 32, opts.computerName, &cName));
            if (cName) continue;
            if (rawPc.empty()) {
                opts.computerName.clear();
            } else {
                bool hasAlnum = std::any_of(rawPc.begin(), rawPc.end(), [](wchar_t ch) {
                    return (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') || (ch >= L'0' && ch <= L'9');
                });
                if (!hasAlnum) {
                    showModalMessage(L"Invalid PC Name", L"Enter at least one letter or digit (max 15 A-Z, 0-9, or hyphen).", Color::YELLOW);
                    continue;
                }
                std::wstring sanComp = regoff::sanitizeComputerName(rawPc);
                if (opts.oobeMode != OobeSetupMode::STOCK_WINDOWS_OOBE &&
                    unattend::UnattendGenerator::hasComputerUserNameCollision(sanComp, opts.adminUsername)) {
                    showModalMessage(L"PC Name / Username Collision",
                                     L"Windows Setup forbids PC Name ('" + sanComp +
                                     L"') from matching the Local Admin Username ('" + opts.adminUsername +
                                     L"').\nPick a distinct PC Name.",
                                     Color::YELLOW);
                    continue;
                }
                opts.computerName = sanComp;
            }
        } else if (editIdx == 3) {
            if (!isWin7Or8) {
                opts.win11BypassesAndNoBitLocker = !opts.win11BypassesAndNoBitLocker;
            }
        } else if (editIdx == 4) {
            std::vector<MenuItem> drvItems = {
                { L"None (Use standard Windows inbox drivers)",                    L"None",     Color::DEFAULT },
                { L"Inject Drivers from Folder or .inf File (e.g. NVMe / LAN)...", L"Folder",   Color::GREEN },
                { sysInfo.isWinPE ? L"Copy Non-Microsoft Drivers from Offline Windows OS (This PC)"
                                  : L"Copy Non-Microsoft Drivers from This Master PC",
                  sysInfo.isWinPE ? L"Offline PC" : L"Master PC", Color::YELLOW }
            };
            int drvSel = 0;
            if (opts.driverMode == DriverSourceMode::FOLDER_OR_INF) drvSel = 1;
            else if (opts.driverMode == DriverSourceMode::MASTER_PC_HARVEST) drvSel = 2;

            MenuPickerConfig drvCfg;
            drvCfg.envBadge = envBadge;
            drvCfg.bcdTarget = bcdTarget;
            drvCfg.subTitle = L"Choose Driver Injection Source ([1-3] or Arrows):";
            drvCfg.initialSelected = drvSel;
            drvCfg.maxRowsWithoutPanelOffset = 7;
            drvCfg.footerTiers = {
                L" [\x2191\x2193] Move   [Enter/1-3] Select   [+/-] Text Size   [Esc] Keep Current",
                L" [Enter/1-3] Select  [+/-] Font  [Esc] Cancel"
            };
            for (const auto& item : drvItems) {
                drvCfg.items.push_back({ item, L"", L"", L"", Color::CYAN });
            }
            const int chosenDrvIdx = runMenuPicker(drvCfg);

            if (chosenDrvIdx == 0) {
                opts.driverMode = DriverSourceMode::NONE;
                opts.driverFolderPath.clear();
            } else if (chosenDrvIdx == 1) {
                drawScreenFrame(envBadge, bcdTarget,
                                L"Driver Folder or .inf File Path ([Esc] cancels):",
                                L" Paste folder/file path with Ctrl+V or Right-Click   |   [Esc] Cancel");
                moveCursor(5, 4);
                bool cDrv = false;
                std::wstring drvPath = core::normalizeDriveRootInput(
                    core::stripQuotesAndTrim(inputString(L"Driver path: ", 260, opts.driverFolderPath, &cDrv)));
                if (!cDrv && !drvPath.empty()) {
                    std::error_code ecDrv;
                    if (std::filesystem::exists(drvPath, ecDrv) && !ecDrv) {
                        opts.driverMode = DriverSourceMode::FOLDER_OR_INF;
                        opts.driverFolderPath = drvPath;
                    } else {
                        showModalMessage(L"Path Not Found", L"Driver folder or .inf file does not exist:\n" + drvPath, Color::YELLOW);
                    }
                }
            } else if (chosenDrvIdx == 2) {
                if (sysInfo.isWinPE) {
                    auto allWin = disk::scanForWindowsInstallations();
                    std::vector<disk::DiscoveredWindowsInstall> offlineSources;
                    for (const auto& inst : allWin) {
                        if (!inst.isWinPE) offlineSources.push_back(inst);
                    }
                    if (offlineSources.empty()) {
                        showModalMessage(L"No Offline Windows OS Found",
                                         L"No existing Windows installation was found on local drives.\n"
                                         L"Use [2] Folder or .inf File instead.",
                                         Color::YELLOW);
                    } else {
                        size_t pickIdx = 0;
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
                            if (picked < 0) continue;
                            pickIdx = static_cast<size_t>(picked);
                        }
                        const auto& src = offlineSources[pickIdx];
                        disk::EspMountGuard inspectGuard;
                        wchar_t chkDrv = (src.driveLetter != 0)
                            ? src.driveLetter
                            : inspectGuard.mountOrReuse(src.diskNumber, src.partitionNumber, 0, src.volumeDevicePath);
                        if (chkDrv == 0) {
                            showModalMessage(L"Mount Error",
                                             L"Could not assign a temporary drive letter to inspect that Windows partition.",
                                             Color::RED);
                            continue;
                        }
                        std::wstring srcArch = core::normalizeArchToken(
                            regoff::OfflineRegistryPatcher::instance().inspectSystem(chkDrv).osArchitecture);
                        inspectGuard.unmount();
                        if (!srcArch.empty() && !edArch.empty() && srcArch != edArch) {
                            showModalMessage(L"Architecture Mismatch",
                                             L"Selected offline Windows runs '" + srcArch + L"', whereas the chosen edition is '" + edArch +
                                             L"'.\nCross-architecture driver harvesting is blocked.",
                                             Color::RED);
                        } else {
                            opts.driverMode = DriverSourceMode::MASTER_PC_HARVEST;
                            opts.driverFolderPath.clear();
                            opts.offlineHarvestDisk = src.diskNumber;
                            opts.offlineHarvestPart = src.partitionNumber;
                            opts.offlineHarvestVolPath = src.volumeDevicePath;
                            opts.offlineHarvestDrive = src.driveLetter;
                            opts.offlineHarvestLabel = src.formatRichDisplay();
                        }
                    }
                } else if (!archCompatibleForHarvest) {
                    showModalMessage(L"Architecture Mismatch",
                                     L"This Master PC runs '" + hostArch + L"', whereas the selected edition is '" + edArch +
                                     L"'.\nMaster PC drivers cannot be injected across different CPU architectures.",
                                     Color::RED);
                } else {
                    opts.driverMode = DriverSourceMode::MASTER_PC_HARVEST;
                    opts.driverFolderPath.clear();
                    opts.offlineHarvestDisk = UINT32_MAX;
                    opts.offlineHarvestPart = 0;
                    opts.offlineHarvestVolPath.clear();
                    opts.offlineHarvestDrive = 0;
                    opts.offlineHarvestLabel.clear();
                }
            }
        } else if (editIdx == 5) {
            opts.usbExternalBootTweaks = !opts.usbExternalBootTweaks;
        } else if (editIdx == 6 && isStd) {
            if (opts.layoutStyle == disk::BareMetalLayoutStyle::GPT_UEFI) {
                if (diskExceedsMbrLimit) {
                    showModalMessage(L"MBR 2 TiB Limit Exceeded",
                                     L"Cannot switch to Legacy BIOS (MBR) on Disk " + std::to_wstring(targetDisk->diskNumber) +
                                     L" (" + targetDisk->getFormattedSize() + L").\n\n"
                                     L"MBR partition tables cannot address more than 2 TiB. Use UEFI (GPT) for this drive, or pick a drive <= 2 TB.",
                                     Color::RED);
                    continue;
                }
                opts.layoutStyle = disk::BareMetalLayoutStyle::MBR_BIOS;
                opts.syncUefiFirmware = false;
            } else {
                if (selEd.isWin7 && !confirmAction(L"Windows 7 typically fails to boot on pure UEFI GPT PCs without Legacy/CSM MBR.\nSwitch to GPT (UEFI) anyway?", L"Use GPT", L"Keep MBR")) {
                    continue;
                }
                if (core::toLower(core::trim(selEd.edition.architecture)) == L"x86" &&
                    core::getHostArchitecture() == L"amd64" &&
                    !confirmAction(L"32-bit (x86) Windows cannot boot on standard 64-bit UEFI firmware without 32-bit EFI/CSM MBR.\nSwitch to GPT (UEFI) anyway?", L"Use GPT", L"Keep MBR")) {
                    continue;
                }
                opts.layoutStyle = disk::BareMetalLayoutStyle::GPT_UEFI;
                opts.syncUefiFirmware = sysInfo.isWinPE && core::isUefiFirmware();
            }
        } else if (editIdx == 7 && isStd) {
            if (!opts.createRecoveryPartition && !disk::isReagentcAvailable()) {
                showModalMessage(L"ReAgentC Absent in WinPE",
                                 L"reagentc.exe is not present in this WinPE environment.\n\n"
                                 L"Keeping a separate Recovery partition skipped so Winre.wim stays usable inside Windows\\System32\\Recovery.",
                                 Color::YELLOW);
            } else if (targetDisk != nullptr && disk::computeBareMetalRecoveryMb(targetDisk->sizeBytes, true) == 0) {
                opts.createRecoveryPartition = false;
                showModalMessage(L"Recovery Partition Skipped",
                                 L"Disk " + std::to_wstring(targetDisk->diskNumber) + L" (" + targetDisk->getFormattedSize() +
                                 L") is under 18 GiB, so a separate WinRE Recovery partition is automatically skipped to preserve space for Windows.\n\n"
                                 L"WinRE remains available inside the Windows folder.",
                                 Color::YELLOW);
            } else {
                opts.createRecoveryPartition = !opts.createRecoveryPartition;
            }
        } else if (editIdx == 8 && isStd) {
            clearArea(3, h - 2);
            drawSubHeader(L"Configure Partition Label & Firmware Boot Sync:", w);
            drawStatusBar(L" Enter NTFS volume label   |   [Esc] Cancel", h - 1, w);
            moveCursor(5, 4);
            bool cLbl = false;
            std::wstring rawLbl = inputString(L"Windows Partition Label (default Windows): ", 32, opts.osPartitionLabel, &cLbl);
            if (cLbl) continue;
            if (!core::trim(rawLbl).empty()) {
                std::wstring safeL = disk::sanitizeVolumeLabel(rawLbl, L"Windows");
                if (core::isAnsiCodepageRepresentable(safeL)) {
                    opts.osPartitionLabel = safeL;
                } else {
                    showModalMessage(L"Invalid Characters", L"Volume label contains characters not representable in system codepage.", Color::YELLOW);
                }
            }
            if (opts.layoutStyle == disk::BareMetalLayoutStyle::GPT_UEFI) {
                if (!core::isUefiFirmware()) {
                    opts.syncUefiFirmware = false;
                    showModalMessage(L"Legacy BIOS Mode Detected",
                                     L"This PC is currently booted in Legacy BIOS / CSM mode (UEFI NVRAM runtime services are unavailable).\n\n"
                                     L"EFI boot files will be written to the target drive (/nofirmwaresync) without touching PC NVRAM.",
                                     Color::CYAN);
                } else {
                    MenuPickerConfig syncCfg;
                    syncCfg.envBadge = envBadge;
                    syncCfg.bcdTarget = bcdTarget;
                    syncCfg.subTitle = L"Update THIS PC's UEFI Firmware Boot Order? ([1-2] or Arrows):";
                    syncCfg.initialSelected = opts.syncUefiFirmware ? 1 : 0;
                    syncCfg.maxRowsWithoutPanelOffset = 7;
                    syncCfg.footerTiers = {
                        L" [\x2191\x2193] Move   [Enter/1-2] Select   [+/-] Text Size   [Esc] Keep Current",
                        L" [Enter/1-2] Select  [+/-] Font  [Esc] Keep"
                    };
                    syncCfg.items = {
                        { { L"Keep Master PC Untouched (Target Drive Boot Files Only)", L"Master PC Safe", Color::GREEN }, L"", L"", L"", Color::CYAN },
                        { { L"Register 'Windows Boot Manager' in THIS PC's UEFI NVRAM",   L"WinPE / Local",  Color::YELLOW }, L"", L"", L"", Color::CYAN }
                    };
                    const int syncPick = runMenuPicker(syncCfg);
                    if (syncPick >= 0) {
                        opts.syncUefiFirmware = (syncPick == 1);
                    }
                }
            }
        }
    }
}

void applyPostInstallTweaksAndDrivers(wchar_t targetDriveLetter,
                                      const SelectedIsoEdition& selEd,
                                      const DeploymentOptions& opts,
                                      std::vector<std::wstring>& postWarnings,
                                      const std::wstring& envBadge,
                                      const std::wstring& bcdTarget)
{
    auto& dism = dism::DismManager::instance();
    auto& reg = regoff::OfflineRegistryPatcher::instance();

    // 1. Optional Driver Injection
    std::wstring effectiveDriverSrc;
    if (opts.driverMode == DriverSourceMode::FOLDER_OR_INF) {
        effectiveDriverSrc = opts.driverFolderPath;
    } else if (opts.driverMode == DriverSourceMode::MASTER_PC_HARVEST) {
        effectiveDriverSrc = opts.harvestedTempDir;
    }

    if (!effectiveDriverSrc.empty()) {
        int w = getConsoleWidth();
        drawScreenFrame(envBadge, bcdTarget,
                        L"Installing Drivers into Offline Windows...",
                        L" Running DISM /Add-Driver... please wait.");
        moveCursor(5, 4);
        writePadded(L"Injecting drivers from: " + effectiveDriverSrc, (std::max)(3, w - 8), Color::YELLOW);
        auto drvProg = makeCleanDismProgress(7, L"DISM Add-Driver:",
                                             L"Installing drivers... please wait.",
                                             L"Drivers installed cleanly.");
        std::wstring drvErr;
        if (!dism.addDrivers(targetDriveLetter, effectiveDriverSrc, true, drvProg, &drvErr)) {
            postWarnings.push_back(L"- Some offline drivers returned errors" +
                                   (drvErr.empty() ? L"." : (L": " + drvErr)));
        }
    }

    // 2. USB & External Boot Drivers
    if (opts.usbExternalBootTweaks) {
        if (selEd.isWin7) {
            if (!reg.enableWindows7UsbVhdBoot(targetDriveLetter)) {
                postWarnings.push_back(L"- Could not apply Windows 7 USB boot settings.");
            }
        } else {
            if (!reg.enableSmartDualModeUsbBoot(targetDriveLetter)) {
                postWarnings.push_back(L"- Could not enable USB & NVMe external boot drivers.");
            }
            if (!reg.disableFastStartup(targetDriveLetter)) {
                postWarnings.push_back(L"- Could not turn off Fast Startup.");
            }
        }
    }

    // 3. Hardware Bypasses / BitLocker Opt-Out / Offline BypassNRO
    bool isWin7Or8Ed = (selEd.isWin7 || selEd.versionFamily == dism::WindowsVersionFamily::WINDOWS_8);
    if (!isWin7Or8Ed && opts.win11BypassesAndNoBitLocker) {
        const bool includeOobeBypass = (opts.oobeMode != OobeSetupMode::STOCK_WINDOWS_OOBE);
        if (!reg.injectWindows11HardwareBypasses(targetDriveLetter, nullptr, includeOobeBypass)) {
            postWarnings.push_back(L"- Could not apply Windows 11 hardware compatibility / BitLocker settings.");
        }
    } else if (!isWin7Or8Ed && opts.oobeMode != OobeSetupMode::STOCK_WINDOWS_OOBE) {
        if (!reg.allowOfflineLocalAccountOobe(targetDriveLetter)) {
            postWarnings.push_back(L"- Could not apply offline local account OOBE setting.");
        }
    }

    // 4. Custom PC Name in offline SYSTEM hive
    if (!opts.computerName.empty()) {
        if (!reg.setComputerName(targetDriveLetter, opts.computerName)) {
            postWarnings.push_back(L"- Could not set offline PC Name (" + opts.computerName + L").");
        }
    }

    // 5. Unattend.xml according to chosen OOBE mode
    if (opts.oobeMode != OobeSetupMode::STOCK_WINDOWS_OOBE) {
        bool is24H2Plus = (selEd.isWin11OrNewer &&
                           (selEd.edition.buildNumber >= 26100 || selEd.edition.majorVersion >= 11));
        unattend::UnattendOptions uopt;
        uopt.isWindows11 = selEd.isWin11OrNewer;
        uopt.omitNetworkLocation = !selEd.isWin7;
        uopt.architecture = core::normalizeArchToken(selEd.edition.architecture);
        if (uopt.architecture.empty()) {
            uopt.architecture = reg.inspectSystem(targetDriveLetter).osArchitecture;
        }
        uopt.computerName = opts.computerName;

        if (opts.oobeMode == OobeSetupMode::AUTO_LOCAL_ADMIN) {
            uopt.adminUsername = opts.adminUsername;
            uopt.adminPassword = opts.adminPassword;
            uopt.autoLogon = true;
            uopt.bypassNro = selEd.isWin11OrNewer || !isWin7Or8Ed;
        } else if (is24H2Plus) {
            // Win11 24H2/25H2/26H2+ (Build >= 26100): BypassNRO & local-account OOBE links are removed;
            // provision a minimal oobeSystem-only <LocalAccounts> entry while keeping OOBE screens interactive.
            uopt.minimalOobeLocalAccountOnly = true;
            uopt.adminUsername = opts.adminUsername.empty() ? L"Admin" : opts.adminUsername;
            uopt.adminPassword = opts.adminPassword;
            uopt.autoLogon = false;
            uopt.hideEula = false;
            uopt.hidePrivacyScreens = false;
            uopt.hideWirelessSetup = false;
            uopt.bypassNro = true;
        } else {
            // Standard OOBE + Local Account Allowed (+ optional PC Name)
            uopt.adminUsername.clear();
            uopt.autoLogon = false;
            uopt.hideEula = false;
            uopt.hidePrivacyScreens = false;
            uopt.hideWirelessSetup = false;
            uopt.bypassNro = !isWin7Or8Ed;
        }

        if (!unattend::UnattendGenerator::injectIntoVhd(targetDriveLetter, uopt)) {
            postWarnings.push_back(L"- Could not save automated first-time setup settings.");
        }
    }
}

void runVhdxInstallFlow(const core::SystemInfo& sysInfo,
                        const std::wstring& envBadge,
                        const std::wstring& bcdTarget,
                        SelectedIsoEdition& selEd)
{
    auto& dism = dism::DismManager::instance();
    auto& vhdx = vhdx::VhdxManager::instance();

    int w = getConsoleWidth();
    int h = getConsoleHeight();
    bool isWin7 = selEd.isWin7;
    const auto& chosenEdition = selEd.edition;

    // Suggest default filename based on edition name and OS container constraints
    std::wstring defaultDiskName = isWin7 ? L"win7_os.vhd" : L"win_os.vhdx";
    std::wstring cleanStem;
    for (wchar_t ch : chosenEdition.name) {
        if (iswalnum(ch)) {
            cleanStem += static_cast<wchar_t>(towlower(ch));
        } else if (ch == L' ' || ch == L'-' || ch == L'_') {
            if (!cleanStem.empty() && cleanStem.back() != L'_') {
                cleanStem += L'_';
            }
        }
    }
    if (!cleanStem.empty()) {
        defaultDiskName = cleanStem + (isWin7 ? L".vhd" : L".vhdx");
    }

    if (isWin7) {
        showModalMessage(L"Windows 7 Format Notice",
                         L"Windows 7 does not support the newer .vhdx disk format and fails at startup if placed in one.\n\n"
                         L"A compatible .vhd disk (MBR layout) will be created automatically.\n"
                         L"Tip: When booting Windows 7 on a modern PC, enable Legacy/CSM support and turn off Secure Boot in BIOS.",
                         Color::YELLOW);
    }

    if (sysInfo.isWinPE) {
        std::vector<disk::PhysicalDiskInfo> offlineHostDisks;
        for (const auto& dk : disk::enumerateDisks()) {
            if (dk.isOffline && !dk.isWinPeBootMedia && dk.busType != disk::BusType::VIRTUAL) {
                offlineHostDisks.push_back(dk);
            }
        }
        if (!offlineHostDisks.empty()) {
            std::wstring diskSummary;
            size_t shown = (std::min<size_t>)(offlineHostDisks.size(), 4);
            for (size_t i = 0; i < shown; ++i) {
                diskSummary += L"- Disk " + std::to_wstring(offlineHostDisks[i].diskNumber) +
                               L" (" + offlineHostDisks[i].model + L", " +
                               core::formatBytes(offlineHostDisks[i].sizeBytes) + L")\n";
            }
            if (offlineHostDisks.size() > shown) {
                diskSummary += L"- ... and " + std::to_wstring(offlineHostDisks.size() - shown) + L" more\n";
            }
            if (confirmAction(L"Detected " + std::to_wstring(offlineHostDisks.size()) +
                              L" Offline disk(s) (WinPE SAN Policy = OfflineAll):\n" + diskSummary +
                              L"\nBring Offline disk(s) online now so their NTFS drives and \\vhd folders appear?",
                              L"Bring Online", L"Skip")) {
                for (const auto& dk : offlineHostDisks) {
                    std::wstring onErr;
                    disk::onlinePhysicalDisk(dk.diskNumber, &onErr);
                }
            }
        }
    }

    std::wstring defaultFolder = core::findDefaultVhdFolder();

    w = getConsoleWidth();
    h = getConsoleHeight();
    std::wstring subTitle = L"Configure Target " + std::wstring(isWin7 ? L"VHD (Windows 7 MBR)" : L"VHDX (GPT)") + L" ([Esc] to cancel):";
    drawScreenFrame(envBadge, bcdTarget, subTitle,
                    L" Enter target folder, filename, and virtual size   |   [Esc] Cancel", false);

    bool cancelled = false;
    moveCursor(5, 4);
    std::wstring folder = inputString(L"Target Folder (e.g. C:\\vhd, D:\\vhd): ", 260, defaultFolder, &cancelled);
    if (cancelled) return;
    auto normalizeVolGuidRoot = [](std::wstring& p) {
        if (core::startsWithIgnoreCase(p, L"\\\\?\\Volume{")) {
            auto braceEnd = p.find(L'}');
            if (braceEnd != std::wstring::npos && p.size() == braceEnd + 1) {
                p += L'\\';
            }
        }
    };
    folder = stripFolderTrailingSlashes(core::normalizeDriveRootInput(core::stripQuotesAndTrim(folder)));
    if (folder.empty()) return;
    normalizeVolGuidRoot(folder);

    std::filesystem::path folderPath(folder);
    std::wstring pExt = folderPath.extension().wstring();
    if (core::equalsIgnoreCase(pExt, L".vhdx") || core::equalsIgnoreCase(pExt, L".vhd")) {
        defaultDiskName = folderPath.filename().wstring();
        folder = stripFolderTrailingSlashes(core::normalizeDriveRootInput(folderPath.parent_path().wstring()));
        normalizeVolGuidRoot(folder);
        if (folder.empty()) folder = defaultFolder;
    }
    if (core::startsWithIgnoreCase(folder, L"\\\\?\\Volume{") && folder.find(L'}') == std::wstring::npos) {
        showModalMessage(L"Invalid Folder", L"Malformed volume GUID path. Expected \\\\?\\Volume{GUID}\\\\", Color::YELLOW);
        return;
    }
    if (isNetworkOrUncPath(folder)) {
        showModalMessage(L"Unsupported Network Path", L"Native virtual disks require a local NTFS drive (network/UNC paths are unsupported).", Color::YELLOW);
        return;
    }
    {
        std::filesystem::path dirChk(folder);
        if (!dirChk.has_root_name() || !dirChk.has_root_directory()) {
            std::error_code ecAbs;
            auto absDir = std::filesystem::absolute(dirChk, ecAbs);
            if (ecAbs || !absDir.is_absolute()) {
                showModalMessage(L"Invalid Folder", L"Enter a valid drive-rooted folder (e.g. C:\\vhd).", Color::YELLOW);
                return;
            }
            folder = absDir.lexically_normal().wstring();
        }
    }
    if (sysInfo.isWinPE && core::isWinPeRamdiskPath(folder)) {
        showModalMessage(L"WinPE RAMDisk Blocked",
                         L"Cannot install a virtual disk onto the volatile WinPE RAMDisk (" + folder + L").\n\n"
                         L"Choose a physical fixed or USB NTFS drive (e.g. C:\\vhd or D:\\vhd) instead.",
                         Color::RED);
        return;
    }
    {
        std::wstring hostErr;
        if (!vhdx::VhdxManager::validateHostVolumeForPath(folder + L"\\probe.vhdx", 16ULL * 1024 * 1024, &hostErr)) {
            showModalMessage(L"Unsupported Host Drive", hostErr, Color::RED);
            return;
        }
    }

    int afterFolderRow = getCursorRow(5);
    int nameRow = std::clamp<int>((std::max)(7, afterFolderRow + 2), 4, (std::max)(4, h - 2));
    clearArea(nameRow, h - 2);
    moveCursor(nameRow, 4);
    std::wstring diskPrompt = isWin7 ? L"Target VHD Filename (.vhd required): " : L"Target VHDX Filename: ";
    std::wstring diskName = inputString(diskPrompt, 260, defaultDiskName, &cancelled);
    diskName = core::stripQuotesAndTrim(diskName);
    if (cancelled || diskName.empty()) return;
    if (diskName.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos) {
        showModalMessage(L"Invalid Filename", L"Filename contains invalid characters (\\ / : * ? \" < > |).", Color::YELLOW);
        return;
    }

    if (isWin7) {
        if (core::hasExtensionIgnoreCase(diskName, L".vhdx")) {
            diskName = diskName.substr(0, diskName.size() - 5) + L".vhd";
        } else if (!core::hasExtensionIgnoreCase(diskName, L".vhd")) {
            diskName += L".vhd";
        }
    } else {
        if (!core::hasExtensionIgnoreCase(diskName, L".vhdx") &&
            !core::hasExtensionIgnoreCase(diskName, L".vhd")) {
            diskName += L".vhdx";
        }
    }
    if (std::filesystem::path(diskName).stem().empty()) {
        showModalMessage(L"Invalid Filename", L"Filename must have a non-empty name before .vhd/.vhdx.", Color::YELLOW);
        return;
    }

    {
        std::error_code ecFolderType;
        for (std::filesystem::path probeAnc(folder); !probeAnc.empty(); ) {
            if (std::filesystem::exists(probeAnc, ecFolderType) && !ecFolderType) {
                if (!std::filesystem::is_directory(probeAnc, ecFolderType)) {
                    showModalMessage(L"Invalid Folder", L"Target folder path hits an existing file instead of a directory:\n" + probeAnc.wstring(), Color::YELLOW);
                    return;
                }
                break;
            }
            auto parent = probeAnc.parent_path();
            if (parent == probeAnc) break;
            probeAnc = parent;
        }
    }

    std::wstring outVhdPath = (std::filesystem::path(folder) / diskName).lexically_normal().wstring();
    std::error_code ecExist;
    if (std::filesystem::exists(outVhdPath, ecExist)) {
        showModalMessage(L"File Already Exists", L"A virtual disk already exists at:\n" + outVhdPath, Color::YELLOW);
        return;
    }

    ULARGE_INTEGER freeBytes{}, totalBytes{}, totalFreeBytes{};
    std::wstring spaceCheckPath = findDeepestExistingDir(folder, outVhdPath);
    bool hasSpaceInfo = (GetDiskFreeSpaceExW(spaceCheckPath.c_str(), &freeBytes, &totalBytes, &totalFreeBytes) != FALSE);
    if (hasSpaceInfo) {
        uint64_t neededMin = 14ULL * 1024 * 1024 * 1024;
        if (freeBytes.QuadPart < neededMin) {
            std::wstring warnMsg = L"Low disk space on " + folder + L" (" +
                                   core::formatBytes(freeBytes.QuadPart) + L" free).\n" +
                                   L"Applying Windows typically requires at least 15 GB.\nProceed anyway?";
            if (!confirmAction(warnMsg)) return;
        }
    }

    bool isLegacyVhd = core::hasExtensionIgnoreCase(outVhdPath, L".vhd");
    uint64_t maxGb = isLegacyVhd ? 2040ULL : 65536ULL;

    int afterNameRow = getCursorRow(nameRow);
    int sizeRow = std::clamp<int>((std::max)(9, afterNameRow + 2), 4, (std::max)(4, h - 2));
    clearArea(sizeRow, h - 2);
    moveCursor(sizeRow, 4);
    std::wstring sizeInput = inputString(L"Virtual Max Size in GB (default: 64): ", 12, L"64", &cancelled);
    if (cancelled || sizeInput.empty()) return;
    uint64_t vhdGb = 0;
    if (!core::parseBoundedUint64(sizeInput, 1, maxGb, vhdGb)) {
        showModalMessage(L"Invalid Size",
                         L"Enter a positive integer size from 1 to " + std::to_wstring(maxGb) + L" GB" +
                         (isLegacyVhd ? L" (legacy .vhd limit)." : L" (.vhdx 64 TB limit)."),
                         Color::YELLOW);
        return;
    }
    uint64_t minRecGb = isWin7 ? 10ULL : 16ULL;
    if (chosenEdition.sizeBytes > 0) {
        uint64_t edNeededGb = (chosenEdition.sizeBytes + (2ULL * 1024 * 1024 * 1024) + (1024ULL * 1024 * 1024 - 1)) /
                              (1024ULL * 1024 * 1024);
        if (edNeededGb > minRecGb) minRecGb = edNeededGb;
    }
    if (vhdGb < minRecGb) {
        if (!confirmAction(L"Target virtual size (" + std::to_wstring(vhdGb) + L" GB) is smaller than the recommended " +
                           std::to_wstring(minRecGb) + L" GB for " + chosenEdition.name +
                           L".\nApplying the Windows image may run out of space.\nContinue anyway?")) {
            return;
        }
    }

    DiskTypeChoice typeChoice = promptDiskTypeChoice(vhdGb);
    if (typeChoice == DiskTypeChoice::CANCEL) return;
    bool isDynamic = (typeChoice == DiskTypeChoice::DYNAMIC);

    if (!isDynamic) {
        uint64_t vhdReqBytes = vhdGb * 1024ULL * 1024ULL * 1024ULL;
        if (hasSpaceInfo && static_cast<uint64_t>(freeBytes.QuadPart) < vhdReqBytes) {
            showModalMessage(L"Insufficient Space for Fixed Size",
                             L"Target Fixed virtual size (" + std::to_wstring(vhdGb) + L" GB) exceeds free space on " + spaceCheckPath +
                             L" (" + core::formatBytes(freeBytes.QuadPart) + L").\n\n"
                             L"Choose a smaller size or select Dynamic Size instead.",
                             Color::RED);
            return;
        }
        if (!confirmAction(L"WARNING: Creating a Fixed " + std::to_wstring(vhdGb) + L" GB disk reserves all " +
                           std::to_wstring(vhdGb) + L" GB immediately on your drive.\n"
                           L"Initial setup takes longer and uses the full space now,\n"
                           L"but guarantees Windows will not run out of host space later.\n\nContinue with Fixed Size?")) {
            return;
        }
    }

    DeploymentOptions opts;
    HarvestTempCleaner harvestCleaner{ opts };
    if (!configureDeploymentFeatures(sysInfo, envBadge, bcdTarget,
                                     IsoInstallMode::VHDX_VIRTUAL, selEd, nullptr, opts)) {
        return;
    }

    std::wstring drvSummary = L"None";
    if (opts.driverMode == DriverSourceMode::FOLDER_OR_INF) drvSummary = opts.driverFolderPath;
    else if (opts.driverMode == DriverSourceMode::MASTER_PC_HARVEST) drvSummary = L"Master PC Drivers";

    if (!confirmAction(L"Ready to create virtual disk and install Windows?\n\n"
                       L"Target  : " + outVhdPath + L" (" + std::to_wstring(vhdGb) + L" GB " +
                       (isDynamic ? L"Dynamic" : L"Fixed") + L")\n"
                       L"Setup   : " + std::wstring(opts.oobeMode == OobeSetupMode::AUTO_LOCAL_ADMIN ? L"Auto Local Admin"
                                                    : (opts.oobeMode == OobeSetupMode::STANDARD_OOBE_LOCAL_OK ? L"Standard OOBE + Local" : L"Stock Setup")) +
                       L" | Drivers: " + drvSummary,
                       L"Start Installation", L"Cancel")) {
        return;
    }

    w = getConsoleWidth();
    h = getConsoleHeight();
    drawScreenFrame(envBadge, bcdTarget,
                    L"Installing Windows to " + outVhdPath,
                    L" Creating virtual disk and copying Windows files...");
    int infoRow = 5;
    auto putIsoInfo = [&](int maxL, const std::wstring& txt, Color clr, int extraGap = 0) {
        int remRows = (h - 1) - infoRow;
        if (remRows <= 0) return;
        infoRow += drawWrappedText(infoRow, 4, (std::max)(3, w - 8), (std::min)(maxL, remRows), txt, clr) + extraGap;
    };
    putIsoInfo(2, L"Edition : " + chosenEdition.name + L" (" + chosenEdition.getVersionFamilyName() + L")", Color::CYAN);
    putIsoInfo(2, L"Target  : " + outVhdPath + L" (" + std::to_wstring(vhdGb) + L" GB " +
                  (isDynamic ? L"Dynamic)" : L"Fixed)"), Color::WHITE);
    putIsoInfo(2, L"Creating and formatting target disk (" + std::wstring(isWin7 ? L"MBR NTFS" : L"GPT NTFS") + L")...", Color::YELLOW);

    bool isGpt = !isWin7;
    uint64_t vhdBytes = vhdGb * 1024ULL * 1024ULL * 1024ULL;
    std::wstring createErr;
    bool createOk = isDynamic ? vhdx.createDynamicVhdx(outVhdPath, vhdBytes, true, isGpt, &createErr)
                              : vhdx.createFixedVhdx(outVhdPath, vhdBytes, true, isGpt, &createErr);

    if (!createOk) {
        showModalMessage(L"Error",
                         createErr.empty() ? L"Failed to create target virtual disk." : createErr,
                         Color::RED);
        return;
    }
    vhdx.addSearchDir(folder);

    auto promptDeleteIncompleteVhdx = [&](const std::wstring& promptMsg) {
        if (confirmAction(promptMsg)) {
            bool hadChildren = false;
            std::wstring delErr;
            if (!vhdx.deleteVhdx(outVhdPath, hadChildren, &delErr)) {
                showModalMessage(L"Cleanup Failed",
                                 L"Failed deleting incomplete virtual disk:\n" + outVhdPath +
                                 (delErr.empty() ? L"" : (L"\n" + delErr)),
                                 Color::YELLOW);
            }
        }
    };

    core::VirtualDiskGuard vhdGuard;
    std::wstring attachErr;
    wchar_t vhdLetter = vhdx.attachVhdx(outVhdPath, false, vhdGuard, &attachErr);
    if (vhdLetter == 0) {
        if (vhdGuard.isAttached()) vhdGuard.detach();
        promptDeleteIncompleteVhdx(L"Failed to mount the newly created virtual disk" +
                                   (attachErr.empty() ? L"." : (L":\n" + attachErr)) +
                                   L"\nDelete the empty virtual disk to reclaim space?");
        return;
    }

    drawScreenFrame(envBadge, bcdTarget,
                    L"Applying Image: " + chosenEdition.name + L" (" + chosenEdition.getVersionFamilyName() + L")",
                    L" Applying Windows image via DISM... please wait.");

    auto applyProg = makeCleanDismProgress(7, L"DISM Apply-Image:",
                                           L"Installing Windows files to virtual disk... please wait.",
                                           L"Finalizing Windows image files...");
    std::wstring applyErr;
    bool applyOk = dism.applyImage(selEd.imageFile, chosenEdition.index, vhdLetter, applyProg, &applyErr);
    if (!applyOk) {
        vhdGuard.detach();
        promptDeleteIncompleteVhdx(L"DISM Apply-Image failed" +
                                   (applyErr.empty() ? L"." : (L":\n" + applyErr)) +
                                   L"\nDelete incomplete target virtual disk to reclaim space?");
        return;
    }

    std::vector<std::wstring> postWarnings;
    applyPostInstallTweaksAndDrivers(vhdLetter, selEd, opts, postWarnings, envBadge, bcdTarget);

    // Flush & detach before Step 5 Boot Menu updates
    disk::flushVolumeWriteCache(vhdLetter);
    vhdGuard.detach();

    // 5. Choose Target Boot Menu
    bool entryAdded = false;
    bool entryExplicitlySkipped = false;
    std::wstring addedTargetDesc;
    std::wstring entryLabel = chosenEdition.name + (isWin7 ? L" (VHD)" : L" (VHDX)");

    struct IsoBcdTargetOption {
        enum class Kind { ACTIVE_SYSTEM, EXTERNAL_ESP, CUSTOM_FILE, SKIP } kind = Kind::SKIP;
        int diskNumber = -1;
        int partitionNumber = -1;
        bool isMbrBootStore = false;
        std::wstring volumeDevicePath;
        MenuItem item;
        std::wstring note;
    };

    auto& bcd = bcd::BcdManager::instance();
    const auto prevStoreSnap = bcd.getStoreSelection();
    struct StoreSelectionRestorer {
        bcd::BcdManager& mgr;
        bcd::StoreSelectionSnapshot snap;
        ~StoreSelectionRestorer() { mgr.restoreStoreSelection(snap); }
    } storeRestorer{ bcd, prevStoreSnap };

    auto vhdDiskNums = disk::getPhysicalDiskNumbersForPath(outVhdPath);
    auto buildTargetOptions = [&](const std::vector<disk::EspVolumeInfo>& esps) {
        std::vector<IsoBcdTargetOption> tOpts;
        auto isVhdDisk = [&](uint32_t d) {
            return std::find(vhdDiskNums.begin(), vhdDiskNums.end(), d) != vhdDiskNums.end();
        };

        bool hasSameDriveExternalEsp = false;
        bool vhdOnActiveBootDisk = false;
        for (const auto& esp : esps) {
            if (!esp.isActiveLockedBcd && isVhdDisk(esp.diskNumber)) hasSameDriveExternalEsp = true;
            if (esp.isActiveLockedBcd && isVhdDisk(esp.diskNumber)) vhdOnActiveBootDisk = true;
        }

        auto pushEspOpt = [&](const disk::EspVolumeInfo& esp, bool sameDrive) {
            IsoBcdTargetOption opt;
            opt.kind = IsoBcdTargetOption::Kind::EXTERNAL_ESP;
            opt.diskNumber = static_cast<int>(esp.diskNumber);
            opt.partitionNumber = static_cast<int>(esp.partitionNumber);
            opt.isMbrBootStore = esp.isMbrBootStore;
            opt.volumeDevicePath = esp.volumeDevicePath;
            std::wstring label = std::wstring(esp.isMbrBootStore ? L"External MBR Boot (Disk " : L"External EFI Partition (Disk ") +
                                 std::to_wstring(esp.diskNumber);
            if (!esp.diskModel.empty()) label += L", " + esp.diskModel;
            label += L")";
            if (sameDrive) label += L" — Same Drive";
            std::wstring badge = sameDrive ? L"Recommended" : (esp.isMbrBootStore ? L"MBR BIOS" : L"External EFI");
            opt.item = { label, badge, sameDrive ? Color::GREEN : (esp.isMbrBootStore ? Color::CYAN : Color::YELLOW) };
            opt.note = sameDrive
                ? L"Your new virtual disk lives on Disk " + std::to_wstring(esp.diskNumber) +
                  L". Adding the startup entry here keeps this drive portable without modifying this PC's Boot Menu. Temporary boot letter hides automatically."
                : (esp.isMbrBootStore
                    ? L"Temporarily opens this external Legacy BIOS MBR partition's \\Boot\\BCD menu, saves a safety backup, adds the auto-locating entry, and hides the letter automatically."
                    : L"Temporarily opens this external drive's EFI Boot Menu, saves a safety backup, adds the auto-locating entry, and hides the EFI letter automatically.");
            tOpts.push_back(std::move(opt));
        };

        for (const auto& esp : esps) {
            if (!esp.isActiveLockedBcd && isVhdDisk(esp.diskNumber)) pushEspOpt(esp, true);
        }

        if (!sysInfo.isWinPE) {
            IsoBcdTargetOption opt;
            opt.kind = IsoBcdTargetOption::Kind::ACTIVE_SYSTEM;
            bool recActive = !hasSameDriveExternalEsp;
            std::wstring label = L"This PC's Active System Boot Menu";
            if (vhdOnActiveBootDisk) label += L" (Same Disk)";
            opt.item = { label, recActive ? L"Recommended" : L"This PC", recActive ? Color::GREEN : Color::CYAN };
            opt.note = hasSameDriveExternalEsp
                ? L"Modifies this PC's main Windows Boot Menu instead of the external drive's EFI partition. Choose this only to boot the external VHDX from this PC's menu."
                : L"Adds the startup entry to this PC's Windows Boot Menu (automatically backed up first before adding).";
            tOpts.push_back(std::move(opt));
        }

        for (const auto& esp : esps) {
            if (!esp.isActiveLockedBcd && !isVhdDisk(esp.diskNumber)) pushEspOpt(esp, false);
        }

        if (sysInfo.isWinPE) {
            IsoBcdTargetOption opt;
            opt.kind = IsoBcdTargetOption::Kind::ACTIVE_SYSTEM;
            opt.item = { L"WinPE Active BCD (RAMDisk / Boot Media - Not Target OS)", L"WinPE Only", Color::YELLOW };
            opt.note = L"In WinPE, Active System points to WinPE's temporary RAMDisk or boot-media BCD, NOT your PC's internal drive Boot Menu. Prefer an External EFI Partition above.";
            tOpts.push_back(std::move(opt));
        }

        {
            IsoBcdTargetOption opt;
            opt.kind = IsoBcdTargetOption::Kind::CUSTOM_FILE;
            opt.item = { L"Custom Boot Menu File (.bcd)...", L"File", Color::CYAN };
            opt.note = L"Opens a standalone .bcd file at a custom path and adds the startup entry there.";
            tOpts.push_back(std::move(opt));
        }

        {
            IsoBcdTargetOption opt;
            opt.kind = IsoBcdTargetOption::Kind::SKIP;
            opt.item = { L"Skip — Do Not Add Boot Menu Entry Now", L"Skip", Color::WHITE };
            opt.note = L"Leaves all Boot Menus untouched. Configure anytime later from [4] Boot Menu or [5] Drive Setup.";
            tOpts.push_back(std::move(opt));
        }
        return tOpts;
    };

    auto esps = disk::enumerateBootStorePartitions(true);
    auto targetOpts = buildTargetOptions(esps);
    int bcdSel = 0;
    bool choosingBcdTarget = true;

    while (choosingBcdTarget) {
        w = getConsoleWidth();
        h = getConsoleHeight();
        clearArea(0, h - 1);
        drawHeader(L"vhdbootmgr v1.0", envBadge, L"Target: Choose Boot Menu", w);
        drawSubHeader(L"Step 5: Choose Which Boot Menu Should Boot This Virtual Disk:", w);

        std::vector<MenuItem> menuItems;
        menuItems.reserve(targetOpts.size());
        for (const auto& o : targetOpts) menuItems.push_back(o.item);

        int maxMenuH = (h >= 20) ? (std::max)(2, h - 14) : (std::max)(2, h - 8);
        int rowsDrawn = drawMenu(menuItems, bcdSel, 5, 4, maxMenuH, true);

        if (h >= 20 && bcdSel >= 0 && bcdSel < static_cast<int>(targetOpts.size())) {
            int pRow = 5 + rowsDrawn + 1;
            drawActionInfoPanel(pRow, w, h - pRow - 1,
                                targetOpts[static_cast<size_t>(bcdSel)].item.label,
                                targetOpts[static_cast<size_t>(bcdSel)].note,
                                L"Virtual Disk: " + outVhdPath,
                                Color::CYAN);
        }

        drawFooterTiers(h - 1, w, {
            L" [\x2191\x2193] Move   [Enter/1-9] Select Boot Menu   [F5] Refresh Disks   [H] Help   [+/-] Text Size   [Esc] Skip",
            L" [Enter/1-9] Select   [F5] Refresh   [H] Help   [Esc] Skip"
        });

        auto ev = readKey();
        if (handleFontResizeKey(ev)) continue;

        bool pickOpt = false;
        if (ev.key == Key::UP || ev.key == Key::CHAR_K) {
            bcdSel = (bcdSel - 1 + static_cast<int>(targetOpts.size())) % static_cast<int>(targetOpts.size());
        } else if (ev.key == Key::DOWN || ev.key == Key::CHAR_J) {
            bcdSel = (bcdSel + 1) % static_cast<int>(targetOpts.size());
        } else if (ev.key == Key::HOME) {
            bcdSel = 0;
        } else if (ev.key == Key::END) {
            bcdSel = static_cast<int>(targetOpts.size()) - 1;
        } else if (ev.key == Key::PAGE_UP) {
            bcdSel = (std::max)(0, bcdSel - 5);
        } else if (ev.key == Key::PAGE_DOWN) {
            bcdSel = (std::min)(static_cast<int>(targetOpts.size()) - 1, bcdSel + 5);
        } else if (ev.key == Key::F5 || ev.key == Key::CHAR_R) {
            esps = disk::enumerateBootStorePartitions(true);
            targetOpts = buildTargetOptions(esps);
            if (bcdSel >= static_cast<int>(targetOpts.size())) bcdSel = 0;
        } else if (ev.key == Key::CHAR_H || ev.ch == L'?') {
            showHelpModal(L"Step 5 — Choosing Target Boot Menu", {
                {
                    L"External EFI Partition (Same Drive / Portable USB)",
                    L"Places the startup entry on THAT external drive's own EFI partition.",
                    L"This PC's Boot Menu stays untouched; temporary EFI letter hides automatically.",
                    Color::GREEN, Color::GREEN
                },
                {
                    L"This PC's Active System Boot Menu",
                    L"Adds the entry to this PC's startup menu after saving a backup.",
                    L"Saves a backup automatically first.",
                    Color::CYAN, Color::YELLOW
                },
                {
                    L"Custom Boot Menu File (.bcd) / Skip",
                    L"Open a standalone .bcd file or Skip to make zero Boot Menu changes.",
                    L"Skipping keeps all Boot Menus untouched.",
                    Color::WHITE, Color::GREEN
                }
            });
        } else if (ev.key == Key::ESCAPE || ev.key == Key::CHAR_Q) {
            entryExplicitlySkipped = true;
            choosingBcdTarget = false;
        } else if (ev.key == Key::ENTER) {
            pickOpt = true;
        } else if (ev.ch >= L'1' && ev.ch <= L'9') {
            int dIdx = ev.ch - L'1';
            if (dIdx < static_cast<int>(targetOpts.size())) {
                bcdSel = dIdx;
                pickOpt = true;
            }
        }

        if (!pickOpt) continue;

        const auto& chosenOpt = targetOpts[static_cast<size_t>(bcdSel)];
        if (chosenOpt.kind == IsoBcdTargetOption::Kind::SKIP) {
            entryExplicitlySkipped = true;
            choosingBcdTarget = false;
            continue;
        }

        bool storeOpened = false;
        if (chosenOpt.kind == IsoBcdTargetOption::Kind::ACTIVE_SYSTEM) {
            storeOpened = bcd.selectActiveSystemStore();
        } else if (chosenOpt.kind == IsoBcdTargetOption::Kind::EXTERNAL_ESP) {
            storeOpened = bcd.selectExternalBootStore(chosenOpt.volumeDevicePath,
                                                      chosenOpt.diskNumber,
                                                      chosenOpt.partitionNumber,
                                                      chosenOpt.isMbrBootStore);
        } else if (chosenOpt.kind == IsoBcdTargetOption::Kind::CUSTOM_FILE) {
            clearArea(3, h - 2);
            drawSubHeader(L"Open Custom Boot Store File ([Esc] to cancel):", w);
            drawStatusBar(L" Enter full path to a .bcd store file   |   [Esc] Cancel", h - 1, w);
            moveCursor(5, 4);
            bool cCancelled = false;
            std::wstring customPath = core::stripQuotesAndTrim(inputString(L"Custom BCD file path: ", 260, L"", &cCancelled));
            if (cCancelled || customPath.empty()) continue;
            storeOpened = bcd.selectCustomFileStore(customPath);
        }

        if (!storeOpened) {
            std::wstring errDetail = bcd.getLastStoreError();
            bool wasLocked = bcd.wasLastStoreActiveLocked();
            bool wasMissingBcd = bcd.wasLastStoreMissingBcd();
            if (chosenOpt.kind == IsoBcdTargetOption::Kind::EXTERNAL_ESP && wasMissingBcd) {
                std::wstring emptyPrompt = chosenOpt.isMbrBootStore
                    ? L"This MBR Boot partition does not have a Windows Boot Manager (\\Boot\\BCD) store yet.\n"
                      L"Writing Legacy BIOS boot files keeps all existing files intact.\n\n"
                      L"Initialize a clean empty Legacy BIOS Boot Manager (0 OS entries) now and open it?"
                    : L"This EFI System Partition does not have a Windows Boot Manager (BCD) store yet.\n"
                      L"Any existing third-party bootloaders (e.g. Linux/GRUB) stay untouched.\n\n"
                      L"Initialize a clean empty Windows Boot Manager (0 OS entries, /nofirmwaresync) now and open it?";
                if (confirmAction(emptyPrompt, L"Initialize & Open", L"Cancel")) {
                    std::wstring initErr;
                    if (bcd.initializeEmptyExternalBootStore(chosenOpt.volumeDevicePath,
                                                             chosenOpt.diskNumber,
                                                             chosenOpt.partitionNumber,
                                                             chosenOpt.isMbrBootStore,
                                                             &initErr,
                                                             selEd.imageFile)) {
                        storeOpened = true;
                    } else {
                        bcd.restoreStoreSelection(prevStoreSnap);
                        showModalMessage(L"Initialization Failed",
                                         initErr.empty() ? L"Could not initialize empty Windows Boot Manager. See vhdbootmgr.log." : initErr,
                                         Color::RED);
                        continue;
                    }
                } else {
                    bcd.restoreStoreSelection(prevStoreSnap);
                    continue;
                }
            }
            if (!storeOpened) {
                bcd.restoreStoreSelection(prevStoreSnap);
                if (wasLocked) {
                    showModalMessage(L"Live System EFI Selected",
                                     L"That EFI partition belongs to your running Windows Boot Menu.\nPlease choose [This PC's Active System Boot Menu] instead.",
                                     Color::CYAN);
                } else {
                    showModalMessage(L"Could Not Open Boot Menu",
                                     (errDetail.empty() ? L"Could not open that Boot Menu store." : errDetail) +
                                     (chosenOpt.kind == IsoBcdTargetOption::Kind::EXTERNAL_ESP
                                         ? L"\n\nTip: If this external drive lacks an EFI Boot Menu yet, choose Skip here and run [5] Drive Partition & UEFI Boot Setup."
                                         : L""),
                                     Color::YELLOW);
                }
                continue;
            }
        }

        const bool useLocateForEntry = !isWin7;
        std::wstring targetDesc = bcd.getStoreDescription();
        if (!confirmAction(L"Add \"" + entryLabel + L"\" to this Boot Menu?\n\n"
                           L"Target Boot Menu : " + targetDesc + L"\n"
                           L"Virtual Disk     : " + outVhdPath + L"\n"
                           L"Device Mode      : " + std::wstring(useLocateForEntry ? L"Auto-Find [locate]" : L"Fixed Drive Letter (required for Windows 7 .vhd)") + L"\n\n"
                           L"Saves a backup first, then adds the startup entry.",
                           L"Add Entry", L"Back")) {
            bcd.restoreStoreSelection(prevStoreSnap);
            continue;
        }

        std::wstring newGuid;
        bool declinedBackupBypass = false;
        if (!runBcdMutationWithBackupGate([&]() {
                return bcd.addVhdxBootEntry(entryLabel, outVhdPath, useLocateForEntry, 0, newGuid, isWin7);
            }, &declinedBackupBypass)) {
            postWarnings.push_back(declinedBackupBypass
                ? L"- Boot Menu entry skipped (backup failed and continuing without backup was declined)."
                : L"- Could not add the Boot Menu entry to: " + targetDesc);
        } else {
            entryAdded = true;
            addedTargetDesc = targetDesc;
        }
        bcd.restoreStoreSelection(prevStoreSnap);
        choosingBcdTarget = false;
    }

    if (!postWarnings.empty()) {
        std::wstring warnText = L"Windows was installed to " + outVhdPath + L", but some optional steps did not finish:\n\n";
        for (const auto& pw : postWarnings) warnText += pw + L"\n";
        warnText += L"\nYou can finish them anytime using [3] Customize Offline Windows or [4] Boot Menu & Startup Options.";
        showModalMessage(L"Completed with Warnings", warnText, Color::YELLOW);
    } else if (entryAdded) {
        showModalMessage(L"Installation Complete",
                         L"Windows was installed to:\n" + outVhdPath + L"\n\nStartup entry added to:\n" + addedTargetDesc,
                         Color::GREEN);
    } else {
        showModalMessage(L"Installation Complete",
                         L"Windows was installed to:\n" + outVhdPath +
                         (entryExplicitlySkipped ? L"\n\nBoot Menu entry was skipped (no Boot Menu changes made)." : L""),
                         Color::GREEN);
    }
}

void runStandardInstallFlow(const core::SystemInfo& sysInfo,
                            const std::wstring& envBadge,
                            const std::wstring& bcdTarget,
                            SelectedIsoEdition& selEd)
{
    auto& dism = dism::DismManager::instance();
    auto blockedDisks = collectBlockedSourceDisks(selEd.inputPath, selEd.imageFile);

    disk::PhysicalDiskInfo targetDisk;
    disk::BareMetalDiskValidation validation;
    if (!selectStandardTargetDisk(envBadge, bcdTarget, selEd, blockedDisks, targetDisk, validation)) {
        return;
    }

    disk::BareMetalTargetIdentity targetId;
    targetId.diskNumber = targetDisk.diskNumber;
    targetId.expectedSizeBytes = targetDisk.sizeBytes;
    targetId.expectedModel = targetDisk.model;
    targetId.expectedSerial = targetDisk.serialNumber;

    DeploymentOptions opts;
    HarvestTempCleaner harvestCleaner{ opts };
    if (!configureDeploymentFeatures(sysInfo, envBadge, bcdTarget,
                                     IsoInstallMode::STANDARD_DRIVE, selEd, &targetDisk, opts)) {
        return;
    }

    constexpr uint64_t kMaxMbrBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    if (opts.layoutStyle == disk::BareMetalLayoutStyle::MBR_BIOS && targetDisk.sizeBytes > kMaxMbrBytes) {
        showModalMessage(L"MBR 2 TiB Limit Exceeded",
                         L"Disk " + std::to_wstring(targetDisk.diskNumber) + L" (" + targetDisk.getFormattedSize() +
                         L") exceeds the 2 TiB MBR partition limit. Use UEFI (GPT) instead.",
                         Color::RED);
        return;
    }

    // Final Pre-Wipe Review & Exact "WIPE DISK N" Gate
    int w = getConsoleWidth();
    int h = getConsoleHeight();
    drawScreenFrame(envBadge, bcdTarget,
                    L"FINAL CONFIRMATION: ERASE DISK " + std::to_wstring(targetDisk.diskNumber) +
                        L" & INSTALL CLEAN WINDOWS",
                    L" Type exact 'WIPE DISK " + std::to_wstring(targetDisk.diskNumber) +
                        L"' or press [Esc] to cancel");

    int row = 5;
    int maxR = (std::max)(6, h - 4);
    auto putLine = [&](const std::wstring& txt, Color clr) {
        if (row < maxR) {
            row += drawWrappedText(row, 4, (std::max)(3, w - 8), (std::min)(3, maxR - row), txt, clr);
        }
    };

    putLine(L"Target Drive   : Disk " + std::to_wstring(targetDisk.diskNumber) + L" (" + targetDisk.model +
            L", " + targetDisk.getFormattedSize() + L", " + targetDisk.getBusTypeString() + L")", Color::RED);
    putLine(L"Windows Edition: " + selEd.edition.name + L" (" + selEd.edition.architecture + L")", Color::CYAN);

    uint32_t previewRecMb = disk::computeBareMetalRecoveryMb(targetDisk.sizeBytes, opts.createRecoveryPartition);
    uint64_t osMbCheck = disk::computeBareMetalOsPartitionMb(targetDisk.sizeBytes, opts.layoutStyle, previewRecMb);
    if (osMbCheck == 0) previewRecMb = 0;

    std::wstring layoutDesc = (opts.layoutStyle == disk::BareMetalLayoutStyle::GPT_UEFI)
        ? (L"UEFI GPT: 500 MB EFI Boot + 16 MB MSR + '" + opts.osPartitionLabel + L"' NTFS" +
           (previewRecMb > 0 ? (L" + " + std::to_wstring(previewRecMb) + L" MB WinRE Recovery") : L""))
        : (L"BIOS MBR: 500 MB System Reserved + '" + opts.osPartitionLabel + L"' NTFS" +
           (previewRecMb > 0 ? (L" + " + std::to_wstring(previewRecMb) + L" MB Recovery") : L""));
    putLine(L"New Partitions : " + layoutDesc, Color::GREEN);

    std::wstring drvTag = L"None";
    if (opts.driverMode == DriverSourceMode::FOLDER_OR_INF) drvTag = opts.driverFolderPath;
    else if (opts.driverMode == DriverSourceMode::MASTER_PC_HARVEST) drvTag = L"Master PC Drivers (Staged)";
    putLine(L"Boot & Setup   : " +
            std::wstring(opts.oobeMode == OobeSetupMode::AUTO_LOCAL_ADMIN ? L"Auto Local Admin"
                         : (opts.oobeMode == OobeSetupMode::STANDARD_OOBE_LOCAL_OK ? L"Standard OOBE + Local" : L"Stock")) +
            L" | Drivers: " + drvTag +
            (opts.layoutStyle == disk::BareMetalLayoutStyle::GPT_UEFI
                 ? (opts.syncUefiFirmware ? L" | PC NVRAM: UPDATE" : L" | Master NVRAM: UNTOUCHED")
                 : L""),
            Color::WHITE);

    if (!validation.existingWarnings.empty()) {
        std::wstring warnSum = L"WILL BE ERASED : ";
        for (size_t i = 0; i < validation.existingWarnings.size() && i < 3; ++i) {
            if (i > 0) warnSum += L"; ";
            warnSum += validation.existingWarnings[i];
        }
        if (validation.existingWarnings.size() > 3) warnSum += L"; ...";
        putLine(warnSum, Color::YELLOW);
    } else {
        putLine(L"Existing State : No partitions (blank drive).", Color::YELLOW);
    }

    row = std::clamp<int>(row + 1, 5, (std::max)(5, h - 3));
    clearArea(row, h - 2);
    moveCursor(row, 4);
    bool cWipe = false;
    std::wstring expectedPhrase = L"WIPE DISK " + std::to_wstring(targetDisk.diskNumber);
    std::wstring typedPhrase = inputString(L"To erase & install, type '" + expectedPhrase + L"': ", 128, L"", &cWipe);
    if (cWipe || typedPhrase != expectedPhrase) {
        showModalMessage(L"Cancelled", L"Confirmation did not match or was cancelled. Target drive was NOT touched.", Color::YELLOW);
        return;
    }

    const std::wstring bootMediaHint = !selEd.imageFile.empty() ? selEd.imageFile
        : (core::isAsciiDriveLetter(selEd.isoGuard.driveLetter())
               ? (std::wstring(1, selEd.isoGuard.driveLetter()) + L":\\")
               : selEd.inputPath);
    if (opts.layoutStyle == disk::BareMetalLayoutStyle::MBR_BIOS) {
        if (disk::resolveBootsectCommand(bootMediaHint, true).empty()) {
            showModalMessage(L"Missing bootsect.exe for Legacy BIOS",
                             L"Legacy BIOS (MBR) deployment requires bootsect.exe to write MBR/VBR boot sectors.\n"
                             L"Neither System32, WinPE sources, nor your Windows install media (boot\\bootsect.exe) provides it.\n\n"
                             L"Aborted safely BEFORE wiping Disk " + std::to_wstring(targetId.diskNumber) + L".",
                             Color::RED);
            return;
        }
    }

    // 1. Partition & format cleanly (with live identity lock & checkpoint 1 volume checks)
    w = getConsoleWidth();
    h = getConsoleHeight();
    drawScreenFrame(envBadge, bcdTarget,
                    L"Step 1/4: Creating Clean Windows Partitions on Disk " + std::to_wstring(targetId.diskNumber),
                    L" Partitioning and formatting drive... please wait.");
    moveCursor(5, 4);
    writePadded(L"Preparing partitions (" + layoutDesc + L")...", (std::max)(3, w - 8), Color::YELLOW);

    std::wstring bootDrive, osDrive, provErr;
    uint32_t recPartNum = 0, actualRecMb = 0;
    if (!disk::provisionBareMetalDisk(targetId, opts.layoutStyle, opts.createRecoveryPartition,
                                      opts.osPartitionLabel, blockedDisks,
                                      bootDrive, osDrive, recPartNum, actualRecMb, &provErr)) {
        showModalMessage(L"Partitioning Failed",
                         provErr.empty() ? L"Could not partition target drive. See vhdbootmgr.log." : provErr,
                         Color::RED);
        return;
    }

    wchar_t bootLetter = bootDrive.empty() ? 0 : bootDrive[0];
    wchar_t osLetter = osDrive.empty() ? 0 : osDrive[0];
    disk::EspMountGuard bootGuard;
    bootGuard.adopt(bootLetter, bootLetter != 0);

    // 2. Apply Windows Image via DISM
    drawScreenFrame(envBadge, bcdTarget,
                    L"Step 2/4: Applying Windows Image (" + selEd.edition.name + L") to " + osDrive,
                    L" Installing Windows files via DISM... please wait.");

    auto applyProg = makeCleanDismProgress(7, L"DISM Apply-Image:",
                                           L"Installing Windows files to Disk " + std::to_wstring(targetId.diskNumber) + L"... please wait.",
                                           L"Finalizing Windows image files...");
    std::wstring applyErr;
    if (!dism.applyImage(selEd.imageFile, selEd.edition.index, osLetter, applyProg, &applyErr)) {
        bootGuard.unmount();
        showModalMessage(L"DISM Installation Failed",
                         (applyErr.empty() ? L"Failed applying Windows image." : applyErr) +
                         L"\n\nTemporary boot drive letter (" + bootDrive + L") has been hidden cleanly.",
                         Color::RED);
        return;
    }

    std::vector<std::wstring> postWarnings;
    std::wstring winreNote;

    // 3. Stage WinRE + Drivers + Offline Tweaks + Unattend
    w = getConsoleWidth();
    drawScreenFrame(envBadge, bcdTarget,
                    L"Step 3/4: Configuring Recovery (WinRE), Drivers & Setup",
                    L" Configuring offline Windows recovery, setup & drivers...");
    moveCursor(5, 4);
    writePadded(L"Staging Windows Recovery Environment (WinRE)...", (std::max)(3, w - 8), Color::YELLOW);

    if (!disk::stageBareMetalWinRE(targetId.diskNumber, recPartNum, osLetter, &winreNote)) {
        if (!winreNote.empty()) postWarnings.push_back(L"- " + winreNote);
    }

    applyPostInstallTweaksAndDrivers(osLetter, selEd, opts, postWarnings, envBadge, bcdTarget);

    // 4. Install & Verify Native Bootloader + Hide Boot Partition + Flush OS Cache
    w = getConsoleWidth();
    drawScreenFrame(envBadge, bcdTarget,
                    L"Step 4/4: Installing Native Bootloader onto " + bootDrive,
                    L" Installing bootloader and verifying startup files...");
    moveCursor(5, 4);
    writePadded(L"Running bcdboot and verifying boot store...", (std::max)(3, w - 8), Color::YELLOW);

    std::wstring bootErr, bootNotice;
    bool bootOk = disk::installBareMetalBootloader(osLetter, bootLetter, opts.layoutStyle,
                                                   selEd.edition.name, opts.syncUefiFirmware,
                                                   &bootErr, bootMediaHint, &bootNotice);
    bootGuard.unmount();
    disk::flushVolumeWriteCache(osLetter);
    if (bootOk && !bootNotice.empty()) {
        postWarnings.push_back(L"- " + bootNotice);
    }

    if (!bootOk) {
        showModalMessage(L"Bootloader Setup Failed",
                         L"Windows files were applied to " + osDrive + L", but bootloader setup failed:\n" +
                         (bootErr.empty() ? L"See vhdbootmgr.log for details." : bootErr) +
                         L"\n\nYou can repair boot files anytime from [5] Drive Partition & UEFI Boot Setup.",
                         Color::RED);
        return;
    }

    std::wstring doneSummary =
        L"Target Drive   : Disk " + std::to_wstring(targetId.diskNumber) + L" (" + targetId.expectedModel + L")\n" +
        L"Edition        : " + selEd.edition.name + L"\n" +
        L"OS Partition   : " + osDrive + L" (Label: " + opts.osPartitionLabel + L")\n" +
        L"Boot Partition : " + bootDrive + L" hidden cleanly (" +
            std::wstring(opts.layoutStyle == disk::BareMetalLayoutStyle::GPT_UEFI ? L"UEFI FAT32 EFI" : L"Legacy BIOS MBR") + L")\n" +
        (winreNote.empty() ? L"" : (L"Recovery (WinRE): " + winreNote + L"\n")) +
        (opts.layoutStyle == disk::BareMetalLayoutStyle::GPT_UEFI
            ? ((opts.syncUefiFirmware && bootNotice.empty())
                   ? L"PC Boot Entry  : Added 'Windows Boot Manager' to this PC's UEFI Boot Order.\n"
                   : L"Master PC Safety: Master PC Boot Menu & NVRAM were NOT modified.\n")
            : L"") +
        L"\nNext Step: " +
        (sysInfo.isWinPE
            ? L"Restart your PC and remove your WinPE USB/ISO media to boot into Windows."
            : L"Use 'Safely Remove Hardware' / power down, move this drive to its target PC, and power on normally.");

    if (!postWarnings.empty()) {
        doneSummary += L"\n\nNon-Fatal Notices:\n";
        for (const auto& pw : postWarnings) doneSummary += pw + L"\n";
        showModalMessage(L"Standard Install Complete (With Notices)", doneSummary, Color::YELLOW);
    } else {
        showModalMessage(L"Standard Install Complete", doneSummary, Color::GREEN);
    }
}

} // namespace

void runIsoBuilderMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, const std::wstring& bcdTarget) {
    IsoInstallMode mode = IsoInstallMode::VHDX_VIRTUAL;
    if (!promptIsoInstallMode(sysInfo, envBadge, bcdTarget, mode)) {
        return;
    }

    SelectedIsoEdition selEd;
    if (!selectIsoSourceAndEdition(envBadge, bcdTarget, mode, selEd)) {
        return;
    }

    if (mode == IsoInstallMode::VHDX_VIRTUAL) {
        runVhdxInstallFlow(sysInfo, envBadge, bcdTarget, selEd);
    } else {
        runStandardInstallFlow(sysInfo, envBadge, bcdTarget, selEd);
    }
}

} // namespace ui
