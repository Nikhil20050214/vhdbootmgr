// ============================================================================
// screen_disk.cpp — Physical Disk Inspector & Blank-Disk UEFI Provisioner Screen
// Part of vhdbootmgr / ui / screens
// ============================================================================

#include "ui/menus.hpp"
#include "ui/console.hpp"
#include "disk/disk_mgr.hpp"
#include "bcd/bcd_mgr.hpp"
#include "vhdx/vhdx_mgr.hpp"
#include "core/guards.hpp"
#include "core/utils.hpp"

#include <vector>
#include <string>
#include <memory>
#include <filesystem>
#include <algorithm>

namespace ui {

namespace {

int findDiskIndexByNumber(const std::vector<disk::PhysicalDiskInfo>& disks, uint32_t diskNumber) {
    for (size_t i = 0; i < disks.size(); ++i) {
        if (disks[i].diskNumber == diskNumber) return static_cast<int>(i);
    }
    return -1;
}

std::wstring formatShortCompactBytes(uint64_t bytes) {
    constexpr uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    if (bytes >= kGiB) {
        uint64_t tenths = (bytes * 10ULL + kGiB / 2ULL) / kGiB;
        if (tenths % 10ULL == 0 || tenths >= 100ULL) {
            return std::to_wstring(tenths / 10ULL) + L"G";
        }
        return std::to_wstring(tenths / 10ULL) + L"." + std::to_wstring(tenths % 10ULL) + L"G";
    }
    uint64_t mib = (bytes + kMiB / 2ULL) / kMiB;
    return std::to_wstring((std::max)(1ULL, mib)) + L"M";
}

struct LayoutBarSegment {
    uint64_t offset = 0;
    uint64_t length = 0;
    std::wstring label;
    Color color = Color::WHITE;
};

void drawVisualDiskLayoutBar(int row,
                             int col,
                             int maxW,
                             const disk::PhysicalDiskInfo& d,
                             const std::wstring& prefixLabel = L"",
                             Color prefixColor = Color::CYAN) {
    if (maxW < 8) return;
    std::vector<LayoutBarSegment> segs;
    for (const auto& p : d.partitions) {
        if (p.partitionLength == 0) continue;
        std::wstring role;
        Color clr = Color::CYAN;
        if (p.isEsp) {
            role = L"EFI";
            clr = Color::GREEN;
        } else if (d.partStyle == disk::PartitionStyle::GPT && IsEqualGUID(p.partitionTypeGuid, disk::MSR_GUID)) {
            role = L"MSR";
            clr = Color::YELLOW;
        } else if (d.partStyle == disk::PartitionStyle::GPT && IsEqualGUID(p.partitionTypeGuid, disk::RECOVERY_GUID)) {
            role = L"Rec";
            clr = Color::MAGENTA;
        } else if (disk::isLinuxOrForeignPartition(p)) {
            role = p.fsLabel.empty() ? L"Linux" : p.fsLabel;
            if (role == L"ext2/3/4") role = L"ext4";
            clr = (p.fsSig == core::FilesystemSignature::BITLOCKER) ? Color::YELLOW : Color::RED;
        } else {
            role = p.fsLabel.empty() ? L"Data" : p.fsLabel;
            clr = Color::CYAN;
        }
        segs.push_back({
            p.startingOffset,
            p.partitionLength,
            L"[" + std::to_wstring(p.partitionNumber) + L":" + role + L" " + formatShortCompactBytes(p.partitionLength) + L"]",
            clr
        });
    }
    auto gaps = disk::calculateUnallocatedGaps(d.sizeBytes, d.partStyle, d.partitions, 16ULL * 1024 * 1024, d.mbrExtendedContainers);
    for (const auto& g : gaps) {
        segs.push_back({
            g.startingOffset,
            g.lengthBytes,
            L"[FREE " + formatShortCompactBytes(g.lengthBytes) + L"]",
            Color::WHITE
        });
    }
    std::sort(segs.begin(), segs.end(), [](const LayoutBarSegment& a, const LayoutBarSegment& b) {
        return a.offset < b.offset;
    });

    moveCursor(row, col);
    clearLine(row);
    moveCursor(row, col);

    int usedCells = 0;
    if (!prefixLabel.empty()) {
        int preCells = measureDisplayCells(prefixLabel);
        if (preCells < maxW - 4) {
            setColor(prefixColor);
            writeConsole(prefixLabel);
            resetColor();
            usedCells += preCells;
        }
    }

    if (segs.empty()) {
        writePadded(L"[Unallocated / No Partitions: " + d.getFormattedSize() + L"]", (std::max)(4, maxW - usedCells), Color::YELLOW);
        return;
    }

    for (size_t idx = 0; idx < segs.size(); ++idx) {
        std::wstring piece = (idx > 0 ? L" " : L"") + segs[idx].label;
        int cells = measureDisplayCells(piece);
        if (usedCells + cells > maxW) {
            if (usedCells + 4 <= maxW) {
                setColor(Color::YELLOW);
                writeConsole(L" ...");
                resetColor();
            }
            break;
        }
        setColor(segs[idx].color);
        writeConsole(piece);
        resetColor();
        usedCells += cells;
    }
}

std::wstring buildPartitionTypeDisplay(const disk::PhysicalDiskInfo& disk,
                                       const disk::PartitionInfo& part,
                                       int typeCol,
                                       Color& outColor) {
    bool wide = (typeCol >= 14);
    if (part.isEsp) {
        if (part.fsLabel.empty() || core::equalsIgnoreCase(part.fsLabel, L"FAT32")) {
            outColor = Color::GREEN;
            return wide ? L"[EFI Boot FAT32]" : L"[EFI]";
        }
        outColor = Color::YELLOW;
        return wide ? (L"[EFI " + part.fsLabel + L" !]") : L"[EFI!]";
    }
    if (disk.partStyle == disk::PartitionStyle::GPT && IsEqualGUID(part.partitionTypeGuid, disk::MSR_GUID)) {
        outColor = Color::YELLOW;
        return wide ? L"[Reserved MSR]" : L"[MSR]";
    }
    if (disk.partStyle == disk::PartitionStyle::GPT && IsEqualGUID(part.partitionTypeGuid, disk::RECOVERY_GUID)) {
        outColor = Color::MAGENTA;
        return wide ? L"[Recovery NTFS]" : L"[Rec]";
    }
    if (part.fsSig == core::FilesystemSignature::BITLOCKER) {
        outColor = Color::YELLOW;
        return L"[BitLocker]";
    }
    if (disk::isLinuxOrForeignPartition(part)) {
        outColor = Color::RED;
        std::wstring fs = part.fsLabel.empty() ? L"Linux" : part.fsLabel;
        if (!wide && fs == L"ext2/3/4") fs = L"ext4";
        if (!wide && fs == L"Linux Swap") fs = L"Swap";
        return L"[" + fs + L"]";
    }
    outColor = Color::CYAN;
    std::wstring fs = part.fsLabel.empty() ? L"RAW" : part.fsLabel;
    return L"[" + fs + L"]";
}

std::wstring formatDiskTargetBanner(const disk::PhysicalDiskInfo& d) {
    return L"Target: Disk " + std::to_wstring(d.diskNumber) + L" \x2014 " + d.model +
           L" (" + d.getFormattedSize() + L", " + d.getPartStyleString() + L") | Whole Disk";
}

std::wstring formatPartTargetBanner(const disk::PhysicalDiskInfo& d, const disk::PartitionInfo& p) {
    Color dummyClr = Color::WHITE;
    std::wstring roleFs = buildPartitionTypeDisplay(d, p, 18, dummyClr);
    if (!roleFs.empty() && roleFs.front() == L'[' && roleFs.back() == L']') {
        roleFs = roleFs.substr(1, roleFs.size() - 2);
    }
    std::wstring ltr = p.currentDriveLetter ? (std::wstring(1, p.currentDriveLetter) + L":") : L"No Letter";
    return L"Target: Disk " + std::to_wstring(d.diskNumber) + L" \x2014 " + d.model +
           L" | Part " + std::to_wstring(p.partitionNumber) + L": " + roleFs +
           L" (" + core::formatBytes(p.partitionLength) + L", " + ltr + L")";
}

std::wstring formatGapTargetBanner(const disk::PhysicalDiskInfo& d, const disk::DiskGapInfo& gap) {
    uint32_t leftPart = 0;
    uint64_t bestEnd = 0;
    for (const auto& p : d.partitions) {
        if (p.partitionLength == 0) continue;
        uint64_t endOff = p.startingOffset + p.partitionLength;
        if (endOff <= gap.startingOffset && endOff >= bestEnd) {
            bestEnd = endOff;
            leftPart = p.partitionNumber;
        }
    }
    std::wstring locStr = (leftPart != 0)
        ? (L"after Part " + std::to_wstring(leftPart))
        : L"at Disk Start";
    return L"Target: Disk " + std::to_wstring(d.diskNumber) + L" \x2014 " + d.model +
           L" | Unallocated Gap (" + core::formatBytes(gap.lengthBytes) + L" " + locStr + L")";
}

std::wstring formatEspTargetBanner(const disk::EspVolumeInfo& esp) {
    std::wstring ltr = esp.currentDriveLetter ? (std::wstring(1, esp.currentDriveLetter) + L":") : L"Hidden";
    std::wstring kind = esp.isMbrBootStore ? L": MBR Boot (" : L": EFI System (";
    return L"Target: Disk " + std::to_wstring(esp.diskNumber) + L" \x2014 " + esp.diskModel +
           L" | Part " + std::to_wstring(esp.partitionNumber) + kind +
           core::formatBytes(esp.sizeBytes) + L", " + ltr + L")";
}

bool createMissingEspOnDiskInteractive(disk::PhysicalDiskInfo& d,
                                       const std::wstring& envBadge,
                                       const std::wstring& bcdDesc,
                                       uint32_t& outEspPartNum) {
    outEspPartNum = 0;
    if (d.isDynamicDisk) {
        showModalMessage(L"Dynamic Disk Not Supported",
                         L"Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model +
                         L") is a Windows Dynamic Disk (LDM).\n\n"
                         L"Creating an EFI System Partition on Dynamic Disks is blocked.",
                         Color::RED);
        return false;
    }
    if (d.isOffline) {
        if (!confirmAction(L"Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model +
                           L") is currently Offline (e.g. WinPE SAN Policy = OfflineAll).\n\n"
                           L"Bring Disk " + std::to_wstring(d.diskNumber) + L" online to inspect gaps and create an ESP?")) {
            return false;
        }
        std::wstring onErr;
        if (!disk::onlinePhysicalDisk(d.diskNumber, &onErr)) {
            showModalMessage(L"Online Disk Failed", onErr.empty() ? L"Could not bring disk online." : onErr, Color::RED);
            return false;
        }
        auto refreshed = disk::enumerateDisks();
        int idx = findDiskIndexByNumber(refreshed, d.diskNumber);
        if (idx < 0) {
            showModalMessage(L"Drive Not Found", L"Disk " + std::to_wstring(d.diskNumber) + L" disappeared after online.", Color::RED);
            return false;
        }
        d = refreshed[static_cast<size_t>(idx)];
    }
    if (d.partStyle != disk::PartitionStyle::GPT) {
        showModalMessage(L"GPT Required",
                         L"Disk " + std::to_wstring(d.diskNumber) + L" is not GPT.\n"
                         L"Creating a missing EFI System Partition requires a GPT partition table.",
                         Color::YELLOW);
        return false;
    }

    auto gaps = disk::calculateUnallocatedGaps(d.sizeBytes, d.partStyle, d.partitions, 260ULL * 1024 * 1024, d.mbrExtendedContainers);
    if (gaps.empty()) {
        // Find shrinkable NTFS partitions on this disk
        std::vector<std::pair<uint32_t, uint64_t>> candidates;
        std::wstring lastShrinkErr;
        for (const auto& p : d.partitions) {
            if (!p.isEsp && (p.fsSig == core::FilesystemSignature::NTFS || core::equalsIgnoreCase(p.fsLabel, L"NTFS"))) {
                uint64_t maxMb = 0;
                if (disk::queryNtfsShrinkMaxMb(d.diskNumber, p.partitionNumber, maxMb, &lastShrinkErr) && maxMb >= 260) {
                    candidates.push_back({ p.partitionNumber, maxMb });
                }
            }
        }
        if (candidates.empty()) {
            showModalMessage(L"Insufficient Free Space",
                             L"Disk " + std::to_wstring(d.diskNumber) +
                             L" has no >= 260 MB unallocated gap and no NTFS partition can shrink by >= 260 MB.\n" +
                             (lastShrinkErr.empty() ? L"" : (L"Reason: " + lastShrinkErr + L"\n")) +
                             L"Use [C] Custom Partition Manager to free at least 260 MB first.",
                             Color::YELLOW);
            return false;
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            return a.second > b.second;
        });
        uint32_t shrinkPart = candidates[0].first;
        uint64_t shrinkMb = (std::min)(500ULL, candidates[0].second);
        if (!confirmAction(formatDiskTargetBanner(d) + L"\n\nDisk " + std::to_wstring(d.diskNumber) +
                           L" has no EFI System Partition (ESP).\n\n"
                           L"Shrink NTFS Partition " + std::to_wstring(shrinkPart) + L" by " + std::to_wstring(shrinkMb) +
                           L" MB (non-destructively) and create a FAT32 EFI Boot partition?",
                           L"Shrink & Create ESP", L"Cancel")) {
            return false;
        }
        int w = getConsoleWidth();
        drawScreenFrame(envBadge, bcdDesc, L"Creating Missing EFI System Partition...",
                        L" Shrinking NTFS partition and creating FAT32 EFI partition...", false,
                        formatDiskTargetBanner(d));
        moveCursor(6, 4);
        writePadded(L"Shrinking Partition " + std::to_wstring(shrinkPart) + L" by " + std::to_wstring(shrinkMb) + L" MB...",
                    (std::max)(3, w - 8), Color::YELLOW);
        std::wstring shErr;
        if (!disk::shrinkNtfsPartition(d.diskNumber, shrinkPart, shrinkMb, &shErr)) {
            showModalMessage(L"Shrink Failed", shErr.empty() ? L"Could not shrink NTFS partition." : shErr, Color::RED);
            return false;
        }
        auto refreshed = disk::enumerateDisks();
        int idx = findDiskIndexByNumber(refreshed, d.diskNumber);
        if (idx < 0) return false;
        d = refreshed[static_cast<size_t>(idx)];
        gaps = disk::calculateUnallocatedGaps(d.sizeBytes, d.partStyle, d.partitions, 260ULL * 1024 * 1024, d.mbrExtendedContainers);
        if (gaps.empty()) {
            showModalMessage(L"Gap Not Found", L"Shrank volume, but no >= 260 MB gap appeared.", Color::RED);
            return false;
        }
    } else {
        uint64_t createMb = (std::min)(500ULL, gaps[0].lengthBytes / (1024ULL * 1024ULL));
        if (!confirmAction(formatGapTargetBanner(d, gaps[0]) + L"\n\nCreate missing " + std::to_wstring(createMb) +
                           L" MB FAT32 EFI System Partition in unallocated space on Disk " +
                           std::to_wstring(d.diskNumber) + L" (" + d.model + L")?",
                           L"Create ESP", L"Cancel")) {
            return false;
        }
    }

    const auto& chosenGap = gaps[0];
    uint64_t espMb = (std::min)(500ULL, chosenGap.lengthBytes / (1024ULL * 1024ULL));
    std::wstring crErr;
    if (!disk::createPartitionInGap(d.diskNumber, d.partStyle, disk::CustomPartRole::EFI_FAT32,
                                    chosenGap.startingOffset, chosenGap.lengthBytes, espMb,
                                    L"SYSTEM", nullptr, &crErr)) {
        showModalMessage(L"Create ESP Failed", crErr.empty() ? L"Could not create EFI partition." : crErr, Color::RED);
        return false;
    }

    auto refreshed = disk::enumerateDisks();
    int idx = findDiskIndexByNumber(refreshed, d.diskNumber);
    if (idx >= 0) {
        d = refreshed[static_cast<size_t>(idx)];
        for (const auto& p : d.partitions) {
            if (p.isEsp) {
                outEspPartNum = p.partitionNumber;
                break;
            }
        }
    }
    return outEspPartNum != 0;
}

bool selectOrCreateTargetBootStore(disk::PhysicalDiskInfo& selectedDisk,
                                   bool allowMbrBios,
                                   const std::wstring& envBadge,
                                   const std::wstring& bcdDesc,
                                   disk::EspVolumeInfo& outEsp) {
    auto allEsps = allowMbrBios ? disk::enumerateBootStorePartitions(true) : disk::enumerateEspPartitions();
    std::vector<disk::EspVolumeInfo> ordered;
    for (const auto& e : allEsps) {
        if (e.diskNumber == selectedDisk.diskNumber) ordered.push_back(e);
    }
    bool hasStoreOnSelected = !ordered.empty();
    if (allowMbrBios && selectedDisk.partStyle == disk::PartitionStyle::MBR && !hasStoreOnSelected) {
        // Offer primary non-foreign MBR partitions on the selected MBR disk even before \Boot\BCD / Active is set
        for (const auto& p : selectedDisk.partitions) {
            if (p.isLogical || disk::isLinuxOrForeignPartition(p)) continue;
            bool bootFs = (p.fsSig == core::FilesystemSignature::NTFS ||
                           p.fsSig == core::FilesystemSignature::FAT32 ||
                           core::equalsIgnoreCase(p.fsLabel, L"NTFS") ||
                           core::equalsIgnoreCase(p.fsLabel, L"FAT32") ||
                           core::equalsIgnoreCase(p.fsLabel, L"FAT"));
            if (!bootFs) continue;
            disk::EspVolumeInfo mbrCand;
            mbrCand.diskNumber = selectedDisk.diskNumber;
            mbrCand.partitionNumber = p.partitionNumber;
            mbrCand.sizeBytes = p.partitionLength;
            mbrCand.volumeDevicePath = p.volumeDevicePath;
            mbrCand.currentDriveLetter = p.currentDriveLetter;
            mbrCand.diskModel = selectedDisk.model;
            mbrCand.isSystemBootDisk = selectedDisk.isSystemOrBoot;
            mbrCand.isMbrBootStore = true;
            ordered.push_back(mbrCand);
        }
        hasStoreOnSelected = !ordered.empty();
    }
    for (const auto& e : allEsps) {
        if (e.diskNumber != selectedDisk.diskNumber) ordered.push_back(e);
    }

    if (hasStoreOnSelected && ordered.size() == 1) {
        outEsp = ordered[0];
        return true;
    }

    if (ordered.empty() && selectedDisk.partStyle != disk::PartitionStyle::GPT) {
        showModalMessage(allowMbrBios ? L"No Boot Partition Found" : L"No EFI Boot Partition Found",
                         allowMbrBios
                             ? (L"Disk " + std::to_wstring(selectedDisk.diskNumber) +
                                L" has no eligible primary NTFS/FAT32 MBR boot partition, and no EFI/MBR boot partition was found on any drive.\n\n"
                                L"Create a primary NTFS/FAT32 partition with [C] or use [P] to provision a blank drive first.")
                             : (L"Disk " + std::to_wstring(selectedDisk.diskNumber) +
                                L" is not GPT and no EFI System Partition (ESP) was found on any drive.\n\n"
                                L"Select a GPT disk or use [P] to provision a blank drive first."),
                         Color::YELLOW);
        return false;
    }

    std::vector<MenuItem> espMenu;
    for (const auto& e : ordered) {
        bool sameDisk = (e.diskNumber == selectedDisk.diskNumber);
        std::wstring kindTag = e.isMbrBootStore ? L" [MBR BIOS]" : L" [UEFI ESP]";
        espMenu.push_back({
            L"Disk " + std::to_wstring(e.diskNumber) + L", Part " + std::to_wstring(e.partitionNumber) +
                L" — " + core::formatBytes(e.sizeBytes) + L" (" + e.diskModel + L")" + kindTag,
            sameDisk ? (e.isMbrBootStore ? L"This Disk MBR" : L"This Disk") : (e.isMbrBootStore ? L"Other MBR" : L"Other Disk"),
            sameDisk ? Color::GREEN : Color::CYAN
        });
    }
    int createOptionIdx = -1;
    if (!hasStoreOnSelected && selectedDisk.partStyle == disk::PartitionStyle::GPT) {
        createOptionIdx = static_cast<int>(espMenu.size());
        espMenu.push_back({
            L"[Create Missing EFI Partition] on Disk " + std::to_wstring(selectedDisk.diskNumber) + L" (260–500 MB FAT32)",
            L"Create ESP",
            Color::YELLOW
        });
    }

    MenuPickerConfig espCfg;
    espCfg.envBadge = envBadge;
    espCfg.bcdTarget = bcdDesc;
    espCfg.targetContext = formatDiskTargetBanner(selectedDisk);
    espCfg.subTitle = hasStoreOnSelected
        ? L"Multiple Boot Store Partitions Found — Select Target:"
        : (L"No Boot Partition on Disk " + std::to_wstring(selectedDisk.diskNumber) + L" — Select Cross-Disk Store or Create ESP:");
    espCfg.maxRowsWithoutPanelOffset = 8;
    espCfg.footerTiers = {
        L" [\x2191\x2193] Move   [Enter/1-9] Select Target   [+/-] Text Size   [Esc] Cancel",
        L" [Enter/1-9] Select  [+/-] Font  [Esc] Cancel"
    };
    for (const auto& item : espMenu) {
        espCfg.items.push_back({ item, L"", L"", L"", Color::CYAN });
    }

    const int sel = runMenuPicker(espCfg);
    if (sel < 0) return false;
    if (sel == createOptionIdx) {
        uint32_t newPart = 0;
        if (!createMissingEspOnDiskInteractive(selectedDisk, envBadge, bcdDesc, newPart)) {
            return false;
        }
        for (const auto& e : disk::enumerateEspPartitions()) {
            if (e.diskNumber == selectedDisk.diskNumber && e.partitionNumber == newPart) {
                outEsp = e;
                return true;
            }
        }
        return false;
    }
    outEsp = ordered[static_cast<size_t>(sel)];
    return true;
}

bool selectOrCreateTargetEsp(disk::PhysicalDiskInfo& selectedDisk,
                             const std::wstring& envBadge,
                             const std::wstring& bcdDesc,
                             disk::EspVolumeInfo& outEsp) {
    return selectOrCreateTargetBootStore(selectedDisk, false, envBadge, bcdDesc, outEsp);
}

bool promptBitLockerUnlockInteractive(const std::wstring& envBadge, const std::wstring& bcdDesc) {
    if (!disk::isManageBdeAvailable()) {
        showModalMessage(L"BitLocker Tool Missing",
                         L"manage-bde.exe was not found in System32.\n"
                         L"This stripped WinPE image lacks BitLocker unlock support.",
                         Color::YELLOW);
        return false;
    }
    auto disks = disk::enumerateDisks();
    struct LockedPartItem {
        uint32_t diskNumber = 0;
        uint32_t partNumber = 0;
        wchar_t letter = 0;
        std::wstring volPath;
        std::wstring label;
    };
    std::vector<LockedPartItem> locked;
    for (const auto& d : disks) {
        for (const auto& p : d.partitions) {
            bool isBl = (p.fsSig == core::FilesystemSignature::BITLOCKER);
            if (!isBl && p.currentDriveLetter != 0) {
                std::wstring root = std::wstring(1, p.currentDriveLetter) + L":\\";
                if (core::isBitLockerProtected(root) && !core::isVolumeNTFS(root)) {
                    isBl = true;
                }
            }
            if (isBl) {
                std::wstring lbl = L"Disk " + std::to_wstring(d.diskNumber) + L", Part " +
                                   std::to_wstring(p.partitionNumber) + L" (" + core::formatBytes(p.partitionLength) + L")";
                if (p.currentDriveLetter != 0) {
                    lbl += L" [" + std::wstring(1, p.currentDriveLetter) + L":]";
                }
                locked.push_back({ d.diskNumber, p.partitionNumber, p.currentDriveLetter, p.volumeDevicePath, lbl });
            }
        }
    }
    if (locked.empty()) {
        showModalMessage(L"No Locked BitLocker Volumes",
                         L"No BitLocker-encrypted locked volumes (-FVE-FS-) were found.",
                         Color::CYAN);
        return false;
    }

    int chosen = 0;
    if (locked.size() > 1) {
        MenuPickerConfig blCfg;
        blCfg.envBadge = envBadge;
        blCfg.bcdTarget = bcdDesc;
        blCfg.subTitle = L"Select Locked BitLocker Partition to Unlock:";
        blCfg.maxRowsWithoutPanelOffset = 8;
        blCfg.footerTiers = { L" [\x2191\x2193] Move   [Enter/1-9] Select   [+/-] Text Size   [Esc] Cancel" };
        for (const auto& l : locked) {
            blCfg.items.push_back({ { l.label, L"BitLocker", Color::YELLOW }, L"", L"", L"", Color::CYAN });
        }
        chosen = runMenuPicker(blCfg);
        if (chosen < 0) return false;
    }

    const auto& target = locked[static_cast<size_t>(chosen)];
    int w = getConsoleWidth();
    int h = getConsoleHeight();
    drawScreenFrame(envBadge, bcdDesc,
                    L"Unlock BitLocker Volume: " + target.label,
                    L" Enter 48-digit BitLocker recovery password   |   [Esc] Cancel",
                    true,
                    L"Target: " + target.label + L" (BitLocker Encrypted)");
    int passRow = 6;
    if (h >= 11) {
        moveCursor(6, 4);
        writePadded(L"Format: 123456-123456-123456-123456-123456-123456-123456-123456 (48 digits)", (std::max)(3, w - 8), Color::CYAN);
        passRow = std::clamp<int>(getCursorRow(6) + 2, 6, (std::max)(6, h - 2));
    }
    clearArea(passRow, h - 2);
    moveCursor(passRow, 4);
    bool cancelled = false;
    std::wstring recKey = inputString(L"Recovery Password: ", 64, L"", &cancelled);
    if (cancelled || recKey.empty()) return false;
    if (!disk::isValidBitLockerRecoveryPassword(recKey)) {
        showModalMessage(L"Invalid Recovery Key", L"Please enter a valid 48-digit BitLocker recovery password.", Color::YELLOW);
        return false;
    }

    wchar_t unlockedLtr = 0;
    std::wstring unlockErr;
    if (disk::unlockBitLockerPartition(target.diskNumber, target.partNumber, target.letter,
                                       target.volPath, recKey, &unlockedLtr, &unlockErr)) {
        showModalMessage(L"Volume Unlocked",
                         L"BitLocker volume unlocked cleanly on " +
                         (unlockedLtr ? (std::wstring(1, unlockedLtr) + L":") : target.label) + L"!",
                         Color::GREEN);
        return true;
    }
    showModalMessage(L"Unlock Failed",
                     unlockErr.empty() ? L"Could not unlock BitLocker volume." : unlockErr,
                     Color::RED);
    return false;
}

std::vector<wchar_t> collectFreeDriveLetters() {
    std::vector<wchar_t> freeLetters;
    DWORD mask = GetLogicalDrives();
    for (int i = 3; i < 26; ++i) { // D: through Z:
        if ((mask & (1u << i)) != 0) continue;
        wchar_t ltr = static_cast<wchar_t>(L'A' + i);
        wchar_t colon[3] = { ltr, L':', L'\0' };
        if (core::queryDosDeviceDynamic(colon).empty()) {
            freeLetters.push_back(ltr);
        }
    }
    return freeLetters;
}

bool parseSizeMbOrMax(const std::wstring& raw,
                      uint64_t minMb,
                      uint64_t maxMb,
                      uint64_t& outMb,
                      bool& outIsMax)
{
    outMb = 0;
    outIsMax = false;
    std::wstring trimmed = core::trim(raw);
    if (trimmed.empty()) return false;
    if (_wcsicmp(trimmed.c_str(), L"MAX") == 0) {
        if (maxMb < minMb) return false;
        outMb = maxMb;
        outIsMax = true;
        return true;
    }
    if (!core::parseBoundedUint64(trimmed, minMb, maxMb, outMb)) {
        return false;
    }
    outIsMax = (outMb == maxMb);
    return true;
}

std::wstring formatPlanOpActionBadge(disk::PlannedOpType type) {
    switch (type) {
    case disk::PlannedOpType::CREATE_IN_GAP: return L"[NEW]";
    case disk::PlannedOpType::SHRINK_NTFS:   return L"[SHRINK]";
    case disk::PlannedOpType::EXTEND_NTFS:   return L"[EXTEND]";
    case disk::PlannedOpType::FORMAT_PART:   return L"[FORMAT]";
    case disk::PlannedOpType::DELETE_PART:   return L"[DELETE]";
    }
    return L"[OP]";
}

void runCustomPartitionManager(uint32_t diskNumber,
                               const std::wstring& envBadge,
                               const std::wstring& bcdDesc)
{
    disk::PartitionPlan activePlan;
    activePlan.diskNumber = diskNumber;

    bool inSub = true;
    int partSel = 0;
    int partScroll = 0;
    while (inSub) {
        auto disks = disk::enumerateDisks();
        int dIdx = findDiskIndexByNumber(disks, diskNumber);
        if (dIdx < 0) {
            showModalMessage(L"Disk Removed", L"Disk " + std::to_wstring(diskNumber) + L" is no longer present.", Color::YELLOW);
            return;
        }
        const auto& d = disks[static_cast<size_t>(dIdx)];
        if (d.isDynamicDisk) {
            showModalMessage(L"Dynamic Disk Not Supported",
                             L"Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model +
                             L") uses Windows Dynamic Disks (LDM).\n\n"
                             L"Per-partition edits in Custom Partition Manager are blocked to prevent multi-extent volume corruption.",
                             Color::RED);
            return;
        }
        if (d.isOffline) {
            if (confirmAction(L"Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model +
                              L") is currently Offline (e.g. WinPE SAN Policy = OfflineAll).\n\n"
                              L"Bring Disk " + std::to_wstring(d.diskNumber) + L" online so partitions and filesystems can be managed?")) {
                std::wstring onErr;
                if (!disk::onlinePhysicalDisk(d.diskNumber, &onErr)) {
                    showModalMessage(L"Online Disk Failed", onErr.empty() ? L"Could not bring disk online." : onErr, Color::RED);
                    return;
                }
                continue;
            }
            return;
        }
        if (activePlan.diskModel.empty() || activePlan.steps.empty()) {
            activePlan.diskNumber = d.diskNumber;
            activePlan.diskModel = d.model;
            activePlan.style = d.partStyle;
        } else if (activePlan.style != d.partStyle) {
            activePlan.steps.clear();
            activePlan.style = d.partStyle;
        }

        const disk::SimulatedDiskState simState = disk::simulatePartitionPlan(d, activePlan);
        const auto& viewDisk = simState.valid ? simState.projectedDisk : d;
        const auto& gaps = simState.valid
            ? simState.remainingGaps
            : disk::calculateUnallocatedGaps(d.sizeBytes, d.partStyle, d.partitions, 16ULL * 1024 * 1024, d.mbrExtendedContainers);

        if (viewDisk.partitions.empty()) partSel = 0;
        else if (partSel >= static_cast<int>(viewDisk.partitions.size())) partSel = static_cast<int>(viewDisk.partitions.size()) - 1;

        std::wstring targetBanner;
        if (!viewDisk.partitions.empty()) {
            targetBanner = formatPartTargetBanner(viewDisk, viewDisk.partitions[static_cast<size_t>(partSel)]);
        } else if (!gaps.empty()) {
            targetBanner = formatGapTargetBanner(viewDisk, gaps[0]);
        } else {
            targetBanner = formatDiskTargetBanner(viewDisk);
        }

        auto findBasePartitionForSimulated = [&](const disk::PartitionInfo& part) -> const disk::PartitionInfo* {
            for (const auto& bp : d.partitions) {
                if (part.partitionId != GUID{} && bp.partitionId != GUID{} &&
                    IsEqualGUID(part.partitionId, bp.partitionId)) {
                    return &bp;
                }
                if (part.startingOffset != 0 && bp.startingOffset == part.startingOffset) {
                    return &bp;
                }
            }
            return nullptr;
        };

        auto isPartitionPresentOnBaseDisk = [&](const disk::PartitionInfo& part) -> bool {
            return findBasePartitionForSimulated(part) != nullptr;
        };

        auto isPartitionStagedMutatedOrResized = [&](const disk::PartitionInfo& part) -> bool {
            for (const auto& step : activePlan.steps) {
                if (step.type == disk::PlannedOpType::DELETE_PART ||
                    step.type == disk::PlannedOpType::FORMAT_PART ||
                    step.type == disk::PlannedOpType::SHRINK_NTFS ||
                    step.type == disk::PlannedOpType::EXTEND_NTFS) {
                    if ((part.partitionId != GUID{} && step.targetPartitionId != GUID{} &&
                         IsEqualGUID(part.partitionId, step.targetPartitionId)) ||
                        (part.startingOffset != 0 && step.targetStartOffset == part.startingOffset)) {
                        return true;
                    }
                }
            }
            return false;
        };

        auto isPartitionCreatedInPlan = [&](const disk::PartitionInfo& part) -> bool {
            if (part.volumeDevicePath == L"[PLANNED]") return true;
            return !isPartitionPresentOnBaseDisk(part);
        };

        int w = getConsoleWidth();
        int h = getConsoleHeight();
        drawScreenFrame(envBadge, bcdDesc,
                        L"Custom Partition Manager (Plan-Then-Execute, Basic Disk Safe)",
                        L"", true, targetBanner);

        // Dual visual layout bars (Row 5 = CURRENT, Row 6 = PLANNED when queued)
        drawVisualDiskLayoutBar(5, 4, (std::max)(8, w - 8), d, L"CURRENT: ", Color::CYAN);
        int listRow = 6;
        if (!activePlan.steps.empty()) {
            if (simState.valid) {
                drawVisualDiskLayoutBar(6, 4, (std::max)(8, w - 8), viewDisk, L"PLANNED: ", Color::YELLOW);
            } else {
                moveCursor(6, 4);
                clearLine(6);
                moveCursor(6, 4);
                writePadded(L"PLANNED: [Invalid Plan - " + simState.errorMessage + L" | Use [Z] Undo or [D] Discard]",
                            (std::max)(8, w - 8), Color::RED);
            }
            listRow = 7;
        }

        const int planRows = activePlan.steps.empty() ? 0 : (std::min)(4, 1 + static_cast<int>(activePlan.steps.size()));
        const int infoPanelH = (h >= 21 && !viewDisk.partitions.empty()) ? 5 : 0;
        const int maxListRows = (std::max)(1, h - listRow - 3 - planRows - infoPanelH);
        if (partSel < partScroll) partScroll = partSel;
        if (partSel >= partScroll + maxListRows) partScroll = partSel - maxListRows + 1;
        if (partScroll < 0) partScroll = 0;

        int shownParts = 0;
        if (viewDisk.partitions.empty()) {
            moveCursor(listRow, 4);
            writePadded(L"(No partitions in layout — press [N] to stage a new partition in unallocated space)",
                        (std::max)(4, w - 8), Color::YELLOW);
            shownParts = 1;
        } else {
            int endIdx = (std::min)(static_cast<int>(viewDisk.partitions.size()), partScroll + maxListRows);
            shownParts = endIdx - partScroll;
            for (int i = partScroll; i < endIdx; ++i) {
                const auto& p = viewDisk.partitions[static_cast<size_t>(i)];
                moveCursor(listRow + (i - partScroll), 4);
                if (i == partSel) {
                    setColor(Color::CYAN);
                    writeConsole(L"> ");
                } else {
                    writeConsole(L"  ");
                }
                const int pRowBudget = (std::max)(4, w - 6);
                const int pContentBudget = (std::max)(1, pRowBudget - 2);
                const int typeColW = (pRowBudget >= 42) ? 18 : ((pRowBudget >= 24) ? 11 : 0);
                const int infoW = (std::max)(1, pContentBudget - typeColW);
                Color typeClr = Color::WHITE;
                std::wstring typeTag = buildPartitionTypeDisplay(viewDisk, p, (std::max)(8, typeColW - 1), typeClr);
                std::wstring ltr = p.currentDriveLetter ? (std::wstring(1, p.currentDriveLetter) + L":") : L"---";
                const bool stagedPart = isPartitionCreatedInPlan(p);
                std::wstring pNumText = stagedPart ? (L"Plan#" + std::to_wstring(p.partitionNumber))
                                                   : (L"Part " + std::to_wstring(p.partitionNumber));
                std::wstring line = pNumText + L"  " + core::formatBytes(p.partitionLength) + L"  " + ltr + L"  " +
                                    (p.volumeDevicePath.empty() ? L"" : p.volumeDevicePath);
                if (typeColW > 0) {
                    writePadded(typeTag + L" ", typeColW, typeClr);
                }
                writePadded(line, infoW, stagedPart ? Color::YELLOW : ((i == partSel) ? Color::BRIGHT_WHITE : Color::WHITE));
            }
        }

        int curRow = listRow + (std::max)(1, shownParts) + 1;
        if (curRow < h - 2 - planRows - infoPanelH) {
            moveCursor(curRow, 4);
            if (gaps.empty()) {
                writePadded(L"Unallocated Gaps >= 16 MB: None (use [S] Shrink NTFS Volume to free space)",
                            (std::max)(4, w - 8), Color::DEFAULT);
            } else {
                std::wstring gs = L"Unallocated Gaps: ";
                for (size_t gi = 0; gi < gaps.size(); ++gi) {
                    if (gi > 0) gs += L", ";
                    gs += L"#" + std::to_wstring(gi + 1) + L" (" + core::formatBytes(gaps[gi].lengthBytes) + L")";
                }
                writePadded(gs, (std::max)(4, w - 8), Color::GREEN);
            }
            ++curRow;
        }

        if (!activePlan.steps.empty() && curRow < h - 1 - infoPanelH) {
            moveCursor(curRow++, 4);
            writePadded(L"Pending Plan (" + std::to_wstring(activePlan.steps.size()) +
                        L" queued — not written to disk yet; [A] Apply, [Z] Undo, [D] Discard):",
                        (std::max)(4, w - 8), Color::YELLOW);
            int maxStepShow = (std::min)(static_cast<int>(activePlan.steps.size()), (std::max)(0, h - 1 - infoPanelH - curRow));
            size_t startStep = (activePlan.steps.size() > static_cast<size_t>(maxStepShow))
                ? (activePlan.steps.size() - static_cast<size_t>(maxStepShow)) : 0;
            for (size_t si = startStep; si < activePlan.steps.size() && curRow < h - 1 - infoPanelH; ++si) {
                const auto& st = activePlan.steps[si];
                Color stClr = (st.type == disk::PlannedOpType::DELETE_PART) ? Color::RED
                            : ((st.type == disk::PlannedOpType::FORMAT_PART) ? Color::YELLOW : Color::CYAN);
                moveCursor(curRow++, 6);
                writePadded(std::to_wstring(si + 1) + L". " + formatPlanOpActionBadge(st.type) + L" " + st.summaryText,
                            (std::max)(4, w - 10), stClr);
            }
        }

        if (infoPanelH > 0 && !viewDisk.partitions.empty()) {
            const auto& selP = viewDisk.partitions[static_cast<size_t>(partSel)];
            const bool isMsr = (viewDisk.partStyle == disk::PartitionStyle::GPT && IsEqualGUID(selP.partitionTypeGuid, disk::MSR_GUID));
            const bool isRec = (viewDisk.partStyle == disk::PartitionStyle::GPT && IsEqualGUID(selP.partitionTypeGuid, disk::RECOVERY_GUID));
            uint64_t trailMb = disk::calculateContiguousTrailingGapBytes(viewDisk, selP.partitionNumber) / (1024ULL * 1024ULL);
            std::wstring roleStr = selP.isEsp ? L"EFI System" : (isMsr ? L"Microsoft Reserved (MSR)" : (isRec ? L"WinRE Recovery" : L"Data / OS"));
            std::wstring fsStr = selP.fsLabel.empty() ? L"RAW" : selP.fsLabel;
            std::wstring ltrStr = selP.currentDriveLetter ? (std::wstring(1, selP.currentDriveLetter) + L":") : L"None (Hidden)";
            std::wstring detail1 = L"Role: " + roleStr + L"  |  FS: " + fsStr +
                                   L"  |  Letter: " + ltrStr +
                                   L"  |  Trailing Free: " + (trailMb >= 16 ? (std::to_wstring(trailMb) + L" MB (Extendable)") : L"<16 MB");

            std::wstring detail2;
            Color panelClr = Color::GREEN;
            if (isMsr) {
                detail2 = L"16 MB GPT Reserved metadata partition (no filesystem/letter; only [X] Delete applies).";
                panelClr = Color::YELLOW;
            } else if (isPartitionCreatedInPlan(selP)) {
                detail2 = L"Staged (uncommitted) partition in plan. Ready to extend/format/delete in plan or [A] Apply Plan.";
                panelClr = Color::YELLOW;
            } else {
                const auto* baseSel = findBasePartitionForSimulated(selP);
                auto val = disk::validatePartitionMutationSafety(d, baseSel ? *baseSel : selP);
                if (!val.allowed) {
                    detail2 = L"Protected: " + val.blockReason;
                    panelClr = Color::YELLOW;
                } else if (val.isForeignOrNonWindows) {
                    detail2 = L"Non-Windows / BitLocker partition (" + val.foreignSignatureLabel + L") — protected by dual-boot warnings.";
                    panelClr = Color::RED;
                } else if (selP.isEsp) {
                    detail2 = L"Unlocked EFI System Partition. Formatting as NTFS/Data converts its GPT Type ID to Basic Data.";
                    panelClr = Color::CYAN;
                } else {
                    detail2 = activePlan.steps.empty()
                        ? L"Stage actions: [N] New, [S] Shrink, [E] Extend, [F] Format, [X] Delete  |  Live: [L] Drive Letter."
                        : L"Plan active: [N]/[S]/[E]/[F]/[X] stage more  |  [A] Apply Plan  [Z] Undo  [D] Discard.";
                }
            }
            int panelRow = (std::max)(curRow, h - 1 - infoPanelH);
            drawActionInfoPanel(panelRow, w, (h - 1) - panelRow,
                                L"Selected: " + std::wstring(isPartitionCreatedInPlan(selP) ? L"Planned #" : L"Partition ") +
                                std::to_wstring(selP.partitionNumber) + L" (" + core::formatBytes(selP.partitionLength) + L")",
                                detail1, detail2, panelClr);
        }

        if (activePlan.steps.empty()) {
            drawFooterTiers(h - 1, w, {
                L" Stage: [N] New  [S] Shrink  [E] Extend  [F] Format  [X] Delete  |  Live: [L] Letter  |  [H] Help  [F5] Refresh  [Esc] Back",
                L" [N] New [S] Shrink [E] Extend [L] Ltr [F] Fmt [X] Del | [H]elp [Esc]"
            });
        } else {
            drawFooterTiers(h - 1, w, {
                L" [N] New [S] Shrink [E] Extend [F] Fmt [X] Del  |  [A] Apply Plan  [Z] Undo  [D] Discard  |  [H] Help  [Esc] Back",
                L" [A] Apply Plan  [Z] Undo  [D] Discard  |  [N/S/E/F/X] Stage  [Esc]"
            });
        }

        auto showCustomPartHelp = [&]() {
            std::vector<HelpEntry> chEntries = {
                {
                    L"Plan-Then-Execute Mode ([A] Apply  [Z] Undo  [D] Discard)",
                    L"Changes in Custom Partition Manager are staged into an in-memory Pending Plan first so you can inspect the PLANNED: bar, check right-hand contiguous space, and undo mistakes cleanly before diskpart touches Disk " +
                    std::to_wstring(d.diskNumber) + L". Type MAX (or press Enter where default is MAX) to claim 100% of contiguous unallocated space.",
                    L"Always stays strictly Basic Disk (Dynamic Disk conversion is never performed).",
                    Color::YELLOW, Color::GREEN
                },
                {
                    L"[N] Stage Partition Creation in Unallocated Gap",
                    L"Stages a new NTFS, FAT32, exFAT, GPT EFI (260-500 MB FAT32), or GPT 16 MB MSR partition inside a selected free gap without touching existing partitions.\n"
                    L"About 16 MB MSR: GPT OS drives need at most ONE 16 MB MSR per physical drive.",
                    L"Non-destructive to existing partitions (MBR disks hold at most 4 primary partitions).",
                    Color::GREEN, Color::GREEN
                },
                {
                    L"[S] Stage Shrink Volume (NTFS) & [E] Stage Extend Volume",
                    L"[S] Shrink reclaims free space at the end of an NTFS volume.\n"
                    L"[E] Extend expands a partition into contiguous unallocated space IMMEDIATELY to its right on the same Basic disk. Non-adjacent partitions cannot be merged across a middle partition.",
                    L"Contiguous right-side unallocated space >= 16 MB is required for Basic disk extend.",
                    Color::CYAN, Color::GREEN
                },
                {
                    L"[L] Change / Assign / Remove Drive Letter (Immediate Live Action)",
                    L"Assigns a free letter (D:-Z:), changes a letter, or removes a drive letter to hide a volume (requires no pending unapplied plan).",
                    L"5-layer protection blocks active OS (C:/X:), pagefiles, active BCD, VHDX hosts, and vhdbootmgr.exe volume.",
                    Color::CYAN, Color::YELLOW
                },
                {
                    L"[F] Stage Format / Convert Role  &  [X] Stage Delete Partition",
                    L"[F] formats a single partition as NTFS, FAT32, exFAT (Basic Data) or GPT EFI System (FAT32). [X] deletes a single partition into unallocated space.\n"
                    L"If your plan includes Format or Delete, [A] Apply requires typing 'APPLY PLAN'.",
                    L"DESTRUCTIVE TO TARGET PARTITION ONLY when applied.",
                    Color::RED, Color::RED
                }
            };
            showHelpModal(L"Custom Partition Manager - Help & Guidelines", chEntries);
        };

        auto ev = readKey();
        if (handleFontResizeKey(ev)) continue;

        auto pickGap = [&](disk::DiskGapInfo& outGap) -> bool {
            if (gaps.empty()) return false;
            if (gaps.size() == 1) {
                outGap = gaps[0];
                return true;
            }
            MenuPickerConfig gapCfg;
            gapCfg.envBadge = envBadge;
            gapCfg.bcdTarget = bcdDesc;
            gapCfg.targetContext = formatDiskTargetBanner(viewDisk);
            gapCfg.subTitle = L"Select Unallocated Space Gap on Disk " + std::to_wstring(d.diskNumber);
            gapCfg.maxRowsWithoutPanelOffset = 8;
            gapCfg.footerTiers = { L" [\x2191\x2193/j/k] Move   [Enter/1-9] Select Gap   [+/-] Text Size   [Esc] Cancel" };
            for (size_t gi = 0; gi < gaps.size(); ++gi) {
                gapCfg.items.push_back({
                    { L"Gap #" + std::to_wstring(gi + 1) + L" — Size: " + core::formatBytes(gaps[gi].lengthBytes) +
                          L" (Offset " + core::formatBytes(gaps[gi].startingOffset) + L")",
                      L"Free", Color::GREEN },
                    L"", L"", L"", Color::CYAN
                });
            }
            const int gsel = runMenuPicker(gapCfg);
            if (gsel < 0) return false;
            outGap = gaps[static_cast<size_t>(gsel)];
            return true;
        };

        auto validateSimulatedAppend = [&](const disk::PlannedPartitionOp& candidateOp, std::wstring& outErr) -> bool {
            disk::PartitionPlan probe = activePlan;
            probe.steps.push_back(candidateOp);
            auto probeSim = disk::simulatePartitionPlan(d, probe);
            if (!probeSim.valid) {
                outErr = probeSim.errorMessage;
                if (!probeSim.contiguityHint.empty()) {
                    if (!outErr.empty()) outErr += L"\n\n";
                    outErr += probeSim.contiguityHint;
                }
                return false;
            }
            activePlan.steps.push_back(candidateOp);
            return true;
        };

        if (ev.key == Key::ESCAPE || ev.key == Key::CHAR_Q) {
            if (!activePlan.steps.empty()) {
                if (!confirmAction(L"Discard " + std::to_wstring(activePlan.steps.size()) +
                                   L" unsaved planned operation(s) on Disk " + std::to_wstring(d.diskNumber) +
                                   L" — " + d.model + L"?\n\nNo disk changes have been written yet.",
                                   L"Discard & Exit", L"Stay")) {
                    continue;
                }
            }
            inSub = false;
        } else if (ev.key == Key::UP || ev.key == Key::CHAR_K) {
            if (!viewDisk.partitions.empty()) {
                partSel = (partSel - 1 + static_cast<int>(viewDisk.partitions.size())) % static_cast<int>(viewDisk.partitions.size());
            }
        } else if (ev.key == Key::DOWN || ev.key == Key::CHAR_J) {
            if (!viewDisk.partitions.empty()) {
                partSel = (partSel + 1) % static_cast<int>(viewDisk.partitions.size());
            }
        } else if (ev.key == Key::HOME) {
            if (!viewDisk.partitions.empty()) partSel = 0;
        } else if (ev.key == Key::END) {
            if (!viewDisk.partitions.empty()) partSel = static_cast<int>(viewDisk.partitions.size()) - 1;
        } else if (ev.key == Key::PAGE_UP) {
            if (!viewDisk.partitions.empty()) partSel = (std::max)(0, partSel - 5);
        } else if (ev.key == Key::PAGE_DOWN) {
            if (!viewDisk.partitions.empty()) partSel = (std::min)(static_cast<int>(viewDisk.partitions.size()) - 1, partSel + 5);
        } else if (ev.key == Key::F5) {
            continue;
        } else if (ev.key == Key::CHAR_H || ev.ch == L'?') {
            showCustomPartHelp();
        } else if (ev.ch == L'z' || ev.ch == L'Z') {
            if (!activePlan.steps.empty()) {
                activePlan.steps.pop_back();
            }
        } else if (ev.ch == L'd' || ev.ch == L'D') {
            if (!activePlan.steps.empty()) {
                if (confirmAction(L"Discard all " + std::to_wstring(activePlan.steps.size()) +
                                  L" staged operation(s) on Disk " + std::to_wstring(d.diskNumber) +
                                  L" — " + d.model + L"?",
                                  L"Discard Plan", L"Keep Plan")) {
                    activePlan.steps.clear();
                }
            }
        } else if (ev.ch == L'a' || ev.ch == L'A') {
            if (activePlan.steps.empty()) {
                showModalMessage(L"No Pending Operations",
                                 L"Queue at least one operation ([N], [S], [E], [F], or [X]) first.",
                                 Color::YELLOW);
                continue;
            }
            if (!simState.valid) {
                showModalMessage(L"Plan Validation Error", simState.errorMessage, Color::RED);
                continue;
            }

            bool hasDestructive = false;
            for (const auto& st : activePlan.steps) {
                if (st.type == disk::PlannedOpType::FORMAT_PART || st.type == disk::PlannedOpType::DELETE_PART) {
                    hasDestructive = true;
                    break;
                }
            }

            drawScreenFrame(envBadge, bcdDesc,
                            L"Review & Apply Partition Plan",
                            hasDestructive
                                ? L" Type 'APPLY PLAN' to execute destructive + staged steps   |   [Esc] Back"
                                : L" Confirm plan execution   |   [Esc] Back",
                            false, formatDiskTargetBanner(d));
            drawVisualDiskLayoutBar(5, 4, (std::max)(8, w - 8), d, L"CURRENT: ", Color::CYAN);
            drawVisualDiskLayoutBar(6, 4, (std::max)(8, w - 8), simState.projectedDisk, L"PLANNED: ", Color::YELLOW);

            int r = 8;
            const int maxR = (std::max)(8, h - 4);
            moveCursor(r++, 4);
            writePadded(L"Target Hardware: Disk " + std::to_wstring(d.diskNumber) + L" — " + d.model +
                        L" (" + d.getFormattedSize() + L", " + d.getPartStyleString() + L", Basic Disk)",
                        (std::max)(4, w - 8), Color::BRIGHT_WHITE);
            for (size_t si = 0; si < activePlan.steps.size() && r < maxR; ++si) {
                const auto& st = activePlan.steps[si];
                std::wstring risk = (st.type == disk::PlannedOpType::DELETE_PART || st.type == disk::PlannedOpType::FORMAT_PART)
                    ? L"[DESTRUCTIVE TO TARGET]"
                    : L"[NON-DESTRUCTIVE]";
                Color clr = (st.type == disk::PlannedOpType::DELETE_PART) ? Color::RED
                          : ((st.type == disk::PlannedOpType::FORMAT_PART) ? Color::YELLOW : Color::GREEN);
                moveCursor(r++, 4);
                writePadded(std::to_wstring(si + 1) + L". " + formatPlanOpActionBadge(st.type) + L" " +
                            st.summaryText + L"  " + risk, (std::max)(4, w - 8), clr);
            }

            bool proceedApply = false;
            if (hasDestructive) {
                int promptRow = std::clamp<int>(r + 1, 8, (std::max)(8, h - 3));
                clearArea(promptRow, h - 2);
                moveCursor(promptRow, 4);
                bool cancelApply = false;
                std::wstring typed = inputString(L"Plan includes Format/Delete. Type 'APPLY PLAN' to proceed: ",
                                                 32, L"", &cancelApply);
                if (!cancelApply && typed == L"APPLY PLAN") {
                    proceedApply = true;
                } else {
                    showModalMessage(L"Apply Cancelled", L"Confirmation mismatch or cancelled. Pending plan preserved.", Color::YELLOW);
                }
            } else {
                proceedApply = confirmAction(L"Apply " + std::to_wstring(activePlan.steps.size()) +
                                             L" non-destructive partition step(s) on Disk " +
                                             std::to_wstring(d.diskNumber) + L" — " + d.model + L"?",
                                             L"Apply Plan", L"Back to Plan");
            }
            if (!proceedApply) continue;

            drawScreenFrame(envBadge, bcdDesc,
                            L"Executing Partition Plan...",
                            L" Running diskpart sequentially... please wait",
                            false, formatDiskTargetBanner(d));
            moveCursor(6, 4);
            writePadded(L"Applying " + std::to_wstring(activePlan.steps.size()) +
                        L" step(s) to Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model + L")...",
                        (std::max)(4, w - 8), Color::YELLOW);

            bcd::BcdManager::instance().notifyEspDiskModified(d.diskNumber);
            auto execRes = disk::executePartitionPlan(activePlan);
            if (execRes.success) {
                std::wstring okMsg = L"Applied all " + std::to_wstring(execRes.completedSteps) +
                                     L" step(s) on Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model + L")!\n";
                for (const auto& sl : execRes.stepLogs) {
                    okMsg += L"\n  * " + sl;
                }
                activePlan.steps.clear();
                showModalMessage(L"Partition Plan Applied", okMsg, Color::GREEN);
            } else {
                std::wstring errMsg = L"Failed at step " + std::to_wstring(execRes.failedStepIndex + 1) +
                                      L" of " + std::to_wstring(activePlan.steps.size()) + L" on Disk " +
                                      std::to_wstring(d.diskNumber) + L" (" + d.model + L"):\n\n" +
                                      (execRes.errorMessage.empty() ? L"See vhdbootmgr.log." : execRes.errorMessage);
                if (execRes.completedSteps > 0 && execRes.completedSteps <= activePlan.steps.size()) {
                    activePlan.steps.erase(activePlan.steps.begin(),
                                           activePlan.steps.begin() + static_cast<ptrdiff_t>(execRes.completedSteps));
                    errMsg += L"\n\nCompleted steps were removed from the queue (" +
                              std::to_wstring(execRes.completedSteps) + L" succeeded).";
                }
                showModalMessage(L"Partition Plan Stopped", errMsg, Color::RED);
            }
        } else if (ev.key == Key::CHAR_N) {
            if (d.isWinPeBootMedia || viewDisk.isWinPeBootMedia) {
                showModalMessage(L"Blocked — WinPE Boot Media",
                                 L"Disk " + std::to_wstring(d.diskNumber) +
                                 L" hosts the live WinPE boot media. Creating partitions on it is blocked.",
                                 Color::RED);
                continue;
            }
            if (viewDisk.partStyle == disk::PartitionStyle::RAW) {
                showModalMessage(L"Uninitialized Disk", L"This disk has no GPT/MBR partition table. Use [P] to provision from scratch.", Color::YELLOW);
                continue;
            }
            if (viewDisk.partStyle == disk::PartitionStyle::MBR && viewDisk.mbrPrimarySlotCount >= 4) {
                bool hasExtendedGap = false;
                for (const auto& g : gaps) {
                    for (const auto& ext : viewDisk.mbrExtendedContainers) {
                        if (g.startingOffset >= ext.startingOffset &&
                            g.startingOffset + g.lengthBytes <= ext.startingOffset + ext.partitionLength) {
                            hasExtendedGap = true;
                            break;
                        }
                    }
                    if (hasExtendedGap) break;
                }
                if (!hasExtendedGap) {
                    const disk::MbrExtendedContainer* emptyExt = nullptr;
                    if (activePlan.steps.empty()) {
                        for (const auto& ext : d.mbrExtendedContainers) {
                            if (ext.partitionNumber == 0) continue;
                            bool hasChild = false;
                            for (const auto& pt : d.partitions) {
                                if (pt.partitionLength == 0) continue;
                                uint64_t ptEnd = pt.startingOffset + pt.partitionLength;
                                if (pt.startingOffset >= ext.startingOffset &&
                                    ptEnd <= ext.startingOffset + ext.partitionLength) {
                                    hasChild = true;
                                    break;
                                }
                            }
                            if (!hasChild) {
                                emptyExt = &ext;
                                break;
                            }
                        }
                    }
                    if (emptyExt != nullptr &&
                        confirmAction(L"MBR Disk " + std::to_wstring(d.diskNumber) +
                                      L" has all 4 primary slots used, including an empty Extended partition container (" +
                                      core::formatBytes(emptyExt->partitionLength) + L").\n\n"
                                      L"Delete the empty Extended container now to free 1 MBR Primary slot?",
                                      L"Delete Empty Extended", L"Cancel")) {
                        std::wstring delExtErr;
                        if (disk::deleteEmptyMbrExtendedContainer(d.diskNumber, emptyExt->startingOffset, L"", &delExtErr)) {
                            showModalMessage(L"Extended Container Removed",
                                             L"Deleted empty Extended container on Disk " + std::to_wstring(d.diskNumber) +
                                             L". You can now press [N] to create a Primary partition.",
                                             Color::GREEN);
                            continue;
                        }
                        showModalMessage(L"Could Not Delete Extended Container",
                                         delExtErr.empty() ? L"diskpart failed deleting empty Extended container." : delExtErr,
                                         Color::RED);
                        continue;
                    }
                    showModalMessage(L"MBR Limit Reached",
                                     L"MBR disks support at most 4 primary partition slots (Disk " + std::to_wstring(d.diskNumber) +
                                     L" already uses " + std::to_wstring(viewDisk.mbrPrimarySlotCount) +
                                     L" with no free Extended space).\nStage [X] Delete on an unused primary partition or use a GPT disk.",
                                     Color::YELLOW);
                    continue;
                }
            }
            if (gaps.empty()) {
                showModalMessage(L"No Unallocated Space",
                                 L"No unallocated gap >= 16 MB was found in the projected layout on Disk " +
                                 std::to_wstring(d.diskNumber) +
                                 L".\nStage [S] Shrink Volume on an NTFS partition to free space first.",
                                 Color::YELLOW);
                continue;
            }
            disk::DiskGapInfo chosenGap;
            if (!pickGap(chosenGap)) continue;

            const bool hasMsr = disk::diskHasMsrPartition(viewDisk);
            std::vector<disk::CustomPartRole> roleValues = {
                disk::CustomPartRole::BASIC_DATA_NTFS,
                disk::CustomPartRole::BASIC_DATA_FAT32,
                disk::CustomPartRole::BASIC_DATA_EXFAT
            };
            MenuPickerConfig roleCfg;
            roleCfg.envBadge = envBadge;
            roleCfg.bcdTarget = bcdDesc;
            roleCfg.targetContext = formatGapTargetBanner(viewDisk, chosenGap);
            roleCfg.subTitle = L"Stage New Partition in " + core::formatBytes(chosenGap.lengthBytes) + L" Unallocated Gap:";
            roleCfg.maxRowsWithPanelOffset = 10;
            roleCfg.panelMinHeight = 18;
            roleCfg.footerTiers = {
                L" [\x2191\x2193/j/k] Move   [Enter/1-5] Select Type   [+/-] Text Size   [Esc] Cancel"
            };
            roleCfg.items.push_back({
                { L"Basic Data Partition (NTFS — for Windows / \\vhd\\ files)", L"NTFS", Color::CYAN },
                L"Standard Windows Data Partition (NTFS)",
                L"Recommended for Windows OS drives, general files, and VHD/VHDX hosting.",
                L"Staged into Pending Plan as NTFS.", Color::GREEN
            });
            roleCfg.items.push_back({
                { L"Basic Data Partition (FAT32 — Legacy / Cross-Platform Data)", L"FAT32", Color::WHITE },
                L"FAT32 Data Partition",
                L"Compatible across Windows/Linux/macOS/firmware (4 GB max single file; max label 11 chars).",
                L"Staged into Pending Plan as FAT32.", Color::GREEN
            });
            roleCfg.items.push_back({
                { L"Basic Data Partition (exFAT — Large Portable Storage)", L"exFAT", Color::WHITE },
                L"exFAT Data Partition",
                L"Supports >4 GB files across Windows and macOS/Linux (max label 15 chars; not for native Windows OS).",
                L"Staged into Pending Plan as exFAT.", Color::GREEN
            });
            if (viewDisk.partStyle == disk::PartitionStyle::GPT) {
                roleValues.push_back(disk::CustomPartRole::EFI_FAT32);
                roleCfg.items.push_back({
                    { L"EFI System Partition (260-500 MB FAT32 — UEFI Boot)", L"EFI", Color::GREEN },
                    L"GPT EFI System Partition (FAT32)",
                    L"Stores \\EFI\\Microsoft\\Boot\\BCD (and Linux/GRUB bootloaders) on GPT disks.",
                    L"Hidden (no drive letter) after formatting.", Color::CYAN
                });
                roleValues.push_back(disk::CustomPartRole::MSR_RESERVED);
                roleCfg.items.push_back({
                    { L"Microsoft Reserved Partition (16 MB MSR)",
                      hasMsr ? L"Already Has MSR" : L"1x Per GPT OS Disk",
                      hasMsr ? Color::DEFAULT : Color::YELLOW },
                    L"GPT Microsoft Reserved Partition (16 MB MSR)",
                    hasMsr
                        ? L"This disk layout ALREADY has an MSR partition. You do NOT need another MSR."
                        : L"Windows uses at most ONE 16 MB MSR per GPT OS drive (not needed per partition or for data/VHDX storage).",
                    hasMsr ? L"Caution: redundant duplicate MSR." : L"Creates 16 MB unformatted reserved space.",
                    hasMsr ? Color::YELLOW : Color::GREEN
                });
            }
            const int rsel = runMenuPicker(roleCfg);
            if (rsel < 0 || rsel >= static_cast<int>(roleValues.size())) continue;

            disk::CustomPartRole role = roleValues[static_cast<size_t>(rsel)];
            if (role == disk::CustomPartRole::MSR_RESERVED && hasMsr) {
                if (!confirmAction(L"Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model +
                                   L") already has a 16 MB MSR partition.\n"
                                   L"Windows only uses one MSR per physical GPT disk — creating another is unnecessary.\n\n"
                                   L"Stage a second MSR anyway?",
                                   L"Stage Anyway", L"Cancel")) {
                    continue;
                }
            }

            constexpr uint64_t kMiB = 1024ULL * 1024ULL;
            uint64_t maxGapMb = chosenGap.lengthBytes / kMiB;
            if (maxGapMb > 16) maxGapMb -= 1;
            const bool gapExceedsFat32 = (chosenGap.lengthBytes > 32768ULL * kMiB);
            uint64_t minMb = (role == disk::CustomPartRole::EFI_FAT32) ? 32ULL : 16ULL;
            if (role == disk::CustomPartRole::EFI_FAT32 && maxGapMb < 32ULL) {
                showModalMessage(L"Gap Too Small for EFI", L"EFI FAT32 partitions require at least 32 MB (260-500 MB recommended).", Color::YELLOW);
                continue;
            }
            if (maxGapMb < minMb) {
                showModalMessage(L"Gap Too Small", L"Gap has less than " + std::to_wstring(minMb) + L" MB usable after alignment.", Color::YELLOW);
                continue;
            }
            const bool isFat32Role = (role == disk::CustomPartRole::BASIC_DATA_FAT32 ||
                                      role == disk::CustomPartRole::EFI_FAT32);
            const uint64_t effectiveMaxMb = isFat32Role ? (std::min)(maxGapMb, 32768ULL) : maxGapMb;
            const std::wstring defInput =
                (role == disk::CustomPartRole::MSR_RESERVED) ? L"16"
                : ((role == disk::CustomPartRole::EFI_FAT32) ? std::to_wstring((std::min)(500ULL, effectiveMaxMb))
                : ((role == disk::CustomPartRole::BASIC_DATA_FAT32 && gapExceedsFat32) ? L"32768"
                : L"MAX"));

            drawScreenFrame(envBadge, bcdDesc,
                            L"Stage New Partition Size & Label",
                            L" Enter MB or MAX (Enter accepts default)   |   [Esc] Cancel",
                            false, formatGapTargetBanner(viewDisk, chosenGap));
            moveCursor(6, 4);
            writePadded(L"Selected Gap Size: " + std::to_wstring(maxGapMb) + L" MB (" +
                        core::formatBytes(chosenGap.lengthBytes) +
                        (isFat32Role && gapExceedsFat32 ? L") — FAT32 max 32768 MB" : L") — type MAX to claim 100%"),
                        (std::max)(4, w - 8), Color::GREEN);
            moveCursor(8, 4);
            bool cSz = false;
            std::wstring szStr = inputString(L"Size in MB or MAX (" + std::to_wstring(minMb) + L".." + std::to_wstring(effectiveMaxMb) + L"): ",
                                             16, defInput, &cSz);
            if (cSz) continue;
            uint64_t sizeMb = 0;
            bool isMaxGap = false;
            if (!parseSizeMbOrMax(szStr, minMb, effectiveMaxMb, sizeMb, isMaxGap)) {
                showModalMessage(L"Invalid Size",
                                 L"Enter a size between " + std::to_wstring(minMb) + L" and " +
                                 std::to_wstring(effectiveMaxMb) + L" MB, or MAX.", Color::YELLOW);
                continue;
            }
            if (isFat32Role && gapExceedsFat32 && isMaxGap) {
                isMaxGap = false;
                sizeMb = 32768ULL;
            }
            std::wstring label = L"VHD_DATA";
            const bool isDataRole = (role == disk::CustomPartRole::BASIC_DATA_NTFS ||
                                     role == disk::CustomPartRole::BASIC_DATA_FAT32 ||
                                     role == disk::CustomPartRole::BASIC_DATA_EXFAT);
            if (isDataRole) {
                const int maxLblLen = (role == disk::CustomPartRole::BASIC_DATA_FAT32) ? 11
                                    : ((role == disk::CustomPartRole::BASIC_DATA_EXFAT) ? 15 : 32);
                const int lblRow = std::clamp<int>(getCursorRow(8) + 2, 6, (std::max)(6, h - 2));
                clearArea(lblRow, h - 2);
                moveCursor(lblRow, 4);
                bool cLbl = false;
                label = disk::sanitizeVolumeLabel(
                    inputString(L"Volume Label (max " + std::to_wstring(maxLblLen) + L" chars): ", maxLblLen, L"VHD_DATA", &cLbl),
                    L"VHD_DATA",
                    static_cast<size_t>(maxLblLen));
                if (cLbl) continue;
                if (!core::isAnsiCodepageRepresentable(label)) {
                    showModalMessage(L"Invalid Characters",
                                     L"Volume label '" + label + L"' contains characters not representable in system ANSI codepage.",
                                     Color::YELLOW);
                    continue;
                }
            }

            disk::PlannedPartitionOp op;
            op.type = disk::PlannedOpType::CREATE_IN_GAP;
            op.targetStartOffset = chosenGap.startingOffset;
            op.targetGapLength = chosenGap.lengthBytes;
            op.createRole = role;
            op.sizeMb = isMaxGap ? maxGapMb : sizeMb;
            op.claimMaxGap = isMaxGap;
            op.volumeLabel = label;
            std::wstring roleShort = (role == disk::CustomPartRole::EFI_FAT32) ? L"EFI FAT32"
                                   : ((role == disk::CustomPartRole::MSR_RESERVED) ? L"16 MB MSR"
                                   : ((role == disk::CustomPartRole::BASIC_DATA_FAT32) ? L"FAT32"
                                   : ((role == disk::CustomPartRole::BASIC_DATA_EXFAT) ? L"exFAT" : L"NTFS")));
            op.summaryText = L"Create " + roleShort + L" (" +
                             (isMaxGap ? (L"MAX " + std::to_wstring(maxGapMb) + L" MB") : (std::to_wstring(sizeMb) + L" MB")) +
                             L")" + (isDataRole ? (L" [" + label + L"]") : L"");

            std::wstring simErr;
            if (!validateSimulatedAppend(op, simErr)) {
                showModalMessage(L"Cannot Stage Partition", simErr, Color::YELLOW);
            }
        } else if (ev.ch == L's' || ev.ch == L'S') {
            if (viewDisk.partitions.empty()) continue;
            const auto& p = viewDisk.partitions[static_cast<size_t>(partSel)];
            if (viewDisk.partStyle == disk::PartitionStyle::GPT && IsEqualGUID(p.partitionTypeGuid, disk::MSR_GUID)) {
                showModalMessage(L"Cannot Shrink MSR", L"Microsoft Reserved (MSR) partitions have no filesystem and cannot be shrunk.", Color::YELLOW);
                continue;
            }
            const auto* baseP = findBasePartitionForSimulated(p);
            if (!baseP || isPartitionCreatedInPlan(p) || isPartitionStagedMutatedOrResized(p)) {
                showModalMessage(L"Apply Plan Before Shrinking",
                                 L"Shrinking queries live NTFS volume bounds via diskpart.\n"
                                 L"Apply or discard pending layout changes on this partition first.",
                                 Color::YELLOW);
                continue;
            }
            auto val = disk::validatePartitionMutationSafety(d, *baseP);
            if (!val.allowed) {
                showModalMessage(L"Safety Block", val.blockReason, Color::RED);
                continue;
            }
            if (val.isForeignOrNonWindows) {
                showModalMessage(L"Non-Windows Filesystem",
                                 L"Cannot NTFS-shrink " + val.foreignSignatureLabel + L" on Disk " +
                                 std::to_wstring(d.diskNumber) + L", Part " + std::to_wstring(baseP->partitionNumber) + L".",
                                 Color::YELLOW);
                continue;
            }
            uint64_t maxShrinkMb = 0;
            std::wstring qErr;
            moveCursor(h - 2, 4);
            writePadded(L"Querying maximum reclaimable shrink size via diskpart...", (std::max)(4, w - 8), Color::YELLOW);
            if (!disk::queryNtfsShrinkMaxMb(d.diskNumber, baseP->partitionNumber, maxShrinkMb, &qErr) || maxShrinkMb < 16) {
                showModalMessage(L"Cannot Shrink Partition",
                                 qErr.empty() ? L"No shrinkable NTFS space >= 16 MB reported on Part " + std::to_wstring(baseP->partitionNumber) : qErr,
                                 Color::YELLOW);
                continue;
            }
            drawScreenFrame(envBadge, bcdDesc,
                            L"Stage NTFS Shrink: Disk " + std::to_wstring(d.diskNumber) + L", Part " + std::to_wstring(p.partitionNumber),
                            L" Enter size in MB to reclaim   |   [Esc] Cancel",
                            false, formatPartTargetBanner(viewDisk, p));
            int shRow = 6;
            if (h >= 11) {
                moveCursor(6, 4);
                writePadded(L"Maximum Reclaimable Space: " + std::to_wstring(maxShrinkMb) + L" MB", (std::max)(4, w - 8), Color::GREEN);
                shRow = std::clamp<int>(getCursorRow(6) + 2, 6, (std::max)(6, h - 2));
            }
            clearArea(shRow, h - 2);
            moveCursor(shRow, 4);
            bool cSh = false;
            uint64_t defShrink = (std::min)(1024ULL, maxShrinkMb);
            std::wstring shStr = inputString(L"Enter MB to shrink or MAX (16.." + std::to_wstring(maxShrinkMb) + L"): ",
                                             16, std::to_wstring(defShrink), &cSh);
            if (cSh) continue;
            uint64_t shrinkMb = 0;
            bool shrinkMax = false;
            if (!parseSizeMbOrMax(shStr, 16ULL, maxShrinkMb, shrinkMb, shrinkMax)) {
                showModalMessage(L"Invalid Shrink Size", L"Enter a value between 16 and " + std::to_wstring(maxShrinkMb) + L" MB.", Color::YELLOW);
                continue;
            }
            disk::PlannedPartitionOp op;
            op.type = disk::PlannedOpType::SHRINK_NTFS;
            op.displayPartNumber = p.partitionNumber;
            op.targetStartOffset = p.startingOffset;
            op.targetPartitionId = p.partitionId;
            op.sizeMb = shrinkMb;
            op.summaryText = L"Shrink Part " + std::to_wstring(p.partitionNumber) + L" by -" + std::to_wstring(shrinkMb) + L" MB";
            std::wstring simErr;
            if (!validateSimulatedAppend(op, simErr)) {
                showModalMessage(L"Cannot Stage Shrink", simErr, Color::YELLOW);
            }
        } else if (ev.ch == L'e' || ev.ch == L'E') {
            if (viewDisk.partitions.empty()) continue;
            const auto& p = viewDisk.partitions[static_cast<size_t>(partSel)];
            if (viewDisk.partStyle == disk::PartitionStyle::GPT && IsEqualGUID(p.partitionTypeGuid, disk::MSR_GUID)) {
                showModalMessage(L"Cannot Extend MSR", L"Microsoft Reserved (MSR) partitions cannot be extended.", Color::YELLOW);
                continue;
            }
            if (p.isEsp) {
                showModalMessage(L"Cannot Extend EFI", L"EFI System Partitions (FAT32) cannot be safely extended.", Color::YELLOW);
                continue;
            }
            if (const auto* baseP = findBasePartitionForSimulated(p)) {
                auto val = disk::validatePartitionMutationSafety(d, *baseP);
                if (!val.allowed) {
                    showModalMessage(L"Safety Block", val.blockReason, Color::RED);
                    continue;
                }
            }
            if (disk::isLinuxOrForeignPartition(p)) {
                showModalMessage(L"Non-Windows Filesystem",
                                 L"Cannot extend " + (p.fsLabel.empty() ? L"Linux/Foreign" : p.fsLabel) + L" partition.",
                                 Color::YELLOW);
                continue;
            }
            const bool isNtfsExtend = (p.fsSig == core::FilesystemSignature::NTFS ||
                                       core::equalsIgnoreCase(p.fsLabel, L"NTFS"));
            if (!isNtfsExtend) {
                std::wstring fsShow = p.fsLabel.empty() ? L"Unknown/RAW" : p.fsLabel;
                showModalMessage(L"Unsupported Filesystem",
                                 L"Only NTFS Basic partitions can be extended (detected: " + fsShow + L").",
                                 Color::YELLOW);
                continue;
            }
            uint64_t trailBytes = disk::calculateContiguousTrailingGapBytes(viewDisk, p.partitionNumber);
            uint64_t maxExtendMb = trailBytes / (1024ULL * 1024ULL);
            if (maxExtendMb > 16) maxExtendMb -= 1;
            if (maxExtendMb < 16) {
                std::wstring hint = disk::buildExtendContiguityHint(viewDisk, p.partitionNumber);
                showModalMessage(L"Cannot Extend Partition", hint, Color::YELLOW);
                continue;
            }
            drawScreenFrame(envBadge, bcdDesc,
                            L"Stage Volume Extend: Disk " + std::to_wstring(d.diskNumber) + L", Part " + std::to_wstring(p.partitionNumber),
                            L" Enter MB or MAX to claim trailing space   |   [Esc] Cancel",
                            false, formatPartTargetBanner(viewDisk, p));
            int exRow = 6;
            if (h >= 11) {
                moveCursor(6, 4);
                writePadded(L"Contiguous Trailing Space: " + std::to_wstring(maxExtendMb) + L" MB (press Enter/MAX for 100%)",
                            (std::max)(4, w - 8), Color::GREEN);
                exRow = std::clamp<int>(getCursorRow(6) + 2, 6, (std::max)(6, h - 2));
            }
            clearArea(exRow, h - 2);
            moveCursor(exRow, 4);
            bool cEx = false;
            std::wstring exStr = inputString(L"Enter MB to extend or MAX (16.." + std::to_wstring(maxExtendMb) + L"): ",
                                             16, L"MAX", &cEx);
            if (cEx) continue;
            uint64_t extendMb = 0;
            bool isMaxExt = false;
            if (!parseSizeMbOrMax(exStr, 16ULL, maxExtendMb, extendMb, isMaxExt)) {
                showModalMessage(L"Invalid Extend Size",
                                 L"Enter a value between 16 and " + std::to_wstring(maxExtendMb) + L" MB, or MAX.", Color::YELLOW);
                continue;
            }
            disk::PlannedPartitionOp op;
            op.type = disk::PlannedOpType::EXTEND_NTFS;
            op.displayPartNumber = p.partitionNumber;
            op.targetStartOffset = p.startingOffset;
            op.targetPartitionId = p.partitionId;
            op.sizeMb = extendMb;
            op.claimMaxGap = isMaxExt;
            uint64_t summaryMaxMb = trailBytes / (1024ULL * 1024ULL);
            op.summaryText = L"Extend Part " + std::to_wstring(p.partitionNumber) + L" by +" +
                             (isMaxExt ? (L"MAX (~" + std::to_wstring(summaryMaxMb) + L" MB)") : (std::to_wstring(extendMb) + L" MB"));
            std::wstring simErr;
            if (!validateSimulatedAppend(op, simErr)) {
                showModalMessage(L"Cannot Stage Extend", simErr, Color::YELLOW);
            }
        } else if (ev.ch == L'l' || ev.ch == L'L') {
            if (!activePlan.steps.empty()) {
                showModalMessage(L"Apply or Discard Pending Plan First",
                                 L"[L] Drive Letter executes immediately on live mounted volumes.\n"
                                 L"Please [A] Apply Plan or [D] Discard your pending layout plan before assigning drive letters.",
                                 Color::YELLOW);
                continue;
            }
            if (viewDisk.partitions.empty()) continue;
            const auto& p = viewDisk.partitions[static_cast<size_t>(partSel)];
            if (d.partStyle == disk::PartitionStyle::GPT && IsEqualGUID(p.partitionTypeGuid, disk::MSR_GUID)) {
                showModalMessage(L"No Volume on MSR", L"Microsoft Reserved (MSR) partitions cannot be assigned a drive letter.", Color::YELLOW);
                continue;
            }
            auto val = disk::validatePartitionMutationSafety(d, p);
            if (!val.allowed) {
                showModalMessage(L"Safety Block", val.blockReason, Color::RED);
                continue;
            }
            const bool isRec = (d.partStyle == disk::PartitionStyle::GPT && IsEqualGUID(p.partitionTypeGuid, disk::RECOVERY_GUID));
            if (p.isEsp || isRec) {
                if (!confirmAction(L"Caution: Disk " + std::to_wstring(d.diskNumber) + L" — " + d.model +
                                   L", Part " + std::to_wstring(p.partitionNumber) +
                                   (p.isEsp ? L" is an EFI System Partition." : L" is a Windows Recovery partition.") +
                                   L"\nWindows normally keeps this partition hidden without a drive letter.\n"
                                   L"Open Drive Letter options anyway?",
                                   L"Continue", L"Cancel")) {
                    continue;
                }
            }

            std::vector<wchar_t> freeLtrs = collectFreeDriveLetters();
            MenuPickerConfig ltrCfg;
            ltrCfg.envBadge = envBadge;
            ltrCfg.bcdTarget = bcdDesc;
            ltrCfg.targetContext = formatPartTargetBanner(d, p);
            ltrCfg.subTitle = L"Drive Letter Options — Disk " + std::to_wstring(d.diskNumber) +
                              L", Part " + std::to_wstring(p.partitionNumber) +
                              L" (Current: " + (p.currentDriveLetter ? (std::wstring(1, p.currentDriveLetter) + L":") : L"None") + L")";
            ltrCfg.maxRowsWithoutPanelOffset = 9;
            ltrCfg.footerTiers = { L" [\x2191\x2193/j/k] Move   [Enter/1-9] Apply Choice   [+/-] Text Size   [Esc] Cancel" };

            int removeIdx = -1;
            int autoIdx = -1;
            std::vector<wchar_t> idxToLetter;
            if (p.currentDriveLetter != 0) {
                removeIdx = static_cast<int>(ltrCfg.items.size());
                ltrCfg.items.push_back({
                    { L"[Remove Drive Letter (" + std::wstring(1, p.currentDriveLetter) + L":) — Hide Volume]", L"Hide", Color::YELLOW },
                    L"", L"", L"", Color::YELLOW
                });
                idxToLetter.push_back(0);
            } else if (!freeLtrs.empty()) {
                autoIdx = static_cast<int>(ltrCfg.items.size());
                wchar_t autoLtr = freeLtrs[0];
                ltrCfg.items.push_back({
                    { L"[Auto-Assign Next Free Letter (" + std::wstring(1, autoLtr) + L":)]", L"Auto", Color::GREEN },
                    L"", L"", L"", Color::GREEN
                });
                idxToLetter.push_back(autoLtr);
            }
            for (wchar_t fl : freeLtrs) {
                ltrCfg.items.push_back({
                    { std::wstring(p.currentDriveLetter ? L"Change Drive Letter to " : L"Assign Drive Letter ") +
                      std::wstring(1, fl) + L":", L"Letter", Color::CYAN },
                    L"", L"", L"", Color::CYAN
                });
                idxToLetter.push_back(fl);
            }
            if (ltrCfg.items.empty()) {
                showModalMessage(L"No Letters Available", L"All drive letters D:-Z: are currently in use.", Color::YELLOW);
                continue;
            }
            const int lsel = runMenuPicker(ltrCfg);
            if (lsel < 0 || lsel >= static_cast<int>(idxToLetter.size())) continue;

            std::wstring ltrErr;
            if (lsel == removeIdx) {
                if (!confirmAction(L"Remove drive letter " + std::wstring(1, p.currentDriveLetter) +
                                   L": from Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model +
                                   L"), Part " + std::to_wstring(p.partitionNumber) +
                                   L"?\nFiles stay intact, but Explorer paths and shortcuts to " +
                                   std::wstring(1, p.currentDriveLetter) + L": will stop resolving until reassigned.",
                                   L"Remove Letter", L"Cancel")) {
                    continue;
                }
                if (disk::removePartitionDriveLetter(d.diskNumber, p.partitionNumber, L"", &ltrErr)) {
                    showModalMessage(L"Drive Letter Removed",
                                     L"Removed " + std::wstring(1, p.currentDriveLetter) + L": from Disk " +
                                     std::to_wstring(d.diskNumber) + L", Part " + std::to_wstring(p.partitionNumber) + L" cleanly.",
                                     Color::GREEN);
                } else {
                    showModalMessage(L"Failed", ltrErr.empty() ? L"See vhdbootmgr.log." : ltrErr, Color::RED);
                }
            } else {
                wchar_t chosenLtr = (lsel == autoIdx) ? freeLtrs[0] : idxToLetter[static_cast<size_t>(lsel)];
                if (disk::assignPartitionDriveLetter(d.diskNumber, p.partitionNumber, chosenLtr, L"", &ltrErr)) {
                    showModalMessage(L"Drive Letter Updated",
                                     L"Disk " + std::to_wstring(d.diskNumber) + L", Part " + std::to_wstring(p.partitionNumber) +
                                     L" is now mounted at " + std::wstring(1, chosenLtr) + L":", Color::GREEN);
                } else {
                    showModalMessage(L"Failed", ltrErr.empty() ? L"See vhdbootmgr.log." : ltrErr, Color::RED);
                }
            }
        } else if (ev.ch == L'f' || ev.ch == L'F' || ev.ch == L'x' || ev.ch == L'X') {
            if (viewDisk.partitions.empty()) continue;
            bool isDel = (ev.ch == L'x' || ev.ch == L'X');
            const auto& p = viewDisk.partitions[static_cast<size_t>(partSel)];
            if (!isDel && viewDisk.partStyle == disk::PartitionStyle::GPT && IsEqualGUID(p.partitionTypeGuid, disk::MSR_GUID)) {
                showModalMessage(L"Cannot Format MSR",
                                 L"Partition " + std::to_wstring(p.partitionNumber) +
                                 L" is a 16 MB Microsoft Reserved (MSR) partition with no filesystem.\n"
                                 L"Use [X] Delete Partition instead if you want to reclaim the space.",
                                 Color::YELLOW);
                continue;
            }
            if (const auto* baseP = findBasePartitionForSimulated(p)) {
                auto val = disk::validatePartitionMutationSafety(d, *baseP);
                if (!val.allowed) {
                    showModalMessage(L"Safety Block", val.blockReason, Color::RED);
                    continue;
                }
                if (!val.warnings.empty()) {
                    std::wstring wJoined = L"Target: Disk " + std::to_wstring(d.diskNumber) + L" — " + d.model +
                                           L", Part " + std::to_wstring(p.partitionNumber) + L" (" +
                                           core::formatBytes(p.partitionLength) + L")\n\n";
                    for (const auto& wm : val.warnings) wJoined += L"WARNING: " + wm + L"\n";
                    wJoined += L"\nStage this operation into Pending Plan anyway?";
                    if (!confirmAction(wJoined, L"Stage Anyway", L"Cancel")) {
                        continue;
                    }
                }
            }

            disk::FormatPartitionTarget fmtTarget = disk::FormatPartitionTarget::NTFS_DATA;
            std::wstring fmtTargetDesc = L"NTFS (Basic Data)";
            std::wstring fmtLabel = L"Data";
            if (!isDel) {
                std::vector<disk::FormatPartitionTarget> fmtOpts = {
                    disk::FormatPartitionTarget::NTFS_DATA,
                    disk::FormatPartitionTarget::FAT32_DATA,
                    disk::FormatPartitionTarget::EXFAT_DATA
                };
                MenuPickerConfig fmtCfg;
                fmtCfg.envBadge = envBadge;
                fmtCfg.bcdTarget = bcdDesc;
                fmtCfg.targetContext = formatPartTargetBanner(viewDisk, p);
                fmtCfg.subTitle = L"Stage Format / Role Conversion — Choose Filesystem:";
                fmtCfg.maxRowsWithoutPanelOffset = 9;
                fmtCfg.panelMinHeight = 18;
                fmtCfg.footerTiers = { L" [\x2191\x2193/j/k] Move   [Enter/1-4] Select Format   [+/-] Text Size   [Esc] Cancel" };
                fmtCfg.items.push_back({
                    { L"NTFS — Basic Data Partition", L"NTFS", Color::CYAN },
                    L"Format as NTFS (Basic Data Partition)",
                    p.isEsp ? L"Converts this EFI partition's GPT Type GUID to Basic Data, formats NTFS, and assigns a drive letter."
                            : L"Formats partition as NTFS (max volume label 32 chars).",
                    L"Queued in Pending Plan (erases target partition on [A] Apply).", Color::YELLOW
                });
                fmtCfg.items.push_back({
                    { L"FAT32 — Basic Data Partition", L"FAT32", Color::WHITE },
                    L"Format as FAT32 (Basic Data Partition)",
                    p.isEsp ? L"Converts this EFI partition's GPT Type GUID to Basic Data, formats FAT32, and assigns a drive letter."
                            : L"Formats partition as FAT32 Data (max 4 GB files; max volume label 11 chars).",
                    L"Queued in Pending Plan (erases target partition on [A] Apply).", Color::YELLOW
                });
                fmtCfg.items.push_back({
                    { L"exFAT — Basic Data Partition", L"exFAT", Color::WHITE },
                    L"Format as exFAT (Basic Data Partition)",
                    p.isEsp ? L"Converts this EFI partition's GPT Type GUID to Basic Data, formats exFAT, and assigns a drive letter."
                            : L"Formats partition as exFAT (max volume label 15 chars).",
                    L"Queued in Pending Plan (erases target partition on [A] Apply).", Color::YELLOW
                });
                if (viewDisk.partStyle == disk::PartitionStyle::GPT) {
                    fmtOpts.push_back(disk::FormatPartitionTarget::EFI_SYSTEM_FAT32);
                    fmtCfg.items.push_back({
                        { L"FAT32 — EFI System Partition (UEFI Boot, Hidden)", L"EFI ESP", Color::GREEN },
                        L"Format as GPT EFI System Partition (FAT32)",
                        L"Sets GPT EFI System Partition GUID, formats FAT32, and hides drive letter.",
                        L"Queued in Pending Plan (erases target partition on [A] Apply).", Color::YELLOW
                    });
                }
                const int fsSel = runMenuPicker(fmtCfg);
                if (fsSel < 0 || fsSel >= static_cast<int>(fmtOpts.size())) continue;
                fmtTarget = fmtOpts[static_cast<size_t>(fsSel)];
                if (fmtTarget == disk::FormatPartitionTarget::EFI_SYSTEM_FAT32 && p.partitionLength < 32ULL * 1024 * 1024) {
                    showModalMessage(L"Too Small for EFI", L"EFI FAT32 partitions must be at least 32 MB.", Color::YELLOW);
                    continue;
                }
                if ((fmtTarget == disk::FormatPartitionTarget::FAT32_DATA ||
                     fmtTarget == disk::FormatPartitionTarget::EFI_SYSTEM_FAT32) &&
                    p.partitionLength > 32768ULL * 1024ULL * 1024ULL) {
                    showModalMessage(L"Partition Too Large for FAT32",
                                     L"Windows/diskpart limits FAT32 formatting to 32768 MB (32 GB).\n"
                                     L"Choose NTFS or exFAT instead, or shrink the partition first.",
                                     Color::YELLOW);
                    continue;
                }
                fmtTargetDesc = (fmtTarget == disk::FormatPartitionTarget::EFI_SYSTEM_FAT32) ? L"FAT32 (EFI System)"
                              : ((fmtTarget == disk::FormatPartitionTarget::FAT32_DATA) ? L"FAT32 (Basic Data)"
                              : ((fmtTarget == disk::FormatPartitionTarget::EXFAT_DATA) ? L"exFAT (Basic Data)" : L"NTFS (Basic Data)"));

                const bool toEfi = (fmtTarget == disk::FormatPartitionTarget::EFI_SYSTEM_FAT32);
                const int maxLblLen = (fmtTarget == disk::FormatPartitionTarget::FAT32_DATA || toEfi) ? 11
                                    : ((fmtTarget == disk::FormatPartitionTarget::EXFAT_DATA) ? 15 : 32);
                const std::wstring defLbl = toEfi ? L"SYSTEM" : L"Data";
                drawScreenFrame(envBadge, bcdDesc,
                                L"Stage Format Label -> " + fmtTargetDesc,
                                L" Enter new volume label   |   [Esc] Cancel",
                                false, formatPartTargetBanner(viewDisk, p));
                moveCursor(6, 4);
                bool cancelLbl = false;
                fmtLabel = disk::sanitizeVolumeLabel(
                    inputString(L"New Volume Label (max " + std::to_wstring(maxLblLen) + L" chars): ", maxLblLen, defLbl, &cancelLbl),
                    defLbl,
                    static_cast<size_t>(maxLblLen));
                if (cancelLbl) continue;
                if (!core::isAnsiCodepageRepresentable(fmtLabel)) {
                    showModalMessage(L"Invalid Characters",
                                     L"Volume label '" + fmtLabel + L"' contains characters not representable in system ANSI codepage.",
                                     Color::YELLOW);
                    continue;
                }
            }

            disk::PlannedPartitionOp op;
            op.type = isDel ? disk::PlannedOpType::DELETE_PART : disk::PlannedOpType::FORMAT_PART;
            op.displayPartNumber = p.partitionNumber;
            op.targetStartOffset = p.startingOffset;
            op.targetPartitionId = p.partitionId;
            op.targetWasSpecialGpt = (viewDisk.partStyle == disk::PartitionStyle::GPT &&
                (IsEqualGUID(p.partitionTypeGuid, disk::MSR_GUID) ||
                 IsEqualGUID(p.partitionTypeGuid, disk::RECOVERY_GUID)));
            op.formatTarget = fmtTarget;
            op.volumeLabel = fmtLabel;
            op.summaryText = isDel
                ? (L"Delete Part " + std::to_wstring(p.partitionNumber) + L" (" + core::formatBytes(p.partitionLength) + L")")
                : (L"Format Part " + std::to_wstring(p.partitionNumber) + L" -> " + fmtTargetDesc + L" [" + fmtLabel + L"]");
            std::wstring simErr;
            if (!validateSimulatedAppend(op, simErr)) {
                showModalMessage(L"Cannot Stage Operation", simErr, Color::YELLOW);
            }
        }
    }
}

bool offerOnlineOtherOfflineDisks(const std::wstring& reasonPrompt) {
    std::vector<uint32_t> otherOfflineDisks;
    for (const auto& dk : disk::enumerateDisks()) {
        if (dk.isOffline && !dk.isWinPeBootMedia) {
            otherOfflineDisks.push_back(dk.diskNumber);
        }
    }
    if (!otherOfflineDisks.empty() &&
        confirmAction(L"Detected " + std::to_wstring(otherOfflineDisks.size()) +
                      L" Offline disk(s) (common under WinPE SAN Policy = OfflineAll).\n\n" +
                      reasonPrompt)) {
        for (uint32_t offNum : otherOfflineDisks) {
            disk::onlinePhysicalDisk(offNum, nullptr);
        }
        return true;
    }
    return false;
}

} // namespace

void runDiskProvisionerMenu(const core::SystemInfo& sysInfo, const std::wstring& envBadge, const std::wstring& bcdTarget) {
    auto disks = disk::enumerateDisks();
    int selected = 0;
    int scrollOffset = 0;
    bool inDisk = true;

    while (inDisk) {
        if (disks.empty()) {
            selected = 0;
        } else if (selected >= static_cast<int>(disks.size())) {
            selected = static_cast<int>(disks.size()) - 1;
        }
        int w = getConsoleWidth();
        int h = getConsoleHeight();

        std::wstring mainTargetBanner = disks.empty()
            ? L"Target: No physical disks detected"
            : formatDiskTargetBanner(disks[static_cast<size_t>(selected)]);
        std::wstring effectiveBcdTarget = bcd::BcdManager::instance().getStoreDescription();
        if (effectiveBcdTarget.empty()) {
            effectiveBcdTarget = bcdTarget;
        }
        drawScreenFrame(envBadge, effectiveBcdTarget,
                        L"Drive Partitioning & UEFI Boot Setup (Press [H] Help for commands)",
                        L"", true, mainTargetBanner);

        // Partition top half for physical disks, bottom half for selected disk partition details
        int diskListStart = 6;
        int gap = (h >= 16) ? 1 : 0;
        int detailRows = (!disks.empty() && h >= 21) ? 5 : ((!disks.empty() && h >= 18) ? 2 : 0);
        int availMain = (std::max)(2, h - 1 - diskListStart);
        int maxDiskBudget = (std::max)(1, availMain - gap - 3 - detailRows);
        int maxDiskRows = (std::min)(6, (std::min)(maxDiskBudget, (std::max)(1, h / 3)));

        if (selected >= scrollOffset + maxDiskRows) {
            scrollOffset = selected - maxDiskRows + 1;
        } else if (selected < scrollOffset) {
            scrollOffset = selected;
        }
        int maxDiskOff = (std::max)(0, static_cast<int>(disks.size()) - maxDiskRows);
        scrollOffset = std::clamp<int>(scrollOffset, 0, maxDiskOff);

        // Table header for Disks (width-responsive so rows never wrap on narrow/large-font windows)
        int dRowBudget = (std::max)(4, w - 6);
        int dContentBudget = (std::max)(1, dRowBudget - 2);
        int busCol = (dRowBudget >= 56) ? 9 : ((dRowBudget >= 34) ? 6 : ((dRowBudget >= 18) ? 5 : 0));
        int capCol = (dRowBudget >= 56) ? 10 : ((dRowBudget >= 34) ? 7 : ((dRowBudget >= 18) ? 5 : 0));
        int styCol = (dRowBudget >= 56) ? 11 : ((dRowBudget >= 34) ? 6 : 0);
        int stCol  = (dRowBudget >= 56) ? 14 : ((dRowBudget >= 34) ? 6 : 0);
        int modelCol = (dContentBudget >= busCol + capCol + styCol + stCol + 3)
                       ? (std::min)(33, dContentBudget - busCol - capCol - styCol - stCol)
                       : dContentBudget;
        int stBudget = (std::max)(0, dContentBudget - modelCol - busCol - capCol - styCol);

        moveCursor(5, 4);
        setColor(Color::CYAN);
        auto colHdr = [](const std::wstring& title, int width) {
            int used = 0;
            std::wstring s = clipToDisplayCells(title, (std::max)(1, width - 1), &used);
            if (used < width) s.append(static_cast<size_t>(width - used), L' ');
            return s;
        };
        std::wstring dHdr = L"  " + colHdr(L"Disk / Model", modelCol);
        if (busCol > 0) dHdr += colHdr(L"Bus", busCol);
        if (capCol > 0) dHdr += colHdr(L"Capacity", capCol);
        if (styCol > 0) dHdr += colHdr(L"Style", styCol);
        if (stBudget >= 2) dHdr += L"Status";
        writePadded(dHdr, dRowBudget);
        resetColor();

        if (disks.empty()) {
            moveCursor(diskListStart, 4);
            setColor(Color::YELLOW);
            writePadded(L"  No physical disks detected. Press [F5] to refresh.", dRowBudget, Color::YELLOW);
            resetColor();
        } else {
            for (int i = 0; i < maxDiskRows; ++i) {
                int diskIdx = scrollOffset + i;
                moveCursor(diskListStart + i, 4);
                if (diskIdx < static_cast<int>(disks.size())) {
                    const auto& d = disks[static_cast<size_t>(diskIdx)];

                    if (diskIdx == selected) {
                        setColor(Color::CYAN);
                        writeConsole(L"> ");
                    } else {
                        writeConsole(L"  ");
                    }

                    // Disk Number + Model
                    std::wstring dName = L"Disk " + std::to_wstring(d.diskNumber) + L": " + d.model;
                    writePadded(dName, modelCol, (diskIdx == selected) ? Color::BRIGHT_WHITE : Color::WHITE);

                    // Bus Type
                    if (busCol > 0) {
                        writePadded(L"[" + d.getBusTypeString() + L"]", busCol, d.busType == disk::BusType::NVME ? Color::GREEN : Color::DEFAULT);
                    }

                    // Size
                    if (capCol > 0) {
                        writePadded(d.getFormattedSize(), capCol, Color::WHITE);
                    }

                    // Partition Style
                    if (styCol > 0) {
                        writePadded(L"[" + d.getPartStyleString() + L"]", styCol, d.partStyle == disk::PartitionStyle::GPT ? Color::GREEN : Color::YELLOW);
                    }

                    // Status Badge clipped cleanly within remaining columns
                    if (stBudget > 0) {
                        if (d.isWinPeBootMedia) {
                            writePadded(L"[WINPE MEDIA]", stBudget, Color::RED);
                        } else if (d.isDynamicDisk) {
                            writePadded(L"[DYNAMIC LDM]", stBudget, Color::RED);
                        } else if (d.isOffline) {
                            writePadded(L"[OFFLINE]", stBudget, Color::YELLOW);
                        } else if (d.isSystemOrBoot) {
                            writePadded(L"[SYSTEM DRIVE]", stBudget, Color::YELLOW);
                        } else {
                            writePadded(L"[Ready]", stBudget, Color::GREEN);
                        }
                    }
                } else {
                    clearLine(diskListStart + i);
                }
            }
        }

        // Partition Details Panel for selected disk (with proportional visual layout bar)
        int dividerRow = diskListStart + maxDiskRows + gap;
        const disk::PhysicalDiskInfo* selDiskPtr = disks.empty() ? nullptr : &disks[static_cast<size_t>(selected)];
        if (dividerRow < h - 1) {
            moveCursor(dividerRow, 2);
            setColor(Color::CYAN);
            const wchar_t divChar = isAmbiguousWidthTwo() ? L'-' : L'\x2500';
            std::wstring divTitle = std::wstring(2, divChar) + L" Partition Layout for Disk " +
                                    (selDiskPtr ? std::to_wstring(selDiskPtr->diskNumber) + L" (" + selDiskPtr->model + L")" : L"") +
                                    L" ";
            int maxDivW = (std::max)(4, w - 4);
            if (measureDisplayCells(divTitle) > maxDivW) {
                divTitle = clipToDisplayCells(divTitle, (std::max)(1, maxDivW - 4)) + L"... ";
            }
            int fillLen = (std::max)(0, maxDivW - measureDisplayCells(divTitle));
            writeConsole(divTitle + std::wstring(static_cast<size_t>(fillLen), divChar));
            resetColor();
        }

        int visualBarRow = dividerRow + 1;
        bool showVisualBar = (selDiskPtr != nullptr && h >= 20 && visualBarRow + 3 < h - 1);
        if (showVisualBar) {
            drawVisualDiskLayoutBar(visualBarRow, 4, (std::max)(8, w - 8), *selDiskPtr);
        }

        int partStartRow = showVisualBar ? (visualBarRow + 2) : (dividerRow + 2);
        int maxPartRows = (h - 1) - partStartRow - detailRows;

        if (selDiskPtr != nullptr && maxPartRows > 0) {
            const auto& selDisk = *selDiskPtr;
            if (selDisk.partitions.empty()) {
                drawWrappedText(partStartRow, 6, (std::max)(3, w - 8), maxPartRows,
                                L"(No partitions found on this disk - Ready for GPT+UEFI Provisioning)",
                                Color::YELLOW);
            } else {
                int pRowBudget = (std::max)(4, w - 6);
                int numCol  = (pRowBudget >= 58) ? 10 : ((pRowBudget >= 44) ? 8 : ((pRowBudget >= 26) ? 5 : ((pRowBudget >= 14) ? 4 : pRowBudget)));
                int typeCol = (pRowBudget >= 58) ? 19 : ((pRowBudget >= 44) ? 14 : ((pRowBudget >= 26) ? 9 : ((pRowBudget >= 14) ? 6 : 0)));
                int sizeCol = (pRowBudget >= 58) ? 11 : ((pRowBudget >= 44) ? 10 : ((pRowBudget >= 26) ? 7 : ((pRowBudget >= 14) ? 5 : 0)));
                int ltrCol  = (pRowBudget >= 58) ? 8  : ((pRowBudget >= 44) ? 6  : ((pRowBudget >= 26) ? 4 : 0));
                int devBudget = (std::max)(0, pRowBudget - numCol - typeCol - sizeCol - ltrCol);

                moveCursor(partStartRow - 1, 4);
                setColor(Color::CYAN);
                std::wstring pHdr = colHdr((numCol >= 10 ? L"  Part #" : (numCol >= 5 ? L"  Part" : L"  #")), numCol);
                if (typeCol > 0) pHdr += colHdr(L"Role / FS", typeCol);
                if (sizeCol > 0) pHdr += colHdr(L"Size", sizeCol);
                if (ltrCol > 0)  pHdr += colHdr((ltrCol >= 8 ? L"Letter" : L"Ltr"), ltrCol);
                if (devBudget >= 2) pHdr += (devBudget >= 14 ? L"Volume Device Path" : (devBudget >= 3 ? L"Vol" : L"V"));
                writePadded(pHdr, pRowBudget);
                resetColor();

                int totalParts = static_cast<int>(selDisk.partitions.size());
                bool hasPartOverflow = (totalParts > maxPartRows);
                int showParts = hasPartOverflow ? (std::max)(0, maxPartRows - 1) : totalParts;

                for (int p = 0; p < showParts; ++p) {
                    const auto& part = selDisk.partitions[static_cast<size_t>(p)];
                    moveCursor(partStartRow + p, 4);

                    std::wstring pNum = L"  " + std::wstring(numCol >= 10 ? L"Part " : L"P") + std::to_wstring(part.partitionNumber);
                    writePadded(pNum, numCol, Color::WHITE);

                    if (typeCol > 0) {
                        Color typeColClr = Color::WHITE;
                        std::wstring pType = buildPartitionTypeDisplay(selDisk, part, typeCol, typeColClr);
                        writePadded(pType, typeCol, typeColClr);
                    }

                    if (sizeCol > 0) {
                        writePadded(core::formatBytes(part.partitionLength), sizeCol, Color::WHITE);
                    }

                    if (ltrCol > 0) {
                        std::wstring ltrStr = part.currentDriveLetter ? (std::wstring(1, part.currentDriveLetter) + L":") : L"---";
                        writePadded(ltrStr, ltrCol, part.currentDriveLetter ? Color::GREEN : Color::DEFAULT);
                    }

                    if (devBudget > 0) {
                        std::wstring devPath = part.volumeDevicePath.empty() ? L"---" : part.volumeDevicePath;
                        writePadded(devPath, devBudget, Color::WHITE);
                    }
                }
                if (hasPartOverflow && maxPartRows > 0) {
                    int hidden = totalParts - showParts;
                    moveCursor(partStartRow + showParts, 6);
                    writePadded(L"... +" + std::to_wstring(hidden) + L" more partition(s)", (std::max)(3, w - 8), Color::YELLOW);
                }
            }
            if (detailRows > 0 && partStartRow + maxPartRows <= h - 1 - detailRows) {
                int infoRow = partStartRow + maxPartRows;
                if (detailRows >= 5 && h - infoRow - 1 >= 5) {
                    std::wstring dDesc = L"Disk " + std::to_wstring(selDisk.diskNumber) + L": " + selDisk.model +
                                         L"  |  Connection: " + selDisk.getBusTypeString() +
                                         L"  |  Table: " + selDisk.getPartStyleString() +
                                         L"  |  Size: " + selDisk.getFormattedSize();
                    std::wstring dEff = selDisk.isSystemOrBoot
                        ? L"Protected System Drive: full-disk [P] is blocked. Non-destructive [S] Repair EFI and [C] Partition Mgr remain safe."
                        : L"Non-System Drive: Safe ([S] Repair EFI, [C] Custom Partitions) | Wipe ([P] Entire Disk, [R] Clean EFI).";
                    drawActionInfoPanel(infoRow, w, h - infoRow - 1,
                                        L"Drive Details: Disk " + std::to_wstring(selDisk.diskNumber),
                                        dDesc, dEff,
                                        selDisk.isSystemOrBoot ? Color::YELLOW : Color::GREEN);
                } else {
                    std::wstring diskSummary = L"Selected: Disk " + std::to_wstring(selDisk.diskNumber) + L" - " + selDisk.model +
                                               L" [" + selDisk.getBusTypeString() + L", " + selDisk.getPartStyleString() + L"]";
                    drawWrappedText(infoRow, 4, (std::max)(3, w - 8), detailRows, diskSummary, Color::CYAN, 10);
                }
            }
        }

        drawFooterTiers(h - 1, w, {
            L" Safe: [S] Repair EFI  [C] Partition Mgr  |  Wipe: [P] Entire Disk  [R] Rebuild EFI  |  [H] Help  [F5] Refresh  [Esc] Back",
            L" Safe: [S] Repair [C] Part Mgr | Wipe: [P] Disk [R] EFI | [H]elp [F5] [+/-] [Esc]",
            L" [S] Repair [C] Part [P] Wipe [R] Rebuild [H]elp [F5] [Esc]"
        });

        auto ev = readKey();
        auto showDiskHelp = [&]() {
            std::vector<HelpEntry> diskHelp = {
                {
                    L"[S] Setup / Repair EFI Boot Files (NON-DESTRUCTIVE)",
                    L"Copies fresh Windows UEFI boot files onto an existing or cross-disk ESP (or creates a missing ESP in free space) while preserving GRUB/systemd-boot/rEFInd and existing BCD entries.",
                    L"NON-DESTRUCTIVE: leaves Linux, data partitions, and third-party EFI bootloaders intact.",
                    Color::GREEN, Color::GREEN
                },
                {
                    L"[C] Custom Partition Manager (NON-DESTRUCTIVE / DUAL-BOOT SAFE)",
                    L"Manages individual partitions without wiping the disk: [N] Create in gap, [S] Shrink, [E] Extend, [L] Drive Letter, [F] Format/Convert Role, [X] Delete, and [H] Help.",
                    L"Safe for dual-boot Windows + Linux setups; 5-layer protections block active OS/pagefile/VHDX partitions.",
                    Color::CYAN, Color::GREEN
                },
                {
                    L"[R] Wipe & Rebuild EFI Boot Partition (FORMATS ESP ONLY)",
                    L"Clean-formats ONLY the selected EFI System Partition as FAT32, scans Windows + BitLocker/VHDX installs, and rebuilds BCD from scratch (lists third-party EFI bootloaders before confirming).",
                    L"DESTRUCTIVE TO ESP: erases all bootloaders on that ESP (including GRUB/rEFInd), while keeping OS and data partitions intact.",
                    Color::YELLOW, Color::YELLOW
                },
                {
                    L"[P] Prepare Blank Drive (ERASES ENTIRE DISK)",
                    L"Runs clean + GPT + 3-partition UEFI layout (500 MB EFI + 16 MB MSR + NTFS Data with \\vhd\\ folder).",
                    L"HIGHLY DESTRUCTIVE: permanently erases EVERY partition on the selected drive (blocked on active System drives).",
                    Color::RED, Color::RED
                },
                {
                    L"[F5] Refresh Drives & Partitions",
                    L"Rescans attached internal, USB, and NVMe drives, partition layouts, and RAW filesystem signatures.",
                    L"No changes made (read-only drive scan).",
                    Color::CYAN, Color::GREEN
                }
            };
            showHelpModal(L"Drive Partitioning & UEFI Boot Setup - Help", diskHelp);
        };
        switch (ev.key) {
        case Key::UP: case Key::CHAR_K:
            if (!disks.empty()) selected = (selected - 1 + static_cast<int>(disks.size())) % static_cast<int>(disks.size());
            break;
        case Key::DOWN: case Key::CHAR_J:
            if (!disks.empty()) selected = (selected + 1) % static_cast<int>(disks.size());
            break;
        case Key::HOME:
            if (!disks.empty()) selected = 0;
            break;
        case Key::END:
            if (!disks.empty()) selected = static_cast<int>(disks.size()) - 1;
            break;
        case Key::PAGE_UP:
            if (!disks.empty()) selected = (std::max)(0, selected - 5);
            break;
        case Key::PAGE_DOWN:
            if (!disks.empty()) selected = (std::min)(static_cast<int>(disks.size()) - 1, selected + 5);
            break;
        case Key::ESCAPE: case Key::CHAR_Q:
            inDisk = false;
            break;
        case Key::F5: {
            uint32_t prevNum = disks.empty() ? 0 : disks[static_cast<size_t>(selected)].diskNumber;
            disks = disk::enumerateDisks();
            int idx = findDiskIndexByNumber(disks, prevNum);
            selected = (idx >= 0) ? idx : 0;
            break;
        }
        case Key::CHAR_H:
            showDiskHelp();
            break;
        case Key::CHAR_R: {
            ev.ch = L'r';
            [[fallthrough]];
        }
        case Key::ZOOM_IN:
        case Key::ZOOM_OUT:
        case Key::OTHER:
            if (handleFontResizeKey(ev)) {
                break;
            }
            if (ev.ch == L'?') {
                showDiskHelp();
            } else if (ev.ch == L'c' || ev.ch == L'C') {
                if (disks.empty()) break;
                uint32_t targetDiskNum = disks[static_cast<size_t>(selected)].diskNumber;
                runCustomPartitionManager(targetDiskNum, envBadge, bcd::BcdManager::instance().getStoreDescription());
                disks = disk::enumerateDisks();
                int idx = findDiskIndexByNumber(disks, targetDiskNum);
                selected = (idx >= 0) ? idx : 0;
            } else if (ev.ch == L'p' || ev.ch == L'P') {
                if (disks.empty()) break;
                const auto& d = disks[static_cast<size_t>(selected)];

                // 1. Protect System/Boot, active pagefiles, mounted VHDX/ISO hosts, and vhdbootmgr.exe disk
                std::vector<uint32_t> exeBlockedDisks;
                {
                    std::wstring exeDir = core::getExecutableDirectory();
                    if (!exeDir.empty()) {
                        exeBlockedDisks = disk::getPhysicalDiskNumbersForPath(exeDir);
                    }
                }
                const disk::BareMetalTargetIdentity expectedId{ d.diskNumber, d.sizeBytes, d.model, d.serialNumber };
                auto targetVal = disk::inspectBareMetalTargetDisk(d, exeBlockedDisks);
                if (!targetVal.allowed) {
                    showModalMessage(L"Action Blocked",
                                     L"Cannot erase & prepare Disk " + std::to_wstring(d.diskNumber) + L"!\n\n" +
                                     targetVal.blockReason +
                                     L"\n\nWiping this disk is blocked for safety.",
                                     Color::RED);
                    break;
                }

                auto nextInputRow = [&](int fallbackRow) -> int {
                    int curY = getCursorRow(fallbackRow - 2);
                    int r = std::clamp<int>(curY + 2, 5, (std::max)(5, h - 4));
                    clearArea(r, h - 2);
                    return r;
                };

                drawScreenFrame(envBadge, bcd::BcdManager::instance().getStoreDescription(),
                                L"WARNING: ERASE ENTIRE DRIVE & PREPARE FOR UEFI BOOT",
                                L" Type WIPE DISK confirmation or press [Esc] to cancel",
                                false, formatDiskTargetBanner(d));

                int curRow = 6;
                if ((h - 1) - curRow > 0) {
                    curRow += drawWrappedText(curRow, 4, (std::max)(3, w - 6), (std::min)(3, (h - 1) - curRow),
                                              L"Selected Drive: Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model +
                                              L", " + d.getFormattedSize() + L", " + d.getBusTypeString() + L")",
                                              Color::RED);
                }
                if ((h - 1) - curRow > 0) {
                    curRow += drawWrappedText(curRow, 4, (std::max)(3, w - 6), (std::min)(3, (h - 1) - curRow),
                                              L"Warning: Permanently deletes ALL files & partitions on this drive, creates a 500 MB EFI Boot partition + NTFS \\vhd\\ partition, and hides the boot partition.",
                                              Color::YELLOW);
                }

                curRow = std::clamp<int>(curRow + 1, 5, (std::max)(5, h - 4));
                clearArea(curRow, h - 2);
                moveCursor(curRow, 4);
                bool cancelled = false;
                std::wstring reqText = L"To proceed, type exactly 'WIPE DISK " + std::to_wstring(d.diskNumber) + L"': ";
                std::wstring confirmInput = inputString(reqText, 256, L"", &cancelled);

                std::wstring expected = L"WIPE DISK " + std::to_wstring(d.diskNumber);
                if (!cancelled && confirmInput == expected) {
                    curRow = nextInputRow(curRow + 2);
                    moveCursor(curRow, 4);
                    std::wstring label = inputString(L"Enter volume label for NTFS VHD partition (default VHD_OS): ", 32, L"VHD_OS", &cancelled);
                    if (cancelled) {
                        showModalMessage(L"Cancelled", L"Provisioning cancelled. Disk untouched.", Color::YELLOW);
                        break;
                    }
                    label = disk::sanitizeVolumeLabel(label, L"VHD_OS");
                    if (!core::isAnsiCodepageRepresentable(label)) {
                        showModalMessage(L"Invalid Characters",
                                         L"Volume label '" + label + L"' contains characters not representable in system codepage.\nDisk untouched.",
                                         Color::YELLOW);
                        break;
                    }

                    curRow = nextInputRow(curRow + 2);
                    moveCursor(curRow, 4);
                    writePadded(L"Provisioning GPT + ESP + MSR + NTFS layout with diskpart...", (std::max)(3, w - 6), Color::YELLOW);

                    std::wstring espDrv, dataDrv, provErr;
                    bcd::BcdManager::instance().notifyEspDiskModified(d.diskNumber);
                    if (disk::provisionGptUefiDisk(d.diskNumber, label, espDrv, dataDrv, &provErr, &expectedId)) {
                        wchar_t espLetter = espDrv.empty() ? 0 : espDrv[0];
                        disk::EspMountGuard espGuard;
                        espGuard.adopt(espLetter, espLetter != 0);

                        int efiMsgRow = (std::min)(curRow + 1, (std::max)(5, h - 2));
                        clearLine(efiMsgRow);
                        moveCursor(efiMsgRow, 4);
                        writePadded(L"Initializing clean Windows EFI bootloader (0 OS boot entries)...", (std::max)(3, w - 6), Color::YELLOW);

                        disk::UefiBootSource uefiSrc;
                        std::wstring efiErr;
                        bool efiOk = false;
                        if (!disk::acquireUefiBootSourceDir(uefiSrc) || uefiSrc.winDir.empty()) {
                            efiErr = L"No local Windows installation with \\Boot\\EFI\\bootmgfw.efi was found.";
                        } else if (espLetter == 0) {
                            efiErr = L"ESP drive letter was not assigned after partitioning.";
                        } else {
                            efiOk = disk::initializeCleanWindowsEfi(uefiSrc.winDir, espLetter, &efiErr);
                        }
                        uefiSrc.mountGuard.unmount();

                        // Always unmount and hide ESP partition when provisioning finishes
                        espGuard.unmount();

                        if (efiOk) {
                            showModalMessage(L"Drive Ready",
                                             L"Disk " + std::to_wstring(d.diskNumber) + L" is partitioned and ready for UEFI booting!\n\n"
                                             L"Created Layout : Part 1 EFI Boot (500 MB) + Part 2 Windows Reserved (16 MB) + Part 3 Data (" + dataDrv + L"\\vhd\\)\n"
                                             L"Boot Files     : Clean Windows Boot Manager installed\n"
                                             L"Boot Entries   : 0 OS entries (empty menu ready for your installations)\n"
                                             L"Drive Hiding   : Temporary boot letter (" + espDrv + L") cleanly hidden.\n\n"
                                             L"Next Step: Install Windows with [2] Install Windows from ISO, or add boot entries with [4] Boot Menu.",
                                             Color::GREEN);
                        } else {
                            showModalMessage(L"Partitioned With Boot Notice",
                                             L"Partitions created cleanly (Data drive: " + dataDrv + L") and temporary letter (" + espDrv + L") hidden.\n\n"
                                             L"However, copying UEFI boot files did not finish:\n" + efiErr + L"\n\n"
                                             L"Use [S] Setup Boot Files or [R] Repair Boot later once a Windows source is available.",
                                             Color::YELLOW);
                        }
                    } else {
                        showModalMessage(L"Error",
                                         provErr.empty()
                                             ? L"Provisioning failed. See vhdbootmgr.log."
                                             : (L"Provisioning failed:\n" + provErr),
                                         Color::RED);
                    }
                    uint32_t prevNum = d.diskNumber;
                    disks = disk::enumerateDisks();
                    int idx = findDiskIndexByNumber(disks, prevNum);
                    selected = (idx >= 0) ? idx : 0;
                } else {
                    showModalMessage(L"Cancelled", L"Confirmation mismatch or cancelled. Disk untouched.", Color::YELLOW);
                }
            } else if (ev.ch == L'r' || ev.ch == L'R') {
                if (disks.empty()) break;
                uint32_t targetDiskNum = disks[static_cast<size_t>(selected)].diskNumber;
                // Release any open External EFI store handle on this disk BEFORE enumerating/mounting its ESP
                bcd::BcdManager::instance().notifyEspDiskModified(targetDiskNum);
                disks = disk::enumerateDisks();
                int foundIdx = findDiskIndexByNumber(disks, targetDiskNum);
                if (disks.empty() || foundIdx < 0) {
                    selected = 0;
                    showModalMessage(L"Drive Not Found",
                                     L"Disk " + std::to_wstring(targetDiskNum) + L" is no longer present. Please refresh and try again.",
                                     Color::YELLOW);
                    break;
                }
                selected = foundIdx;
                disk::PhysicalDiskInfo d = disks[static_cast<size_t>(selected)];
                if (d.isDynamicDisk) {
                    showModalMessage(L"Dynamic Disk Not Supported",
                                     L"Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model +
                                     L") is a Windows Dynamic Disk (LDM).\n\n"
                                     L"Clean Wipe & Rebuild EFI is blocked on Dynamic Disks.",
                                     Color::RED);
                    break;
                }
                if (d.isOffline) {
                    if (confirmAction(L"Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model +
                                      L") is currently Offline (e.g. WinPE SAN Policy = OfflineAll).\n\n"
                                      L"Bring Disk " + std::to_wstring(d.diskNumber) + L" online before rebuilding EFI?")) {
                        std::wstring onErr;
                        if (disk::onlinePhysicalDisk(d.diskNumber, &onErr)) {
                            disks = disk::enumerateDisks();
                            int idx = findDiskIndexByNumber(disks, targetDiskNum);
                            if (idx >= 0) {
                                selected = idx;
                                d = disks[static_cast<size_t>(selected)];
                            }
                        } else {
                            showModalMessage(L"Online Disk Failed", onErr.empty() ? L"Could not bring disk online." : onErr, Color::RED);
                            break;
                        }
                    } else {
                        break;
                    }
                }

                // 1. Locate ESP on selected disk, cross-disk GPT drives, or create missing ESP
                if (sysInfo.isWinPE &&
                    offerOnlineOtherOfflineDisks(L"Bring Offline disks online so their boot partitions and Windows/VHDX drives are visible?")) {
                    disks = disk::enumerateDisks();
                    int idx = findDiskIndexByNumber(disks, targetDiskNum);
                    if (idx >= 0) {
                        selected = idx;
                        d = disks[static_cast<size_t>(selected)];
                    }
                }

                disk::EspVolumeInfo targetEsp;
                if (!selectOrCreateTargetEsp(d, envBadge, bcd::BcdManager::instance().getStoreDescription(), targetEsp)) {
                    disks = disk::enumerateDisks();
                    int idx = findDiskIndexByNumber(disks, targetDiskNum);
                    selected = (idx >= 0) ? idx : 0;
                    break;
                }
                {
                    auto freshDisks = disk::enumerateDisks();
                    int espDiskIdx = findDiskIndexByNumber(freshDisks, targetEsp.diskNumber);
                    if (espDiskIdx >= 0 && freshDisks[static_cast<size_t>(espDiskIdx)].isWinPeBootMedia) {
                        showModalMessage(L"Blocked — WinPE Boot Media",
                                         L"Disk " + std::to_wstring(targetEsp.diskNumber) +
                                         L" hosts the active WinPE boot media.\n"
                                         L"Clean-wiping its EFI System Partition is blocked for safety.",
                                         Color::RED);
                        disks = std::move(freshDisks);
                        int idx = findDiskIndexByNumber(disks, targetDiskNum);
                        selected = (idx >= 0) ? idx : 0;
                        break;
                    }
                }
                bcd::BcdManager::instance().notifyEspDiskModified(targetEsp.diskNumber);

                const std::wstring espBanner = formatEspTargetBanner(targetEsp);

                // 2. Full Windows warning if active system disk
                if (targetEsp.isSystemBootDisk && !sysInfo.isWinPE) {
                    if (!confirmAction(L"Advisory: Disk " + std::to_wstring(targetEsp.diskNumber) + L" (" + targetEsp.diskModel +
                                       L"), Part " + std::to_wstring(targetEsp.partitionNumber) +
                                       L" is the active System/Boot disk in Full Windows.\n"
                                       L"Windows locks the live ESP BCD hive during normal boot, so formatting may\n"
                                       L"abort safely and require running Recovery from WinPE. Proceed?")) {
                        break;
                    }
                }

                // 3. Scan for Windows installations (offering BitLocker unlock if locked volumes exist)
                auto hasLockedBitLockerVolumes = [&]() -> bool {
                    for (const auto& dk : disk::enumerateDisks()) {
                        for (const auto& pt : dk.partitions) {
                            if (pt.fsSig == core::FilesystemSignature::BITLOCKER) return true;
                        }
                    }
                    return false;
                };

                offerOnlineOtherOfflineDisks(L"Bring Offline disks online before scanning for Windows & VHDX installations?");

                drawScreenFrame(envBadge, bcd::BcdManager::instance().getStoreDescription(),
                                L"Ultimate Recovery: Clean Wipe & Rebuild EFI Bootloader",
                                L" Scanning Windows installations & bootable VHDXs...",
                                false, espBanner);
                moveCursor(6, 4);
                writePadded(L"Scanning system for installed Windows operating systems...", (std::max)(3, w - 6), Color::CYAN);

                auto winInstalls = disk::scanForWindowsInstallations();
                bool anyFullWindows = std::any_of(winInstalls.begin(), winInstalls.end(),
                                                  [](const disk::DiscoveredWindowsInstall& inst) { return !inst.isWinPE; });
                if (!anyFullWindows && hasLockedBitLockerVolumes()) {
                    if (!disk::isManageBdeAvailable()) {
                        showModalMessage(L"Locked BitLocker Detected (No manage-bde)",
                                         L"One or more BitLocker-locked volumes were detected, but manage-bde.exe is not present in this stripped WinPE image.\n"
                                         L"Continuing scan with unlocked volumes only.",
                                         Color::YELLOW);
                    } else if (confirmAction(L"Target ESP: Disk " + std::to_wstring(targetEsp.diskNumber) + L" (" + targetEsp.diskModel +
                                             L"), Part " + std::to_wstring(targetEsp.partitionNumber) +
                                             L"\n\nNo unlocked full Windows OS was found, but one or more BitLocker-locked volumes were detected.\n\n"
                                             L"Unlock a BitLocker partition with a 48-digit recovery password now?",
                                             L"Unlock BitLocker", L"Continue Scan")) {
                        if (promptBitLockerUnlockInteractive(envBadge, bcd::BcdManager::instance().getStoreDescription())) {
                            winInstalls = disk::scanForWindowsInstallations();
                            anyFullWindows = std::any_of(winInstalls.begin(), winInstalls.end(),
                                                         [](const disk::DiscoveredWindowsInstall& inst) { return !inst.isWinPE; });
                        }
                    }
                }

                if (winInstalls.empty()) {
                    showModalMessage(L"No Windows Installation Found",
                                     L"Could not find any Windows OS with System32\\ntoskrnl.exe on any drive.\n"
                                     L"Cannot rebuild EFI bootloader without a source Windows directory.\n\n"
                                     L"Operation aborted for safety.",
                                     Color::RED);
                    break;
                }

                if (!anyFullWindows) {
                    if (!confirmAction(L"Target ESP: Disk " + std::to_wstring(targetEsp.diskNumber) + L" (" + targetEsp.diskModel +
                                       L"), Part " + std::to_wstring(targetEsp.partitionNumber) +
                                       L"\n\nNotice: Only WinPE was detected (no offline full Windows OS).\n"
                                       L"WinPE will ONLY be used as a read-only template source for \\EFI\\Microsoft\\Boot\\ files\n"
                                       L"(it will NEVER be added as an unbootable WinPE entry in BCD).\n\n"
                                       L"Continue using WinPE UEFI boot file templates?")) {
                        break;
                    }
                }

                // 4. Scan for bootable VHD/VHDX images (filtering out RO base images that have children)
                moveCursor(6, 4);
                writePadded(L"Scanning for bootable VHD/VHDX images on all drives...", (std::max)(3, w - 6), Color::CYAN);

                auto rawVhdFiles = disk::scanForBootableVhdxFiles();
                std::vector<std::wstring> vhdFiles;
                int skippedReadOnlyParents = 0;

                auto filterBootableVhds = [&]() {
                    vhdFiles.clear();
                    skippedReadOnlyParents = 0;
                    auto& vMgr = vhdx::VhdxManager::instance();
                    auto treeRoots = vMgr.scanAndBuildTree();
                    std::vector<std::shared_ptr<vhdx::VhdxNode>> flatVhds;
                    vMgr.flattenNodes(treeRoots, flatVhds);

                    for (const auto& rel : rawVhdFiles) {
                        bool hasLockedParent = false;
                        bool hasWritableNonParent = false;
                        for (const auto& n : flatVhds) {
                            std::wstring nRel = disk::normalizeLocateVhdPath(n->fullPath);
                            if (_wcsicmp(nRel.c_str(), rel.c_str()) == 0) {
                                if (n->isReadOnly && !n->children.empty()) {
                                    hasLockedParent = true;
                                } else {
                                    hasWritableNonParent = true;
                                }
                            }
                        }
                        if (hasLockedParent && !hasWritableNonParent) {
                            skippedReadOnlyParents++;
                        } else {
                            vhdFiles.push_back(rel);
                        }
                    }
                };
                filterBootableVhds();

                // Resolve off-target read-only UEFI boot template source (never use target ESP disk itself)
                disk::UefiBootSource uefiTmplSource;
                disk::acquireUefiBootSourceDir(uefiTmplSource, targetEsp.diskNumber);
                std::wstring uefiTemplateDir = uefiTmplSource.winDir;
                if (uefiTemplateDir.empty()) {
                    showModalMessage(L"No UEFI Boot Templates Found",
                                     L"No local Windows or WinPE folder containing \\Boot\\EFI\\bootmgfw.efi was found.\n"
                                     L"Cannot populate fresh Windows UEFI startup files.",
                                     Color::RED);
                    break;
                }

                // Interactive Boot Entries Checklist: user explicitly controls which OSes / VHDXs are added to rebuilt BCD
                struct RebuildCandidate {
                    bool isVhdx = false;
                    bool checked = false;
                    bool isCurrentRunning = false;
                    bool isSameDiskAsEsp = false;
                    disk::DiscoveredWindowsInstall winInstall;
                    std::wstring relVhdPath;
                };
                std::vector<RebuildCandidate> candidates;
                auto buildCandidates = [&]() {
                    candidates.clear();
                    for (const auto& inst : winInstalls) {
                        if (inst.isWinPE) continue; // WinPE RAMDisk is only an EFI file template source, never a boot entry
                        RebuildCandidate c;
                        c.isVhdx = false;
                        c.isCurrentRunning = inst.isCurrentRunning;
                        c.isSameDiskAsEsp = (inst.diskNumber == targetEsp.diskNumber);
                        // Pre-check ONLY Windows partitions on the SAME disk as the target ESP;
                        // never auto-add active running host Windows when rebuilding another drive's ESP!
                        c.checked = c.isSameDiskAsEsp;
                        c.winInstall = inst;
                        candidates.push_back(std::move(c));
                    }
                    for (const auto& rel : vhdFiles) {
                        RebuildCandidate c;
                        c.isVhdx = true;
                        c.checked = false; // User explicitly toggles desired VHDX entries
                        c.relVhdPath = rel;
                        candidates.push_back(std::move(c));
                    }
                };
                buildCandidates();

                bool hasBlVols = hasLockedBitLockerVolumes();
                bool checklistDone = false;
                bool checklistCancelled = false;
                int cSel = 0;
                int cScroll = 0;

                while (!checklistDone && !checklistCancelled) {
                    w = getConsoleWidth();
                    h = getConsoleHeight();
                    drawScreenFrame(envBadge, bcd::BcdManager::instance().getStoreDescription(),
                                    L"Select Boot Entries for Rebuilt EFI (Disk " + std::to_wstring(targetEsp.diskNumber) +
                                    L", Part " + std::to_wstring(targetEsp.partitionNumber) + L")",
                                    L"", true, espBanner);

                    int curRow = 6;
                    moveCursor(curRow++, 4);
                    writePadded(L"[0] Start Empty (Clean Windows Boot Manager — 0 OS Boot Entries, press 0)",
                                (std::max)(4, w - 8), Color::YELLOW);
                    moveCursor(curRow++, 4);
                    writePadded(L"UEFI File Source (read-only template copy): " + uefiTemplateDir,
                                (std::max)(4, w - 8), Color::CYAN);
                    if (skippedReadOnlyParents > 0 && curRow < h - 7) {
                        moveCursor(curRow++, 4);
                        writePadded(L"(Filtered out " + std::to_wstring(skippedReadOnlyParents) +
                                    L" Read-Only parent baseline VHDX from candidates)",
                                    (std::max)(4, w - 8), Color::DEFAULT);
                    }
                    ++curRow;

                    const int infoH = (h >= 19) ? 5 : 0;
                    const int maxRows = (std::max)(1, h - curRow - 2 - infoH);
                    if (candidates.empty()) {
                        moveCursor(curRow, 4);
                        writePadded(L"(No offline Windows OS or VHDX candidates found — will create clean 0-entry Boot Manager)",
                                    (std::max)(4, w - 8), Color::YELLOW);
                    } else {
                        cSel = std::clamp<int>(cSel, 0, static_cast<int>(candidates.size()) - 1);
                        if (cSel < cScroll) cScroll = cSel;
                        if (cSel >= cScroll + maxRows) cScroll = cSel - maxRows + 1;
                        if (cScroll < 0) cScroll = 0;
                        int endC = (std::min)(static_cast<int>(candidates.size()), cScroll + maxRows);
                        for (int i = cScroll; i < endC; ++i) {
                            const auto& c = candidates[static_cast<size_t>(i)];
                            moveCursor(curRow + (i - cScroll), 4);
                            if (i == cSel) {
                                setColor(Color::CYAN);
                                writeConsole(L"> ");
                            } else {
                                writeConsole(L"  ");
                            }
                            std::wstring box = c.checked ? L"[X] " : L"[ ] ";
                            Color boxClr = c.checked ? Color::GREEN : Color::DEFAULT;
                            writePadded(box, 4, boxClr);
                            std::wstring text = c.isVhdx
                                ? (L"VHDX [locate]: " + c.relVhdPath)
                                : c.winInstall.formatRichDisplay();
                            std::wstring tag = c.isVhdx
                                ? L"[VHDX]"
                                : (c.isSameDiskAsEsp ? L"[Same Disk]" : (c.isCurrentRunning ? L"[Active Host]" : L"[Other Disk]"));
                            int budget = (std::max)(4, w - 12);
                            int tagW = (budget >= 28) ? 14 : 0;
                            writePadded(text, (std::max)(2, budget - tagW), (i == cSel) ? Color::BRIGHT_WHITE : Color::WHITE);
                            if (tagW > 0) {
                                writePadded(L" " + tag, tagW, c.isSameDiskAsEsp ? Color::GREEN : (c.isCurrentRunning ? Color::YELLOW : Color::CYAN));
                            }
                        }
                    }

                    if (infoH > 0) {
                        int checkedCount = 0;
                        for (const auto& c : candidates) {
                            if (c.checked) ++checkedCount;
                        }
                        int panelRow = (h - 1) - infoH;
                        drawActionInfoPanel(panelRow, w, infoH,
                                            L"Boot Entries Checklist (" + std::to_wstring(checkedCount) + L" selected)",
                                            L"Check ONLY entries you want added to this EFI Boot Menu. Active Windows on other drives starts unchecked so useless entries are never added automatically.",
                                            L"Press [0] Start Empty (or uncheck all) to deploy a clean 0-entry Windows Boot Manager ready for [2] ISO Install or [4] Boot Menu.",
                                            checkedCount == 0 ? Color::YELLOW : Color::GREEN);
                    }

                    drawFooterTiers(h - 1, w, {
                        hasBlVols
                            ? L" [0] Start Empty  [Space] Toggle  [A] All  [N] None  [B] Unlock  |  [Enter/C] Continue  [H] Help  [Esc] Cancel"
                            : L" [0] Start Empty (0 Entries)  [Space] Toggle  [A] All  [N] None  |  [Enter/C] Continue  [H] Help  [Esc] Cancel",
                        L" [0] Empty  [Space] Toggle  [A] All  [N] None  [Enter/C] Continue  [H]elp  [Esc]"
                    });

                    auto cev = readKey();
                    if (handleFontResizeKey(cev)) continue;
                    if (cev.key == Key::ESCAPE || cev.key == Key::CHAR_Q) {
                        checklistCancelled = true;
                    } else if (cev.ch == L'0') {
                        for (auto& c : candidates) c.checked = false;
                        checklistDone = true;
                    } else if (cev.key == Key::UP || cev.key == Key::CHAR_K) {
                        if (!candidates.empty()) cSel = (cSel - 1 + static_cast<int>(candidates.size())) % static_cast<int>(candidates.size());
                    } else if (cev.key == Key::DOWN || cev.key == Key::CHAR_J) {
                        if (!candidates.empty()) cSel = (cSel + 1) % static_cast<int>(candidates.size());
                    } else if (cev.ch == L' ') {
                        if (!candidates.empty()) {
                            candidates[static_cast<size_t>(cSel)].checked = !candidates[static_cast<size_t>(cSel)].checked;
                        }
                    } else if (cev.ch == L'a' || cev.ch == L'A') {
                        for (auto& c : candidates) c.checked = true;
                    } else if (cev.key == Key::CHAR_N) {
                        for (auto& c : candidates) c.checked = false;
                    } else if ((cev.ch == L'b' || cev.ch == L'B') && hasBlVols) {
                        if (promptBitLockerUnlockInteractive(envBadge, bcd::BcdManager::instance().getStoreDescription())) {
                            winInstalls = disk::scanForWindowsInstallations();
                            rawVhdFiles = disk::scanForBootableVhdxFiles();
                            filterBootableVhds();
                            buildCandidates();
                            hasBlVols = hasLockedBitLockerVolumes();
                        }
                    } else if (cev.key == Key::CHAR_H || cev.ch == L'?') {
                        std::vector<HelpEntry> rbHelp = {
                            {
                                L"[0] Start Empty (Clean Windows Boot Manager — 0 Entries)",
                                L"Clears all OS/VHDX selections and proceeds directly to deploy a fresh UEFI Windows Boot Manager with ZERO OS boot entries.",
                                L"Great for clean staging before [2] ISO Install or [4] Boot Menu.",
                                Color::YELLOW, Color::GREEN
                            },
                            {
                                L"[Space] Toggle Entry   |   [A] Check All   |   [N] Clear All (0 Entries)",
                                L"Choose which Windows installations and VHDX images should appear in the rebuilt EFI Boot Menu. Active Windows on other disks starts unchecked so it isn't added automatically.",
                                L"You can select 0 entries to build a blank Windows Boot Manager.",
                                Color::GREEN, Color::GREEN
                            },
                            {
                                L"[Enter / C] Continue to Confirmation",
                                L"Proceeds to review the selected entries and require typing 'REBUILD' before formatting the ESP.",
                                L"Nothing has been modified on disk yet.",
                                Color::CYAN, Color::GREEN
                            }
                        };
                        showHelpModal(L"Rebuild EFI Boot Entries Checklist - Help", rbHelp);
                    } else if (cev.key == Key::ENTER || cev.ch == L'c' || cev.ch == L'C') {
                        checklistDone = true;
                    }
                }
                if (checklistCancelled) break;

                // Mount unmounted template OS source ONCE first so checked entries never double-mount it
                disk::EspMountGuard templateMountGuard;
                uint32_t tmplDiskNum = UINT32_MAX;
                uint32_t tmplPartNum = 0;
                std::wstring tmplVolGuidNorm;
                std::wstring origTemplateDir = uefiTemplateDir;
                bool templateMountFailed = false;
                for (const auto& inst : winInstalls) {
                    bool matchesTemplate = (_wcsicmp(inst.systemRoot.c_str(), origTemplateDir.c_str()) == 0);
                    if (!matchesTemplate && !inst.volumeDevicePath.empty()) {
                        std::wstring altRoot = core::ensureTrailingBackslash(inst.volumeDevicePath) + L"Windows";
                        matchesTemplate = (_wcsicmp(altRoot.c_str(), origTemplateDir.c_str()) == 0);
                    }
                    if (matchesTemplate) {
                        tmplDiskNum = inst.diskNumber;
                        tmplPartNum = inst.partitionNumber;
                        tmplVolGuidNorm = core::stripTrailingSlashes(inst.volumeDevicePath);
                        if (inst.driveLetter == 0 &&
                            ((inst.diskNumber != UINT32_MAX && inst.partitionNumber > 0) || !inst.volumeDevicePath.empty())) {
                            wchar_t tmpT = templateMountGuard.mountOrReuse(inst.diskNumber,
                                                                             inst.partitionNumber,
                                                                             inst.driveLetter,
                                                                             inst.volumeDevicePath);
                            if (tmpT != 0) {
                                uefiTemplateDir = std::wstring(1, tmpT) + L":\\Windows";
                            } else {
                                templateMountFailed = true;
                            }
                        }
                        break;
                    }
                }
                if (templateMountFailed || core::startsWithIgnoreCase(uefiTemplateDir, L"\\\\?\\Volume")) {
                    templateMountGuard.unmount();
                    showModalMessage(L"Cannot Assign Drive Letter",
                                     L"Could not assign a temporary drive letter to the unmounted template OS partition (" +
                                     uefiTemplateDir + L").\nEFI rebuild aborted cleanly without modifying the ESP.",
                                     Color::RED);
                    break;
                }

                // Mount any selected unmounted NTFS Windows partitions temporarily before running bcdboot
                std::vector<std::unique_ptr<disk::EspMountGuard>> osMountGuards;
                std::vector<std::wstring> selectedWinDirs;
                std::vector<std::wstring> selectedVhds;
                std::vector<std::wstring> unmountedWinSkips;
                for (const auto& c : candidates) {
                    if (!c.checked) continue;
                    if (!c.isVhdx) {
                        std::wstring winRoot = c.winInstall.systemRoot;
                        const bool sameAsTemplate =
                            (tmplPartNum != 0 && c.winInstall.diskNumber == tmplDiskNum &&
                             c.winInstall.partitionNumber == tmplPartNum) ||
                            (!tmplVolGuidNorm.empty() && !c.winInstall.volumeDevicePath.empty() &&
                             _wcsicmp(core::stripTrailingSlashes(c.winInstall.volumeDevicePath).c_str(),
                                      tmplVolGuidNorm.c_str()) == 0) ||
                            (_wcsicmp(winRoot.c_str(), origTemplateDir.c_str()) == 0);
                        if (sameAsTemplate) {
                            winRoot = uefiTemplateDir;
                        } else if (c.winInstall.driveLetter == 0 &&
                                   ((c.winInstall.diskNumber != UINT32_MAX && c.winInstall.partitionNumber > 0) ||
                                    !c.winInstall.volumeDevicePath.empty())) {
                            auto guard = std::make_unique<disk::EspMountGuard>();
                            wchar_t tmpLtr = guard->mountOrReuse(c.winInstall.diskNumber,
                                                                 c.winInstall.partitionNumber,
                                                                 c.winInstall.driveLetter,
                                                                 c.winInstall.volumeDevicePath);
                            if (tmpLtr != 0) {
                                winRoot = std::wstring(1, tmpLtr) + L":\\Windows";
                                osMountGuards.push_back(std::move(guard));
                            } else {
                                unmountedWinSkips.push_back(winRoot);
                                continue;
                            }
                        }
                        if (core::startsWithIgnoreCase(winRoot, L"\\\\?\\Volume")) {
                            unmountedWinSkips.push_back(winRoot);
                            continue;
                        }
                        selectedWinDirs.push_back(winRoot);
                    } else {
                        selectedVhds.push_back(c.relVhdPath);
                    }
                }
                if (!unmountedWinSkips.empty()) {
                    templateMountGuard.unmount();
                    showModalMessage(L"Cannot Mount Selected Windows Partition",
                                     L"bcdboot requires a drive letter and could not assign one for:\n" +
                                     unmountedWinSkips.front() + L"\n\nESP rebuild aborted before wiping.",
                                     Color::RED);
                    break;
                }

                if (!selectedVhds.empty()) {
                    wchar_t preferDataDrive = 0;
                    for (const auto& p : d.partitions) {
                        if (!p.isEsp && p.currentDriveLetter != 0) {
                            preferDataDrive = p.currentDriveLetter;
                            break;
                        }
                    }
                    for (const auto& rel : selectedVhds) {
                        checkAndPromptReadOnlyVhd(rel, preferDataDrive);
                    }
                }

                // 4b. Scan target ESP for third-party EFI bootloaders (GRUB, systemd-boot, rEFInd, etc.) before wiping
                std::vector<std::wstring> thirdPartyLoaders;
                {
                    disk::EspMountGuard scanGuard;
                    wchar_t scanLtr = scanGuard.mountOrReuse(targetEsp.diskNumber, targetEsp.partitionNumber,
                                                             targetEsp.currentDriveLetter, targetEsp.volumeDevicePath);
                    if (scanLtr != 0) {
                        thirdPartyLoaders = disk::scanThirdPartyEfiBootloaders(scanLtr);
                        scanGuard.unmount();
                    }
                }

                // 5. Present Recovery Confirmation Summary
                drawScreenFrame(envBadge, bcd::BcdManager::instance().getStoreDescription(),
                                L"CONFIRMATION: Clean Wipe & Rebuild EFI Bootloader",
                                L" Type REBUILD confirmation or [Esc] to cancel",
                                false, espBanner);

                int row = 6;
                int maxInfoRow = (std::max)(6, h - 3);
                auto putSummaryLine = [&](const std::wstring& text, int col, Color clr) {
                    if (row < maxInfoRow) {
                        row += drawWrappedText(row, col, (std::max)(3, w - col - 2),
                                               (std::min)(3, maxInfoRow - row), text, clr);
                    }
                };

                putSummaryLine(L"Target ESP: Disk " + std::to_wstring(targetEsp.diskNumber) + L", Part " +
                               std::to_wstring(targetEsp.partitionNumber) +
                               L" (" + core::formatBytes(targetEsp.sizeBytes) + L" — " + targetEsp.diskModel + L")",
                               4, Color::YELLOW);
                putSummaryLine(L"EFI File Source (templates only): " + uefiTemplateDir, 4, Color::CYAN);
                if (selectedWinDirs.empty() && selectedVhds.empty()) {
                    putSummaryLine(L"Boot Entries Mode: 0 Entries (Clean Empty Windows Boot Manager)", 4, Color::YELLOW);
                } else {
                    putSummaryLine(L"Selected Boot Entries: " + std::to_wstring(selectedWinDirs.size()) +
                                   L" Windows OS  |  " + std::to_wstring(selectedVhds.size()) + L" VHDX image(s)",
                                   4, Color::GREEN);
                }

                if (!thirdPartyLoaders.empty()) {
                    std::wstring loadersCsv;
                    for (size_t li = 0; li < thirdPartyLoaders.size(); ++li) {
                        if (li > 0) loadersCsv += L", ";
                        loadersCsv += thirdPartyLoaders[li];
                    }
                    putSummaryLine(L"WARNING: Formatting this ESP WILL DELETE non-Microsoft bootloaders: " + loadersCsv,
                                   4, Color::RED);
                    putSummaryLine(L"(Use [S] Setup/Repair EFI instead to keep Linux/GRUB/rEFInd intact!)",
                                   4, Color::RED);
                }

                if (row + 1 < maxInfoRow) ++row;
                putSummaryLine(L"Planned Steps:", 4, Color::CYAN);
                putSummaryLine(L"1. Open target ESP and format ONLY that small FAT32 EFI partition.", 6, Color::CYAN);
                putSummaryLine(L"2. Copy fresh Windows UEFI startup files (/nofirmwaresync on non-system drives).", 6, Color::CYAN);
                putSummaryLine(L"3. Register ONLY your checked Boot Menu entries (or 0 OS entries when Empty).", 6, Color::CYAN);
                putSummaryLine(L"4. Hide the EFI Boot partition again cleanly.", 6, Color::CYAN);

                int promptRow = std::clamp<int>(row + 1, 6, (std::max)(6, h - 3));
                clearArea(promptRow, h - 2);
                moveCursor(promptRow, 4);
                bool rebuildCancelled = false;
                std::wstring confirmInput = inputString(L"To proceed, type exactly 'REBUILD': ", 32, L"", &rebuildCancelled);

                if (!rebuildCancelled && confirmInput == L"REBUILD") {
                    int waitRow = std::clamp<int>(getCursorRow(promptRow) + 2, 6, (std::max)(6, h - 2));
                    clearLine(waitRow);
                    moveCursor(waitRow, 4);
                    writePadded(L"Executing clean ESP wipe and UEFI rebuild... please wait.", (std::max)(3, w - 8), Color::YELLOW);

                    bcd::BcdManager::instance().notifyEspDiskModified(targetEsp.diskNumber);
                    auto result = disk::cleanWipeAndRebuildEsp(
                        targetEsp.diskNumber,
                        targetEsp.partitionNumber,
                        uefiTemplateDir,
                        selectedVhds,
                        L"",
                        selectedWinDirs,
                        false);
                    uefiTmplSource.mountGuard.unmount();

                    if (result.success) {
                        std::wstring summary = result.message + L"\n\nConfigured Boot Entries:\n";
                        if (result.addedEntries.empty()) {
                            summary += L"  * (0 OS entries — Clean Empty Windows Boot Manager)\n";
                        } else {
                            for (const auto& entry : result.addedEntries) {
                                summary += L"  * " + entry + L"\n";
                            }
                        }
                        if (!result.warnings.empty()) {
                            summary += L"\nAdvisories:\n";
                            for (const auto& wMsg : result.warnings) {
                                summary += L"  ! " + wMsg + L"\n";
                            }
                        }
                        showModalMessage(L"Ultimate Recovery Succeeded", summary, Color::GREEN);
                    } else {
                        showModalMessage(L"Recovery Failed", result.message, Color::RED);
                    }
                    disks = disk::enumerateDisks();
                    int idx = findDiskIndexByNumber(disks, targetDiskNum);
                    selected = (idx >= 0) ? idx : 0;
                } else {
                    showModalMessage(L"Cancelled", L"Confirmation mismatch or cancelled. Disk untouched.", Color::YELLOW);
                }
            } else if (ev.ch == L's' || ev.ch == L'S') {
                if (disks.empty()) break;
                uint32_t targetDiskNum = disks[static_cast<size_t>(selected)].diskNumber;
                // Release any held External EFI store letter on this disk before inspecting/mounting ESP
                bcd::BcdManager::instance().notifyEspDiskModified(targetDiskNum);
                disks = disk::enumerateDisks();
                int foundIdx = findDiskIndexByNumber(disks, targetDiskNum);
                if (disks.empty() || foundIdx < 0) {
                    selected = 0;
                    showModalMessage(L"Drive Not Found",
                                     L"Disk " + std::to_wstring(targetDiskNum) + L" is no longer present. Please refresh and try again.",
                                     Color::YELLOW);
                    break;
                }
                selected = foundIdx;
                disk::PhysicalDiskInfo d = disks[static_cast<size_t>(selected)];
                if (d.isDynamicDisk) {
                    showModalMessage(L"Dynamic Disk Not Supported",
                                     L"Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model +
                                     L") uses Windows Dynamic Disks (LDM).\n\n"
                                     L"Boot partition setup is blocked on Dynamic Disks.",
                                     Color::RED);
                    break;
                }
                if (d.isOffline) {
                    if (confirmAction(L"Disk " + std::to_wstring(d.diskNumber) + L" (" + d.model +
                                      L") is currently Offline (e.g. WinPE SAN Policy = OfflineAll).\n\n"
                                      L"Bring Disk " + std::to_wstring(d.diskNumber) + L" online to inspect and set up boot partitions?")) {
                        std::wstring onErr;
                        if (disk::onlinePhysicalDisk(d.diskNumber, &onErr)) {
                            disks = disk::enumerateDisks();
                            int idx = findDiskIndexByNumber(disks, targetDiskNum);
                            if (idx >= 0) {
                                selected = idx;
                                d = disks[static_cast<size_t>(selected)];
                            }
                        } else {
                            showModalMessage(L"Online Disk Failed", onErr.empty() ? L"Could not bring disk online." : onErr, Color::RED);
                            break;
                        }
                    } else {
                        break;
                    }
                }

                if (sysInfo.isWinPE &&
                    offerOnlineOtherOfflineDisks(L"Bring Offline disks online so their boot partitions and Windows/VHDX drives are visible?")) {
                    disks = disk::enumerateDisks();
                    int idx = findDiskIndexByNumber(disks, targetDiskNum);
                    if (idx >= 0) {
                        selected = idx;
                        d = disks[static_cast<size_t>(selected)];
                    }
                }

                disk::EspVolumeInfo targetEsp;
                if (!selectOrCreateTargetBootStore(d, true, envBadge, bcd::BcdManager::instance().getStoreDescription(), targetEsp)) {
                    disks = disk::enumerateDisks();
                    int idx = findDiskIndexByNumber(disks, targetDiskNum);
                    selected = (idx >= 0) ? idx : 0;
                    break;
                }
                {
                    auto freshDisks = disk::enumerateDisks();
                    int espDiskIdx = findDiskIndexByNumber(freshDisks, targetEsp.diskNumber);
                    if (espDiskIdx >= 0 && freshDisks[static_cast<size_t>(espDiskIdx)].isWinPeBootMedia) {
                        showModalMessage(L"Blocked — WinPE Boot Media",
                                         L"Disk " + std::to_wstring(targetEsp.diskNumber) +
                                         L" hosts the active WinPE boot media.\n"
                                         L"Modifying boot files on its boot partition is blocked for safety.",
                                         Color::RED);
                        disks = std::move(freshDisks);
                        int idx = findDiskIndexByNumber(disks, targetDiskNum);
                        selected = (idx >= 0) ? idx : 0;
                        break;
                    }
                }
                bcd::BcdManager::instance().notifyEspDiskModified(targetEsp.diskNumber);

                const bool isMbrTarget = targetEsp.isMbrBootStore;
                // Resolve ESP disk busType so WinPE syncs UEFI NVRAM for internal non-hotplug boot disks
                disk::BusType espDiskBus = disk::BusType::UNKNOWN;
                bool espDiskHotplug = false;
                for (const auto& dk : disk::enumerateDisks()) {
                    if (dk.diskNumber == targetEsp.diskNumber) {
                        espDiskBus = dk.busType;
                        espDiskHotplug = dk.isHotplugOrRemovable;
                        break;
                    }
                }
                bool syncFw = !isMbrTarget && core::isUefiFirmware() &&
                              (targetEsp.isSystemBootDisk ||
                               (sysInfo.isWinPE && espDiskBus != disk::BusType::USB && !espDiskHotplug));

                // Step 1: Choose Standard Windows partition, Virtual Disk, or Empty Windows Boot Manager
                const std::wstring espBanner = formatEspTargetBanner(targetEsp);
                std::wstring fwTag = isMbrTarget ? L"Legacy BIOS MBR" : L"UEFI";
                std::wstring storeLocTag = isMbrTarget ? L"MBR Boot partition (\\Boot\\BCD)" : L"EFI partition";
                std::vector<MenuItem> modeMenu = {
                    { L"Repair / Add Standard Windows Installation (Non-VHD Partition)", L"Standard OS", Color::GREEN },
                    { L"Install Boot Files & Add Virtual Disk Entry (.vhd / .vhdx)",     L"Virtual Disk", Color::CYAN },
                    { L"Initialize Empty Windows Boot Manager (0 OS Boot Entries)",       L"Empty Boot Mgr", Color::YELLOW }
                };
                std::vector<HelpEntry> modeDetails = {
                    {
                        L"[1] Standard Windows Installation (Non-VHD Partition)",
                        L"Copies fresh Windows " + fwTag + L" boot files onto Disk " + std::to_wstring(targetEsp.diskNumber) +
                        L"'s " + storeLocTag + L" (Part " + std::to_wstring(targetEsp.partitionNumber) +
                        L") and adds/repairs a boot entry pointing directly to a standard Windows partition (e.g. C:\\Windows).",
                        isMbrTarget
                            ? L"Preserves existing files/partitions and updates MBR boot sector + \\Boot\\BCD."
                            : L"Preserves all existing \\EFI\\* bootloaders (GRUB/systemd/rEFInd) and existing Boot Menu entries.",
                        Color::GREEN, Color::GREEN
                    },
                    {
                        L"[2] Virtual Disk Image (.vhd / .vhdx)",
                        L"Copies Windows " + fwTag + L" boot files onto Disk " + std::to_wstring(targetEsp.diskNumber) +
                        L"'s " + storeLocTag + L" and registers an auto-locating boot entry for a .vhd or .vhdx file.",
                        L"Non-destructive: preserves existing files, partitions, and current default OS.",
                        Color::CYAN, Color::GREEN
                    },
                    {
                        L"[3] Initialize Empty Windows Boot Manager (0 OS Boot Entries)",
                        L"Deploys fresh Windows " + fwTag + L" boot files and a clean 0-entry Microsoft BCD on Disk " +
                        std::to_wstring(targetEsp.diskNumber) + L", Part " + std::to_wstring(targetEsp.partitionNumber) +
                        L" WITHOUT formatting the partition and WITHOUT adding any OS or VHDX entry.\n"
                        L"If a Microsoft BCD already exists, it is backed up first.",
                        L"Replaces only Microsoft BCD after backup; preserves existing partitions.",
                        Color::YELLOW, Color::YELLOW
                    }
                };
                MenuPickerConfig modeCfg;
                modeCfg.envBadge = envBadge;
                modeCfg.bcdTarget = bcd::BcdManager::instance().getStoreDescription();
                modeCfg.targetContext = espBanner;
                modeCfg.subTitle = L"Setup / Repair " + fwTag + L" Boot Files on Disk " +
                                   std::to_wstring(targetEsp.diskNumber) + L" ([1-3] or Arrows):";
                modeCfg.helpTitle = L"Setup / Repair Boot Files - Help";
                modeCfg.helpEntries = modeDetails;
                modeCfg.maxRowsWithPanelOffset = 14;
                modeCfg.fixedMaxRowsNoPanel = 5;
                modeCfg.panelMinHeight = 19;
                modeCfg.footerTiers = {
                    L" [\x2191\x2193] Move   [Enter/1-3] Select   [H] Help   [+/-] Text Size   [Esc] Cancel",
                    L" [Enter/1-3] Select  [H]elp  [+/-] Font  [Esc] Cancel"
                };
                for (size_t i = 0; i < modeMenu.size(); ++i) {
                    modeCfg.items.push_back({
                        modeMenu[i], modeMenu[i].label, modeDetails[i].description,
                        modeDetails[i].sideEffect, modeDetails[i].sideEffectColor
                    });
                }
                const int efiMode = runMenuPicker(modeCfg);
                if (efiMode < 0) break;

                uint32_t espDiskNum = targetEsp.diskNumber;
                uint32_t espPartNum = targetEsp.partitionNumber;
                disk::EspMountGuard espGuard;
                wchar_t espLetter = espGuard.mountOrReuse(espDiskNum, espPartNum,
                                                          targetEsp.currentDriveLetter, targetEsp.volumeDevicePath);
                if (espLetter == 0) {
                    showModalMessage(L"Mount Error", L"Failed to assign a temporary drive letter to the boot partition on Disk " + std::to_wstring(espDiskNum) + L".", Color::RED);
                    break;
                }

                if (efiMode == 2) {
                    // Mode 3: Initialize Empty Windows Boot Manager (0 OS Entries)
                    if (targetEsp.isSystemBootDisk) {
                        if (!confirmAction(L"WARNING: Target boot partition on Disk " + std::to_wstring(espDiskNum) + L" (" + targetEsp.diskModel +
                                           L"), Part " + std::to_wstring(espPartNum) +
                                           L" is on your active Windows system drive!\n\n"
                                           L"Replacing Microsoft BCD with an empty 0-entry store on an active boot drive can make this system unbootable until entries are added.\n"
                                           L"Continue anyway?")) {
                            espGuard.unmount();
                            break;
                        }
                    }

                    disk::UefiBootSource uefiSrc;
                    bool gotTemplates = isMbrTarget
                        ? disk::acquireBiosBootSourceDir(uefiSrc, espDiskNum)
                        : disk::acquireUefiBootSourceDir(uefiSrc, espDiskNum);
                    if (!gotTemplates || uefiSrc.winDir.empty()) {
                        showModalMessage(isMbrTarget ? L"No BIOS Boot Templates Found" : L"No UEFI Boot Templates Found",
                                         isMbrTarget
                                             ? L"No local Windows or WinPE folder containing \\Boot\\PCAT\\bootmgr was found.\nCannot initialize Legacy BIOS Windows Boot Manager."
                                             : L"No local Windows or WinPE folder containing \\Boot\\EFI\\bootmgfw.efi was found.\nCannot initialize Windows Boot Manager.",
                                         Color::RED);
                        espGuard.unmount();
                        break;
                    }

                    if (!confirmAction(L"Initialize clean 0-entry Windows Boot Manager (" + fwTag + L")?\n\n"
                                       L"Target     : Disk " + std::to_wstring(espDiskNum) + L" (" + targetEsp.diskModel +
                                       L"), Part " + std::to_wstring(espPartNum) + L"\n"
                                       L"Templates  : " + uefiSrc.winDir + L" (read-only)\n" +
                                       (isMbrTarget ? L"MBR Update : Installs \\Boot\\BCD + bootsect /nt60 /mbr\n\n"
                                                    : (L"NVRAM Sync : " + std::wstring(syncFw ? L"YES\n\n" : L"NO (/nofirmwaresync)\n\n") +
                                                       L"Preserves all third-party \\EFI\\* bootloaders (Linux/GRUB/rEFInd).\n")) +
                                       L"Any existing Microsoft BCD will be backed up to backups\\ before replacing with 0 entries.",
                                       L"Initialize Empty BCD", L"Cancel")) {
                        uefiSrc.mountGuard.unmount();
                        espGuard.unmount();
                        break;
                    }
                    if (isMbrTarget) {
                        std::wstring actErr;
                        if (!disk::setMbrPartitionActive(espDiskNum, espPartNum, &actErr)) {
                            uefiSrc.mountGuard.unmount();
                            espGuard.unmount();
                            showModalMessage(L"Cannot Mark MBR Partition Active",
                                             actErr.empty()
                                                 ? L"Could not mark target MBR partition Active for Legacy BIOS boot."
                                                 : actErr,
                                             Color::RED);
                            break;
                        }
                    }

                    drawScreenFrame(envBadge, bcd::BcdManager::instance().getStoreDescription(),
                                    L"Initializing Empty Windows Boot Manager...",
                                    L" Installing boot files... please wait.",
                                    false, espBanner);
                    moveCursor(6, 4);
                    writePadded(L"Deploying clean Windows " + fwTag + L" files (0 OS entries) onto Disk " +
                                std::to_wstring(espDiskNum) + L" Part " + std::to_wstring(espPartNum) + L"...",
                                (std::max)(3, w - 8), Color::YELLOW);

                    std::wstring backupPath, emptyErr;
                    bool emptyOk = isMbrTarget
                        ? disk::initializeEmptyMbrPreserveOthers(
                              espDiskNum, espPartNum, uefiSrc.winDir, espLetter, &backupPath, &emptyErr)
                        : disk::initializeEmptyEspPreserveOthers(
                              espDiskNum, espPartNum, uefiSrc.winDir, espLetter, syncFw, &backupPath, &emptyErr, espDiskNum);
                    uefiSrc.mountGuard.unmount();
                    espGuard.unmount();

                    if (emptyOk) {
                        std::wstring msg = L"Empty Windows Boot Manager initialized cleanly on Disk " +
                                           std::to_wstring(espDiskNum) + L", Part " + std::to_wstring(espPartNum) + L"!\n\n"
                                           L"Boot Entries   : 0 OS entries (ready for [2] ISO Install or [4] Boot Menu)";
                        if (!isMbrTarget) {
                            msg += L"\n3rd-Party EFI  : All non-Microsoft \\EFI\\* folders preserved intact";
                        }
                        if (!backupPath.empty()) {
                            msg += L"\nPrevious BCD   : Backed up to " + backupPath;
                        }
                        showModalMessage(L"Empty Boot Store Initialized", msg, Color::GREEN);
                    } else {
                        showModalMessage(L"Initialization Failed",
                                         emptyErr.empty() ? L"See vhdbootmgr.log." : emptyErr, Color::RED);
                    }
                    disks = disk::enumerateDisks();
                    int idx = findDiskIndexByNumber(disks, targetDiskNum);
                    selected = (idx >= 0) ? idx : 0;
                    break;
                }

                if (efiMode == 0) {
                    // Mode 1: Standard Windows Partition (non-VHD) EFI repair/setup
                    auto winInstalls = disk::scanForWindowsInstallations();
                    auto hasLockedBl = [&]() -> bool {
                        for (const auto& dk : disk::enumerateDisks()) {
                            for (const auto& pt : dk.partitions) {
                                if (pt.fsSig == core::FilesystemSignature::BITLOCKER) return true;
                            }
                        }
                        return false;
                    };

                    std::wstring chosenWinDir;
                    std::wstring chosenWinDesc;
                    std::wstring chosenWinVolPath;
                    wchar_t chosenWinDrive = 0;
                    bool pickedWin = false;
                    bool abortedWin = false;

                    while (!pickedWin && !abortedWin) {
                        std::vector<MenuItem> winPickMenu;
                        std::vector<disk::DiscoveredWindowsInstall> nonPeInstalls;
                        for (const auto& inst : winInstalls) {
                            if (inst.isWinPE) continue;
                            bool onSelectedDisk = (inst.diskNumber == targetDiskNum) || (inst.diskNumber == espDiskNum);
                            std::wstring badge = onSelectedDisk ? (L"On Disk " + std::to_wstring(inst.diskNumber))
                                                                : (inst.isCurrentRunning ? L"Running Host" : L"Windows");
                            Color bc = onSelectedDisk ? Color::GREEN : (inst.isCurrentRunning ? Color::CYAN : Color::WHITE);
                            winPickMenu.push_back({ inst.formatRichDisplay(), badge, bc });
                            nonPeInstalls.push_back(inst);
                        }
                        int unlockIdx = -1;
                        if (hasLockedBl() && disk::isManageBdeAvailable()) {
                            unlockIdx = static_cast<int>(winPickMenu.size());
                            winPickMenu.push_back({ L"[Unlock BitLocker Volume (48-digit Recovery Key)...]", L"BitLocker", Color::YELLOW });
                        }
                        int customIdx = static_cast<int>(winPickMenu.size());
                        winPickMenu.push_back({ L"Custom Windows Folder Path (e.g. D:\\Windows)...", L"Custom", Color::CYAN });

                        MenuPickerConfig winPickCfg;
                        winPickCfg.envBadge = envBadge;
                        winPickCfg.bcdTarget = bcd::BcdManager::instance().getStoreDescription();
                        winPickCfg.targetContext = espBanner;
                        winPickCfg.subTitle = L"Choose Standard Windows Partition to Repair / Boot on Disk " + std::to_wstring(espDiskNum) + L" ([1-9] or Arrows):";
                        winPickCfg.maxRowsWithoutPanelOffset = 7;
                        winPickCfg.footerTiers = {
                            L" [\x2191\x2193] Move   [Enter/1-9] Select Windows Folder   [+/-] Text Size   [Esc] Cancel",
                            L" [Enter/1-9] Select  [+/-] Font  [Esc] Cancel"
                        };
                        for (const auto& item : winPickMenu) {
                            winPickCfg.items.push_back({ item, L"", L"", L"", Color::CYAN });
                        }
                        const int winSel = runMenuPicker(winPickCfg);
                        if (winSel < 0) {
                            abortedWin = true;
                        } else if (winSel == unlockIdx) {
                            if (promptBitLockerUnlockInteractive(envBadge, bcd::BcdManager::instance().getStoreDescription())) {
                                winInstalls = disk::scanForWindowsInstallations();
                            }
                        } else if (winSel < static_cast<int>(nonPeInstalls.size())) {
                            const auto& ci = nonPeInstalls[static_cast<size_t>(winSel)];
                            chosenWinDir = ci.systemRoot;
                            chosenWinDesc = ci.osName;
                            chosenWinVolPath = ci.volumeDevicePath;
                            chosenWinDrive = ci.driveLetter;
                            pickedWin = true;
                        } else if (winSel == customIdx) {
                            drawScreenFrame(envBadge, bcd::BcdManager::instance().getStoreDescription(),
                                            L"Enter Standard Windows Folder Path (Press [Esc] to cancel):",
                                            L" Example: D:\\Windows   |   [Esc] Cancel",
                                            false, espBanner);
                            moveCursor(6, 4);
                            bool wcCancelled = false;
                            std::wstring enteredDir = core::stripQuotesAndTrim(inputString(L"Windows folder path (e.g. D:\\Windows): ", 260, L"", &wcCancelled));
                            if (!wcCancelled && !enteredDir.empty()) {
                                std::wstring candDir = core::stripTrailingSlashes(core::normalizeDriveRootInput(enteredDir));
                                if (candDir.size() == 2 && core::isAsciiDriveLetter(candDir[0]) && candDir[1] == L':') {
                                    candDir += L"\\Windows";
                                }
                                std::error_code ecWin;
                                if (!std::filesystem::is_regular_file(candDir + L"\\System32\\ntoskrnl.exe", ecWin) || ecWin) {
                                    showModalMessage(L"Invalid Windows Folder",
                                                     L"Could not find System32\\ntoskrnl.exe inside:\n" + candDir,
                                                     Color::YELLOW);
                                    abortedWin = true;
                                } else {
                                    chosenWinDir = candDir;
                                    chosenWinDesc = L"Windows";
                                    pickedWin = true;
                                }
                            }
                        }
                    }
                    if (abortedWin || chosenWinDir.empty()) {
                        espGuard.unmount();
                        break;
                    }

                    disk::EspMountGuard osMountGuard;
                    if (chosenWinDrive == 0 && !chosenWinVolPath.empty()) {
                        for (const auto& inst : winInstalls) {
                            if (inst.volumeDevicePath == chosenWinVolPath &&
                                inst.diskNumber != UINT32_MAX && inst.partitionNumber != 0) {
                                wchar_t tmpL = osMountGuard.mountOrReuse(inst.diskNumber, inst.partitionNumber, 0, chosenWinVolPath);
                                if (tmpL != 0) {
                                    chosenWinDir = std::wstring(1, tmpL) + L":\\Windows";
                                }
                                break;
                            }
                        }
                    }

                    if (!confirmAction(L"Install / Repair Windows " + fwTag + L" boot files on Disk " + std::to_wstring(espDiskNum) +
                                       L" (" + targetEsp.diskModel + L"), Part " + std::to_wstring(espPartNum) + L"?\n\n"
                                       L"Source OS : " + chosenWinDir + L"\n"
                                       L"Target    : Disk " + std::to_wstring(espDiskNum) + L", Part " + std::to_wstring(espPartNum) + L"\n" +
                                       (isMbrTarget
                                           ? L"MBR Boot  : Updates MBR/PBR via bootsect + \\Boot\\BCD (keeps existing files intact)."
                                           : (L"NVRAM Sync: " + std::wstring(syncFw ? L"YES (updates firmware Windows Boot Manager)" : L"NO (/nofirmwaresync)") +
                                              L"\n\nNon-destructive: preserves existing \\EFI\\* bootloaders (GRUB/systemd/rEFInd) and existing BCD entries.")))) {
                        osMountGuard.unmount();
                        espGuard.unmount();
                        break;
                    }
                    if (isMbrTarget) {
                        std::wstring actErr;
                        if (!disk::setMbrPartitionActive(espDiskNum, espPartNum, &actErr)) {
                            osMountGuard.unmount();
                            espGuard.unmount();
                            showModalMessage(L"Cannot Mark MBR Partition Active",
                                             actErr.empty()
                                                 ? L"Could not mark target MBR partition Active for Legacy BIOS boot."
                                                 : actErr,
                                             Color::RED);
                            break;
                        }
                    }

                    drawScreenFrame(envBadge, bcd::BcdManager::instance().getStoreDescription(),
                                    L"Installing / Repairing Standard Windows " + fwTag + L" Boot Files...",
                                    L" Running bcdboot... please wait.",
                                    false, espBanner);
                    moveCursor(6, 4);
                    writePadded(L"Copying " + fwTag + L" boot files from " + chosenWinDir + L" onto Disk " +
                                std::to_wstring(espDiskNum) + L"...", (std::max)(3, w - 6), Color::YELLOW);

                    std::wstring repErr;
                    bool repOk = isMbrTarget
                        ? disk::repairStandardWindowsMbr(chosenWinDir, espLetter, chosenWinDesc, &repErr)
                        : disk::repairStandardWindowsEfi(chosenWinDir, espLetter, chosenWinDesc, syncFw, &repErr);
                    osMountGuard.unmount();
                    espGuard.unmount();

                    if (repOk) {
                        showModalMessage(isMbrTarget ? L"MBR BIOS Boot Repair Complete" : L"EFI Boot Repair Complete",
                                         L"Windows " + fwTag + L" boot files installed / repaired on Disk " + std::to_wstring(espDiskNum) +
                                         L", Part " + std::to_wstring(espPartNum) + L"!\n\n"
                                         L"Configured for: " + chosenWinDir + L" (Standard Windows Partition)",
                                         Color::GREEN);
                    } else {
                        showModalMessage(L"Boot Repair Failed",
                                         repErr.empty() ? L"Could not install boot files. See vhdbootmgr.log." : repErr,
                                         Color::RED);
                    }
                    disks = disk::enumerateDisks();
                    int idx = findDiskIndexByNumber(disks, targetDiskNum);
                    selected = (idx >= 0) ? idx : 0;
                    break;
                }

                // Mode 2: Virtual Disk (.vhd / .vhdx) scaffolding
                auto advanceScaffoldRow = [&](int fallbackRow) -> int {
                    int curY = getCursorRow(fallbackRow - 2);
                    int r = std::clamp<int>(curY + 2, 6, (std::max)(6, h - 4));
                    clearArea(r, h - 2);
                    return r;
                };

                int scRow = 6;
                disk::UefiBootSource autoBootSrc;
                std::wstring defWin;
                if (sysInfo.isWinPE) {
                    if (isMbrTarget) {
                        disk::acquireBiosBootSourceDir(autoBootSrc, espDiskNum);
                    } else {
                        disk::acquireUefiBootSourceDir(autoBootSrc, espDiskNum);
                    }
                    defWin = autoBootSrc.winDir;
                }
                if (defWin.empty()) {
                    wchar_t winDirBuf[MAX_PATH] = {};
                    GetWindowsDirectoryW(winDirBuf, MAX_PATH);
                    defWin = winDirBuf[0] ? winDirBuf : (sysInfo.isWinPE ? L"X:\\Windows" : L"C:\\Windows");
                }
                std::vector<MenuItem> srcMenu = {
                    { L"Copy " + fwTag + L" Boot Files from Detected Windows (" + defWin + L")", L"Recommended", Color::GREEN },
                    { L"Copy " + fwTag + L" Boot Files from an Offline Virtual Disk (.vhd / .vhdx)", L"Virtual Disk", Color::CYAN }
                };
                MenuPickerConfig srcCfg;
                srcCfg.envBadge = envBadge;
                srcCfg.bcdTarget = bcd::BcdManager::instance().getStoreDescription();
                srcCfg.targetContext = espBanner;
                srcCfg.subTitle = L"Install UEFI Boot Files for Virtual Disk - Choose Source ([1-2] or Arrows):";
                srcCfg.fixedMaxRowsNoPanel = 4;
                srcCfg.footerTiers = {
                    L" [\x2191\x2193] Move   [Enter/1-2] Choose Source   [+/-] Text Size   [Esc] Cancel",
                    L" [Enter/1-2] Select  [+/-] Font  [Esc] Cancel"
                };
                for (const auto& item : srcMenu) {
                    srcCfg.items.push_back({ item, L"", L"", L"", Color::CYAN });
                }
                const int srcSel = runMenuPicker(srcCfg);
                if (srcSel < 0) {
                    espGuard.unmount();
                    break;
                }

                bool scCancelled = false;
                std::wstring sourceWinPath = defWin;
                std::wstring defaultRelTarget = L"\\vhd\\win11.vhdx";
                core::VirtualDiskGuard vhdGuard;

                if (srcSel == 1) {
                    drawScreenFrame(envBadge, bcd::BcdManager::instance().getStoreDescription(),
                                    L"Install UEFI Boot Files onto Disk " + std::to_wstring(espDiskNum),
                                    L" Enter source .vhd / .vhdx path   |   [Esc] Cancel",
                                    false, espBanner);
                    scRow = 6;
                    moveCursor(scRow, 4);
                    writePadded(L"Target EFI Boot Partition: Disk " + std::to_wstring(espDiskNum) + L" Part " + std::to_wstring(espPartNum) +
                                L" (" + std::wstring(1, espLetter) + L":)", (std::max)(3, w - 6), Color::GREEN);
                    scRow = advanceScaffoldRow(scRow + 2);
                    moveCursor(scRow, 4);
                    std::wstring vhdPath = inputString(L"Path to Windows .vhd / .vhdx: ", 260, L"", &scCancelled);
                    if (scCancelled) {
                        espGuard.unmount();
                        break;
                    }
                    vhdPath = core::stripQuotesAndTrim(vhdPath);
                    std::error_code ecVhd2;
                    if (vhdPath.empty() || !std::filesystem::exists(vhdPath, ecVhd2) || ecVhd2) {
                        showModalMessage(L"Error", L"Virtual disk file does not exist: " + vhdPath, Color::RED);
                        espGuard.unmount();
                        break;
                    }
                    defaultRelTarget = disk::normalizeLocateVhdPath(vhdPath);
                    std::wstring attachErr;
                    wchar_t vhdMounted = vhdx::VhdxManager::instance().attachVhdx(vhdPath, true, vhdGuard, &attachErr);
                    if (vhdMounted == 0) {
                        showModalMessage(L"Error",
                                         attachErr.empty() ? L"Could not open source virtual disk." : attachErr,
                                         Color::RED);
                        espGuard.unmount();
                        break;
                    }
                    sourceWinPath = std::wstring(1, vhdMounted) + L":\\Windows";
                    if (!std::filesystem::exists(sourceWinPath, ecVhd2) || ecVhd2) {
                        showModalMessage(L"Not a Windows Installation",
                                         L"No Windows folder found inside that virtual disk:\n" + sourceWinPath,
                                         Color::YELLOW);
                        vhdGuard.detach();
                        espGuard.unmount();
                        break;
                    }
                }

                // Offer discovered virtual disks via [1-9] + [C] Custom Path so users never have to guess paths
                auto discoveredRelVhds = disk::scanForBootableVhdxFiles();
                std::wstring relVhdTarget;
                if (!discoveredRelVhds.empty() && srcSel == 0) {
                    MenuPickerConfig vhdPickCfg;
                    vhdPickCfg.envBadge = envBadge;
                    vhdPickCfg.bcdTarget = bcd::BcdManager::instance().getStoreDescription();
                    vhdPickCfg.targetContext = espBanner;
                    vhdPickCfg.subTitle = L"Select Virtual Disk to Boot on Disk " + std::to_wstring(espDiskNum) + L" ([1-9] or Arrows):";
                    vhdPickCfg.maxRowsWithoutPanelOffset = 7;
                    vhdPickCfg.footerTiers = {
                        L" [\x2191\x2193] Move   [Enter/1-9] Select Virtual Disk   [+/-] Text Size   [Esc] Cancel",
                        L" [Enter/1-9] Select  [+/-] Font  [Esc] Cancel"
                    };
                    for (const auto& rv : discoveredRelVhds) {
                        vhdPickCfg.items.push_back({ { L"Auto-Find: " + rv, L"Virtual Disk", Color::GREEN }, L"", L"", L"", Color::CYAN });
                    }
                    vhdPickCfg.items.push_back({ { L"Enter Custom Virtual Disk Path...", L"Custom", Color::CYAN }, L"", L"", L"", Color::CYAN });
                    const int vsel = runMenuPicker(vhdPickCfg);
                    if (vsel < 0) {
                        vhdGuard.detach();
                        espGuard.unmount();
                        break;
                    }
                    if (vsel < static_cast<int>(discoveredRelVhds.size())) {
                        relVhdTarget = discoveredRelVhds[static_cast<size_t>(vsel)];
                    }
                }

                if (relVhdTarget.empty()) {
                    drawScreenFrame(envBadge, bcd::BcdManager::instance().getStoreDescription(),
                                    L"Install UEFI Boot Files onto Disk " + std::to_wstring(espDiskNum),
                                    L" Enter virtual disk boot path   |   [Esc] Cancel",
                                    false, espBanner);
                    scRow = 6;
                    moveCursor(scRow, 4);
                    writePadded(L"Target EFI Boot Partition: Disk " + std::to_wstring(espDiskNum) + L" Part " + std::to_wstring(espPartNum) +
                                L" (" + std::wstring(1, espLetter) + L":)", (std::max)(3, w - 6), Color::GREEN);
                    scRow = advanceScaffoldRow(scRow + 2);
                    moveCursor(scRow, 4);
                    relVhdTarget = inputString(L"Virtual disk path to boot on this drive (e.g. \\vhd\\win11.vhdx): ", 128, defaultRelTarget, &scCancelled);
                    if (scCancelled) {
                        vhdGuard.detach();
                        espGuard.unmount();
                        break;
                    }
                }

                relVhdTarget = core::stripQuotesAndTrim(relVhdTarget);
                if (relVhdTarget.empty()) relVhdTarget = defaultRelTarget;
                std::wstring normRel = disk::normalizeLocateVhdPath(relVhdTarget);
                if (normRel.size() <= 1 || normRel == L"\\") {
                    showModalMessage(L"Invalid Path", L"Please enter a valid virtual disk path (e.g. \\vhd\\win11.vhdx).", Color::YELLOW);
                    vhdGuard.detach();
                    espGuard.unmount();
                    break;
                }

                if (targetEsp.isSystemBootDisk) {
                    if (!confirmAction(L"WARNING: Target ESP on Disk " + std::to_wstring(targetEsp.diskNumber) +
                                       L" (" + targetEsp.diskModel + L"), Part " + std::to_wstring(espPartNum) +
                                       L" is on your active Windows system drive!\n"
                                       L"This will update its EFI boot files and add a new Boot Menu entry while keeping your current default OS.\nContinue?")) {
                        vhdGuard.detach();
                        espGuard.unmount();
                        break;
                    }
                }

                if (!confirmAction(L"Install Windows " + fwTag + L" boot files onto Disk " + std::to_wstring(espDiskNum) +
                                   L" (" + targetEsp.diskModel + L"), Part " + std::to_wstring(espPartNum) + L"?\n\n"
                                   L"Note: Existing partitions stay untouched. Sets a 10-second menu timer and adds an auto-locating boot entry for:\n" +
                                   normRel + L" (your existing default OS stays unchanged).")) {
                    vhdGuard.detach();
                    espGuard.unmount();
                    break;
                }
                if (isMbrTarget) {
                    std::wstring actErr;
                    if (!disk::setMbrPartitionActive(espDiskNum, espPartNum, &actErr)) {
                        vhdGuard.detach();
                        autoBootSrc.mountGuard.unmount();
                        espGuard.unmount();
                        showModalMessage(L"Cannot Mark MBR Partition Active",
                                         actErr.empty()
                                             ? L"Could not mark target MBR partition Active for Legacy BIOS boot."
                                             : actErr,
                                         Color::RED);
                        break;
                    }
                }

                drawScreenFrame(envBadge, bcd::BcdManager::instance().getStoreDescription(),
                                L"Installing " + fwTag + L" Boot Files onto Disk " + std::to_wstring(espDiskNum),
                                L" Installing boot files... please wait.",
                                false, espBanner);
                moveCursor(6, 4);
                writePadded(L"Installing " + fwTag + L" boot files and configuring Boot Menu...", (std::max)(3, w - 6), Color::YELLOW);

                bool scOk = false;
                std::wstring mbrInitErr;
                if (!isMbrTarget) {
                    scOk = disk::scaffoldUefiBootloader(sourceWinPath, espLetter, normRel, L"", syncFw, espDiskNum);
                    vhdGuard.detach();
                    autoBootSrc.mountGuard.unmount();
                    espGuard.unmount();
                } else {
                    std::wstring mbrBcdPath = std::wstring(1, espLetter) + L":\\Boot\\BCD";
                    std::error_code ecMbr;
                    bool hasExistingMbrBcd = (std::filesystem::is_regular_file(mbrBcdPath, ecMbr) && !ecMbr);
                    bool prepMbrOk = hasExistingMbrBcd
                        ? disk::refreshMbrBootFiles(sourceWinPath, espLetter, &mbrInitErr)
                        : disk::initializeCleanWindowsMbr(sourceWinPath, espLetter, &mbrInitErr);
                    vhdGuard.detach();
                    autoBootSrc.mountGuard.unmount();
                    espGuard.unmount();
                    if (prepMbrOk) {
                        auto& bcdMgr = bcd::BcdManager::instance();
                        const auto prevSnap = bcdMgr.getStoreSelection();
                        bool openedMbr = bcdMgr.selectExternalMbrStore(targetEsp.volumeDevicePath,
                                                                       static_cast<int>(espDiskNum),
                                                                       static_cast<int>(espPartNum));
                        if (openedMbr) {
                            bool isWin7 = core::hasExtensionIgnoreCase(normRel, L".vhd");
                            std::wstring entryName = std::filesystem::path(normRel).stem().wstring();
                            if (entryName.empty()) entryName = L"Windows VHDX";
                            std::wstring newGuid;
                            scOk = bcdMgr.addVhdxBootEntry(entryName, normRel, true, 0, newGuid, isWin7);
                            if (scOk) {
                                bcdMgr.setTimeout(10);
                            }
                            bcdMgr.restoreStoreSelection(prevSnap);
                        } else {
                            mbrInitErr = bcdMgr.getLastStoreError();
                        }
                    }
                }
                if (scOk) {
                    showModalMessage(L"Success",
                                     fwTag + L" Boot files installed onto Disk " + std::to_wstring(espDiskNum) + L"!\n"
                                     L"Added auto-locating startup entry for: " + normRel,
                                     Color::GREEN);

                    // Find data partition drive letter on target disk if any
                    wchar_t preferDataDrive = 0;
                    for (const auto& p : d.partitions) {
                        if (!p.isEsp && p.currentDriveLetter != 0) {
                            preferDataDrive = p.currentDriveLetter;
                            break;
                        }
                    }
                    checkAndPromptReadOnlyVhd(normRel, preferDataDrive);
                } else {
                    showModalMessage(L"Error",
                                     mbrInitErr.empty()
                                         ? (L"Failed to install " + fwTag + L" Boot files. See vhdbootmgr.log.")
                                         : mbrInitErr,
                                     Color::RED);
                }
                espGuard.unmount();
                disks = disk::enumerateDisks();
                int idx = findDiskIndexByNumber(disks, targetDiskNum);
                selected = (idx >= 0) ? idx : 0;
            }
            break;
        default:
            break;
        }
    }
}

} // namespace ui
