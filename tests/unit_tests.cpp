#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>
#include <windows.h>

#include "core/utils.hpp"
#include "core/guards.hpp"
#include "core/proc.hpp"
#include "core/sysinfo.hpp"
#include "core/logger.hpp"
#include "core/validator.hpp"
#include "ui/menus.hpp"
#include "disk/disk_mgr.hpp"
#include "bcd/bcd_mgr.hpp"
#include "os/dism_mgr.hpp"
#include "os/unattend.hpp"
#include "os/reg_off.hpp"
#include "vhdx/vhdx_mgr.hpp"

namespace {

int gFailures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++gFailures;
    }
}

#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

struct TempDirScope {
    std::filesystem::path dir;
    ~TempDirScope() {
        std::error_code de;
        if (!dir.empty()) std::filesystem::remove_all(dir, de);
    }
};

void testCoreUtils() {
    CHECK(core::sanitizeCliArgText(L"foo\\ \\", L"fb") == L"foo");
    CHECK(core::sanitizeCliArgText(L"\"hello\r\n\\\\\"", L"fb") == L"hello");
    CHECK(core::sanitizeCliArgText(L"   \\\\  ", L"fallback") == L"fallback");

    uint64_t val = 0;
    CHECK(core::parseBoundedUint64(L"1024", 16, 4096, val) && val == 1024);
    CHECK(!core::parseBoundedUint64(L"15", 16, 4096, val));
    CHECK(!core::parseBoundedUint64(L"4097", 16, 4096, val));
    CHECK(!core::parseBoundedUint64(L"12abc", 1, 99999, val));
}

void testDiskLabelsShrinkAndBitLocker() {
    CHECK(disk::sanitizeVolumeLabel(L"A:B\\C/D\"E", L"FALLBACK", 32) == L"ABCDE");
    CHECK(disk::sanitizeVolumeLabel(L"<>|", L"VHD_OS", 32) == L"VHD_OS");

    // Verify FAT32 11-byte ACP cap works cleanly even for multi-byte CJK labels
    std::wstring fatLabel = disk::sanitizeVolumeLabel(L"\x4E2D\x6587\x6D4B\x8BD5\x6807\x7B7E_EXTRA", L"SYS", 11);
    int acpBytes = WideCharToMultiByte(CP_ACP, 0, fatLabel.c_str(), static_cast<int>(fatLabel.size()),
                                       nullptr, 0, nullptr, nullptr);
    CHECK(!fatLabel.empty());
    CHECK(acpBytes > 0 && acpBytes <= 11);

    CHECK(disk::parseDiskpartShrinkMaxMb(L"The maximum number of reclaimable bytes is: 123456 MB") == 123456ULL);
    CHECK(disk::parseDiskpartShrinkMaxMb(L"No shrinkable space") == 0ULL);

    CHECK(disk::isValidBitLockerRecoveryPassword(L"123456-123456-123456-123456-123456-123456-123456-123456"));
    CHECK(disk::isValidBitLockerRecoveryPassword(L"123456 123456 123456 123456 123456 123456 123456 123456"));
    CHECK(!disk::isValidBitLockerRecoveryPassword(L"12345a-123456-123456-123456-123456-123456-123456-123456"));
    CHECK(!disk::isValidBitLockerRecoveryPassword(L"123456-123456-123456-123456-123456-123456-123456-12345"));
    CHECK(!disk::isValidBitLockerRecoveryPassword(L"123456-123456-123456-123456-123456-123456-123456-1234567"));
}

void testPartitionPlannerMbrExtendAndFat32() {
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    disk::PhysicalDiskInfo mbrDisk;
    mbrDisk.diskNumber = 1;
    mbrDisk.model = L"Test MBR Disk";
    mbrDisk.sizeBytes = 60000ULL * kMiB; // ~60 GB
    mbrDisk.partStyle = disk::PartitionStyle::MBR;
    mbrDisk.mbrPrimarySlotCount = 2; // 1 primary + 1 extended container

    disk::PartitionInfo p1;
    p1.partitionNumber = 1;
    p1.startingOffset = 1ULL * kMiB;
    p1.partitionLength = 10000ULL * kMiB;
    p1.fsSig = core::FilesystemSignature::NTFS;
    p1.fsLabel = L"NTFS";
    p1.mbrPartitionType = 0x07;
    mbrDisk.partitions.push_back(p1);

    // 1000 MiB unallocated gap from [10001 MiB, 11001 MiB) before extended container at [11001 MiB, 15001 MiB)
    mbrDisk.mbrExtendedContainers.push_back({11001ULL * kMiB, 4000ULL * kMiB});
    disk::PartitionInfo logPart;
    logPart.partitionNumber = 2;
    logPart.startingOffset = 11002ULL * kMiB;
    logPart.partitionLength = 3999ULL * kMiB;
    logPart.fsSig = core::FilesystemSignature::NTFS;
    logPart.fsLabel = L"NTFS";
    logPart.mbrPartitionType = 0x07;
    logPart.isLogical = true;
    mbrDisk.partitions.push_back(logPart);

    // Remaining gap after extended container [15001 MiB .. 60000 MiB) > 32768 MiB
    auto gaps = disk::calculateUnallocatedGaps(mbrDisk.sizeBytes, mbrDisk.partStyle,
                                              mbrDisk.partitions, 16ULL * kMiB,
                                              mbrDisk.mbrExtendedContainers);
    CHECK(gaps.size() >= 2);

    // EXTEND_NTFS: 1000 MiB trailing gap allows 999 MiB (trailMb - 1), rejects 1000 MiB explicit
    {
        disk::PartitionPlan plan;
        plan.diskNumber = 1;
        plan.style = disk::PartitionStyle::MBR;
        disk::PlannedPartitionOp op;
        op.type = disk::PlannedOpType::EXTEND_NTFS;
        op.displayPartNumber = 1;
        op.targetStartOffset = p1.startingOffset;
        op.sizeMb = 1000ULL;
        op.claimMaxGap = false;
        plan.steps.push_back(op);
        auto simTooBig = disk::simulatePartitionPlan(mbrDisk, plan);
        CHECK(!simTooBig.valid);

        plan.steps[0].sizeMb = 999ULL;
        auto simValid = disk::simulatePartitionPlan(mbrDisk, plan);
        CHECK(simValid.valid);
    }

    // FAT32 CREATE_IN_GAP boundary: 32769 MiB must fail, 32768 MiB must pass
    {
        disk::PartitionPlan plan;
        plan.diskNumber = 1;
        plan.style = disk::PartitionStyle::MBR;
        disk::PlannedPartitionOp op;
        op.type = disk::PlannedOpType::CREATE_IN_GAP;
        op.targetStartOffset = 15001ULL * kMiB;
        op.targetGapLength = 40000ULL * kMiB;
        op.createRole = disk::CustomPartRole::BASIC_DATA_FAT32;
        op.sizeMb = 32769ULL;
        plan.steps.push_back(op);
        auto simBadFat = disk::simulatePartitionPlan(mbrDisk, plan);
        CHECK(!simBadFat.valid);

        plan.steps[0].sizeMb = 32768ULL;
        auto simOkFat = disk::simulatePartitionPlan(mbrDisk, plan);
        CHECK(simOkFat.valid);
    }
}

void testBcdParserMultilingual() {
    // 1. Standard English BCD output with toolsdisplayorder
    {
        std::wstring bootMgrOut =
            L"Windows Boot Manager\n"
            L"--------------------\n"
            L"identifier              {bootmgr}\n"
            L"device                  partition=\\Device\\HarddiskVolume1\n"
            L"description             Windows Boot Manager\n"
            L"default                 {11111111-1111-1111-1111-111111111111}\n"
            L"displayorder            {11111111-1111-1111-1111-111111111111}\n"
            L"toolsdisplayorder       {memdiag}\n"
            L"timeout                 10\n";
        std::wstring osOut =
            L"Windows Boot Loader\n"
            L"-------------------\n"
            L"identifier              {11111111-1111-1111-1111-111111111111}\n"
            L"device                  vhd=[locate]\\vhd\\win11.vhdx\n"
            L"path                    \\Windows\\System32\\winload.efi\n"
            L"description             Win11 VHDX\n"
            L"osdevice                vhd=[locate]\\vhd\\win11.vhdx\n"
            L"systemroot              \\Windows\n";

        bcd::BcdBootMgr mgr;
        std::vector<bcd::BcdEntry> entries;
        CHECK(bcd::BcdManager::parseEnumOutput(bootMgrOut, osOut, mgr, entries));
        CHECK(mgr.timeout == 10);
        CHECK(mgr.defaultGuid == L"{11111111-1111-1111-1111-111111111111}");
        CHECK(mgr.displayOrder.size() == 1 && mgr.displayOrder[0] == mgr.defaultGuid);
        CHECK(entries.size() == 1 && entries[0].isVhd && entries[0].isLocate);
    }

    // 2. Korean single-space long ignored keys (toolsdisplayorder / resumeobject must NOT leak)
    {
        std::wstring koBootMgr =
            L"Windows Boot Manager\n"
            L"--------------------\n"
            L"identifier {bootmgr}\n"
            L"\xB2E4\xC2DC \xC2DC\xC791 \xAC1C\xCCB4 {33333333-3333-3333-3333-333333333333}\n"
            L"\xB3C4\xAD6C \xD45C\xC2DC \xC21C\xC11C {44444444-4444-4444-4444-444444444444}\n"
            L"\xAE30\xBCF8\xAC12 {22222222-2222-2222-2222-222222222222}\n"
            L"\xD45C\xC2DC \xC21C\xC11C {22222222-2222-2222-2222-222222222222}\n"
            L"\xC81C\xD55C \xC2DC\xAC04 7\n";
        std::wstring koOs =
            L"Windows Boot Loader\n"
            L"-------------------\n"
            L"identifier {22222222-2222-2222-2222-222222222222}\n"
            L"description Korean Test OS\n";
        bcd::BcdBootMgr mgr;
        std::vector<bcd::BcdEntry> entries;
        CHECK(bcd::BcdManager::parseEnumOutput(koBootMgr, koOs, mgr, entries));
        CHECK(mgr.timeout == 7);
        CHECK(mgr.defaultGuid == L"{22222222-2222-2222-2222-222222222222}");
        CHECK(mgr.displayOrder.size() == 1 && mgr.displayOrder[0] == mgr.defaultGuid);
    }

    // 3. Turkish / Czech / Dutch multi-word ignored keys
    {
        std::wstring mixedBootMgr =
            L"Windows Boot Manager\n"
            L"--------------------\n"
            L"identifier {bootmgr}\n"
            L"s\x00FC" L"rd\x00FCrme nesnesi {55555555-5555-5555-5555-555555555555}\n"
            L"objekt obnoven\x00ED {66666666-6666-6666-6666-666666666666}\n"
            L"volgorde weergave hulpprogramma's {77777777-7777-7777-7777-777777777777}\n"
            L"default {88888888-8888-8888-8888-888888888888}\n"
            L"displayorder {88888888-8888-8888-8888-888888888888}\n";
        std::wstring mixedOs =
            L"Windows Boot Loader\n"
            L"-------------------\n"
            L"identifier {88888888-8888-8888-8888-888888888888}\n"
            L"description MultiLang OS\n";
        bcd::BcdBootMgr mgr;
        std::vector<bcd::BcdEntry> entries;
        CHECK(bcd::BcdManager::parseEnumOutput(mixedBootMgr, mixedOs, mgr, entries));
        CHECK(mgr.defaultGuid == L"{88888888-8888-8888-8888-888888888888}");
        CHECK(mgr.displayOrder.size() == 1 && mgr.displayOrder[0] == mgr.defaultGuid);
    }

    CHECK(bcd::BcdManager::isValidIdentifier(L"{11111111-1111-1111-1111-111111111111}"));
    CHECK(bcd::BcdManager::isValidIdentifier(L"{bootmgr}"));
    CHECK(!bcd::BcdManager::isValidIdentifier(L"{bad space}"));
    CHECK(!bcd::BcdManager::isValidIdentifier(L"no-braces"));
    CHECK(!bcd::BcdManager::isValidIdentifier(L"{}"));
    CHECK(bcd::BcdManager::isProtectedIdentifier(L"{current}"));
    CHECK(bcd::BcdManager::isProtectedIdentifier(L"{bootmgr}"));
}

void testDismParsers() {
    CHECK(dism::DismManager::parseProgressPercent(L"[===== 45.5% =====]") == 45.5);
    CHECK(dism::DismManager::parseProgressPercent(L"Applying 12,5%") == 12.5);
    CHECK(dism::DismManager::parseProgressPercent(L"100.0%") == 100.0);
    CHECK(dism::DismManager::parseProgressPercent(L"Version: 10.0.22621.1") < 0.0);

    CHECK(dism::DismManager::buildSwmArg(L"C:\\iso\\install.wim").empty());
    CHECK(dism::DismManager::buildSwmArg(L"\"C:\\nonexistent_dir\\win11.swm\"") ==
          L" /SWMFile:\"C:\\nonexistent_dir\\win11.swm\"");
    CHECK(dism::DismManager::buildSwmArg(L"C:\\nonexistent_dir\\install1.swm") ==
          L" /SWMFile:\"C:\\nonexistent_dir\\install*.swm\"");
    CHECK(dism::DismManager::buildSwmArg(L"\"C:\\nonexistent_dir\\install01.swm\"") ==
          L" /SWMFile:\"C:\\nonexistent_dir\\install*.swm\"");
}

void testUnattendAndRegOffHelpers() {
    unattend::UnattendOptions opt;
    opt.computerName = L"  MY-PC&1  ";
    opt.timeZone = L"  UTC  ";
    opt.adminUsername = L"Admin";
    std::wstring xml = unattend::UnattendGenerator::generateXml(opt);
    CHECK(xml.find(L"<ComputerName>MY-PC&amp;1</ComputerName>") != std::wstring::npos);
    CHECK(xml.find(L"<TimeZone>UTC</TimeZone>") != std::wstring::npos);

    opt.computerName = L"   ";
    opt.timeZone = L"   ";
    std::wstring xmlTrim = unattend::UnattendGenerator::generateXml(opt);
    CHECK(xmlTrim.find(L"<ComputerName>") == std::wstring::npos);
    CHECK(xmlTrim.find(L"<TimeZone>") == std::wstring::npos);

    CHECK(regoff::classifyTargetOs(6, 1, 7601) == regoff::TargetOsGeneration::WINDOWS_7);
    CHECK(regoff::classifyTargetOs(6, 3, 9600) == regoff::TargetOsGeneration::WINDOWS_8);
    CHECK(regoff::classifyTargetOs(10, 0, 19045) == regoff::TargetOsGeneration::WINDOWS_10);
    CHECK(regoff::classifyTargetOs(10, 0, 22631) == regoff::TargetOsGeneration::WINDOWS_11_21H2_23H2);
    CHECK(regoff::classifyTargetOs(10, 0, 26100) == regoff::TargetOsGeneration::WINDOWS_11_24H2_PLUS);
    CHECK(regoff::classifyTargetOs(11, 0, 28000) == regoff::TargetOsGeneration::WINDOWS_11_24H2_PLUS);

    CHECK(regoff::sanitizeComputerName(L"  my_host!1234567890  ") == L"MY-HOST12345678");
    CHECK(regoff::sanitizeComputerName(L"***") == L"WIN-VHD");
    CHECK(!regoff::isVolumeHibernatedOrSuspended(0));
    CHECK(!regoff::isVolumeHibernatedOrSuspended(L'1'));
}

void testV2WinPeHardening() {
    // 1. PE executable architecture check against self binary + bogus paths
    wchar_t selfExe[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, selfExe, MAX_PATH) > 0) {
        CHECK(core::isPeExecutableCompatibleWithHost(selfExe));
    }
    CHECK(!core::isPeExecutableCompatibleWithHost(L"C:\\nonexistent_vhdbootmgr_missing_pe.exe"));

    // 2. Dynamic Disk (0x42 / GPT LDM) and unmapped System Disk safety guards
    {
        disk::PhysicalDiskInfo ldmDisk;
        ldmDisk.diskNumber = 3;
        ldmDisk.model = L"Dynamic Disk";
        ldmDisk.sizeBytes = 100000ULL * 1048576ULL;
        ldmDisk.partStyle = disk::PartitionStyle::MBR;
        ldmDisk.isDynamicDisk = true;

        disk::PartitionInfo ldmPart;
        ldmPart.partitionNumber = 1;
        ldmPart.startingOffset = 1048576ULL;
        ldmPart.partitionLength = 50000ULL * 1048576ULL;
        ldmPart.mbrPartitionType = 0x42;
        ldmDisk.partitions.push_back(ldmPart);

        CHECK(disk::isLinuxOrForeignPartition(ldmPart));
        auto val = disk::validatePartitionMutationSafety(ldmDisk, ldmPart);
        CHECK(!val.allowed);
        CHECK(val.blockReason.find(L"DYNAMIC DISK") != std::wstring::npos);

        disk::PartitionPlan plan;
        plan.diskNumber = 3;
        plan.style = disk::PartitionStyle::MBR;
        disk::PlannedPartitionOp delOp;
        delOp.type = disk::PlannedOpType::DELETE_PART;
        delOp.displayPartNumber = 1;
        delOp.targetStartOffset = ldmPart.startingOffset;
        plan.steps.push_back(delOp);
        CHECK(!disk::simulatePartitionPlan(ldmDisk, plan).valid);
    }

    {
        disk::PhysicalDiskInfo sysDisk;
        sysDisk.diskNumber = 4;
        sysDisk.sizeBytes = 100000ULL * 1048576ULL;
        sysDisk.partStyle = disk::PartitionStyle::MBR;
        sysDisk.isSystemOrBoot = true;
        disk::PartitionInfo unmappedPart;
        unmappedPart.partitionNumber = 2;
        unmappedPart.startingOffset = 500ULL * 1048576ULL;
        unmappedPart.partitionLength = 50000ULL * 1048576ULL;
        unmappedPart.mbrPartitionType = 0x07;
        auto val = disk::validatePartitionMutationSafety(sysDisk, unmappedPart);
        CHECK(!val.allowed);
        CHECK(val.blockReason.find(L"SYSTEM DISK") != std::wstring::npos);
    }

    // 3. Logical partition inside Extended container allowed even when all 4 MBR primary slots are used
    {
        constexpr uint64_t kMiB = 1048576ULL;
        disk::PhysicalDiskInfo mbrFull;
        mbrFull.diskNumber = 5;
        mbrFull.sizeBytes = 60000ULL * kMiB;
        mbrFull.partStyle = disk::PartitionStyle::MBR;
        mbrFull.mbrPrimarySlotCount = 4;
        mbrFull.mbrExtendedContainers.push_back({ 20000ULL * kMiB, 30000ULL * kMiB });
        disk::PartitionInfo prim1;
        prim1.partitionNumber = 1;
        prim1.startingOffset = 1ULL * kMiB;
        prim1.partitionLength = 10000ULL * kMiB;
        prim1.mbrPartitionType = 0x07;
        mbrFull.partitions.push_back(prim1);

        auto gaps = disk::calculateUnallocatedGaps(mbrFull.sizeBytes, mbrFull.partStyle,
                                                  mbrFull.partitions, 16ULL * kMiB,
                                                  mbrFull.mbrExtendedContainers);
        bool foundExtGap = false;
        uint64_t extGapOff = 0;
        for (const auto& g : gaps) {
            if (g.startingOffset >= 20000ULL * kMiB && g.startingOffset < 50000ULL * kMiB) {
                foundExtGap = true;
                extGapOff = g.startingOffset;
                break;
            }
        }
        CHECK(foundExtGap);
        disk::PartitionPlan plan;
        plan.diskNumber = 5;
        plan.style = disk::PartitionStyle::MBR;
        disk::PlannedPartitionOp mkLogical;
        mkLogical.type = disk::PlannedOpType::CREATE_IN_GAP;
        mkLogical.targetStartOffset = extGapOff;
        mkLogical.sizeMb = 1024;
        mkLogical.createRole = disk::CustomPartRole::BASIC_DATA_NTFS;
        mkLogical.volumeLabel = L"LOGICAL_D";
        plan.steps.push_back(mkLogical);
        CHECK(disk::simulatePartitionPlan(mbrFull, plan).valid);
    }

    // 4. BCD ramdisk= detection & Czech/Turkish Yes values
    {
        std::wstring peBootMgr =
            L"Windows Boot Manager\n"
            L"--------------------\n"
            L"identifier              {bootmgr}\n"
            L"timeout                 5\n";
        std::wstring peOs =
            L"Windows Boot Loader\n"
            L"-------------------\n"
            L"identifier              {33333333-3333-3333-3333-333333333333}\n"
            L"device                  ramdisk=[boot]\\sources\\boot.wim,{ramdiskoptions}\n"
            L"description             Windows Setup\n"
            L"detecthal               Ano\n";
        bcd::BcdBootMgr mgr;
        std::vector<bcd::BcdEntry> entries;
        CHECK(bcd::BcdManager::parseEnumOutput(peBootMgr, peOs, mgr, entries));
        CHECK(entries.size() == 1);
        if (!entries.empty()) {
            CHECK(entries[0].isRamdisk);
            CHECK(entries[0].detectHal);
        }
    }

    // 5. Unattend ComputerName == adminUsername collision prevention + UNC block
    CHECK(unattend::UnattendGenerator::hasComputerUserNameCollision(L"Admin", L"admin"));
    CHECK(!unattend::UnattendGenerator::hasComputerUserNameCollision(L"WORKSTATION", L"Admin"));
    {
        unattend::UnattendOptions colOpt;
        colOpt.computerName = L"Admin";
        colOpt.adminUsername = L"Admin";
        std::wstring xml = unattend::UnattendGenerator::generateXml(colOpt);
        CHECK(xml.find(L"<ComputerName>Admin-PC</ComputerName>") != std::wstring::npos);
    }
    CHECK(!vhdx::VhdxManager::validateHostVolumeForPath(L"\\\\server\\share\\vhd\\test.vhdx", 16ULL * 1048576ULL));
}

void testSysInfoSignatures() {
    auto zeroBuf = []() { return std::vector<uint8_t>(0x10100u, 0); };

    // Too small (< 512 bytes) -> UNKNOWN
    {
        std::vector<uint8_t> smallBuf(511, 0);
        std::memcpy(smallBuf.data() + 3, "NTFS    ", 8);
        CHECK(core::classifyFilesystemSignatureBuffer(smallBuf.data(), smallBuf.size()) ==
              core::FilesystemSignature::UNKNOWN);
    }
    // BitLocker overrides NTFS OEM check when -FVE-FS- is present
    {
        auto b = zeroBuf();
        std::memcpy(b.data() + 3, "-FVE-FS-", 8);
        CHECK(core::classifyFilesystemSignatureBuffer(b.data(), b.size()) ==
              core::FilesystemSignature::BITLOCKER);
    }
    // XFS ("XFSB" at 0x0)
    {
        auto b = zeroBuf();
        std::memcpy(b.data(), "XFSB", 4);
        CHECK(core::classifyFilesystemSignatureBuffer(b.data(), b.size()) ==
              core::FilesystemSignature::XFS);
    }
    // NTFS ("NTFS    " at 0x3)
    {
        auto b = zeroBuf();
        std::memcpy(b.data() + 3, "NTFS    ", 8);
        CHECK(core::classifyFilesystemSignatureBuffer(b.data(), b.size()) ==
              core::FilesystemSignature::NTFS);
    }
    // exFAT ("EXFAT   " at 0x3)
    {
        auto b = zeroBuf();
        std::memcpy(b.data() + 3, "EXFAT   ", 8);
        CHECK(core::classifyFilesystemSignatureBuffer(b.data(), b.size()) ==
              core::FilesystemSignature::EXFAT);
    }
    // FAT32 ("FAT32   " at 0x52)
    {
        auto b = zeroBuf();
        std::memcpy(b.data() + 0x52, "FAT32   ", 8);
        CHECK(core::classifyFilesystemSignatureBuffer(b.data(), b.size()) ==
              core::FilesystemSignature::FAT32);
    }
    // ext2/3/4 (LE 0xEF53 at 0x438)
    {
        auto b = zeroBuf();
        b[0x438] = 0x53;
        b[0x439] = 0xEF;
        CHECK(core::classifyFilesystemSignatureBuffer(b.data(), b.size()) ==
              core::FilesystemSignature::EXT_FS);
    }
    // Linux Swap ("SWAPSPACE2" at 0xFF6)
    {
        auto b = zeroBuf();
        std::memcpy(b.data() + 0xFF6, "SWAPSPACE2", 10);
        CHECK(core::classifyFilesystemSignatureBuffer(b.data(), b.size()) ==
              core::FilesystemSignature::LINUX_SWAP);
    }
    // Btrfs ("_BHRfS_M" at 0x10040)
    {
        auto b = zeroBuf();
        std::memcpy(b.data() + 0x10040, "_BHRfS_M", 8);
        CHECK(core::classifyFilesystemSignatureBuffer(b.data(), b.size()) ==
              core::FilesystemSignature::BTRFS);
        // Truncated before 0x10048 must not match Btrfs
        CHECK(core::classifyFilesystemSignatureBuffer(b.data(), 0x10044) ==
              core::FilesystemSignature::UNKNOWN);
    }
}

void testUtilsLoggerAndPeCompat() {
    wchar_t drv = 0;
    CHECK(core::extractVhdRelativePath(L"[locate]\\vhd\\win11.vhdx", &drv, true) == L"vhd\\win11.vhdx");
    CHECK(drv == 0);
    drv = 0;
    CHECK(core::extractVhdRelativePath(L"vhd=[D:]\\vhd\\lab.vhd", &drv, true) == L"vhd\\lab.vhd");
    CHECK(drv == L'D');
    drv = 0;
    CHECK(core::extractVhdRelativePath(L"e:\\vhd\\win10.vhdx", &drv, true) == L"vhd\\win10.vhdx");
    CHECK(drv == L'E');
    CHECK(core::extractVhdRelativePath(L"\\\\server\\share\\vhd\\win11.vhdx").empty());

    // RAMDisk path guard & Log/Backup path routing
    CHECK(!core::isWinPeRamdiskPath(L""));
    CHECK(!core::isWinPeRamdiskPath(L"\\\\server\\share\\test.vhdx"));
    CHECK(core::Logger::selectLogPath(L"X:\\tools", L"D:\\Temp", true, true) == L"D:\\Temp\\vhdbootmgr.log");
    CHECK(core::Logger::selectLogPath(L"D:\\tools", L"X:\\Temp", true, true) == L"D:\\tools\\vhdbootmgr.log");
    CHECK(core::Logger::selectLogPath(L"C:\\ro", L"C:\\Temp", false, false) == L"C:\\Temp\\vhdbootmgr.log");

    // PE compatibility check against System32\cmd.exe and invalid files
    wchar_t sysDir[MAX_PATH] = {};
    UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
    CHECK(sysLen > 0);
    if (sysLen > 0) {
        std::wstring cmdExe = std::wstring(sysDir) + L"\\cmd.exe";
        CHECK(core::isPeExecutableCompatibleWithHost(cmdExe));
    }
    CHECK(!core::isPeExecutableCompatibleWithHost(L""));
    CHECK(!core::isPeExecutableCompatibleWithHost(L"C:\\nonexistent_vhdbootmgr_dir\\missing.exe"));

    // Excluding every ASCII drive letter forces selectSafeStagingDirectory() to return empty when allowRamdiskFallback=false
    std::vector<wchar_t> allLetters;
    for (wchar_t ch = L'A'; ch <= L'Z'; ++ch) allLetters.push_back(ch);
    std::wstring blockedStage = core::selectSafeStagingDirectory(
        L"$vhdbootmgr_unit_excl_test$", 1024ULL, 0, {}, allLetters, false);
    CHECK(blockedStage.empty());

    // Relative backslash path normalizer in extractVhdRelativePath / buildVhdDeviceTarget
    std::wstring devTarget;
    wchar_t detDrv = 0;
    CHECK(bcd::BcdManager::buildVhdDeviceTarget(L"\\vhd\\sandbox.vhdx", true, 0, devTarget, &detDrv));
    CHECK(devTarget == L"vhd=[locate]\\vhd\\sandbox.vhdx");
}

void testDismRegOffAndUnattendExtended() {
    std::error_code ec;
    std::filesystem::path tempBase = std::filesystem::temp_directory_path(ec);
    CHECK(!ec);
    std::filesystem::path tmpDir =
        tempBase / (L"vhdbootmgr_ut_dism_" + std::to_wstring(GetCurrentProcessId()));
    TempDirScope dirGuard{ tmpDir };

    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir / L"sources", ec);
    std::filesystem::create_directories(tmpDir / L"x64" / L"sources", ec);
    CHECK(!ec);

    auto touchFile = [](const std::filesystem::path& p) {
        std::ofstream f(p, std::ios::binary);
        f << "stub";
    };
    touchFile(tmpDir / L"sources" / L"boot.wim");
    touchFile(tmpDir / L"sources" / L"install.swm");
    touchFile(tmpDir / L"sources" / L"install2.swm");
    touchFile(tmpDir / L"sources" / L"win11.swm");
    touchFile(tmpDir / L"sources" / L"build25.swm");
    touchFile(tmpDir / L"x64" / L"sources" / L"install.wim");

    // SWM globbing preserves install*.swm while ignoring non-part stems
    std::wstring swmArg = dism::DismManager::buildSwmArg((tmpDir / L"sources" / L"install.swm").wstring());
    CHECK(swmArg.find(L"\\sources\\install*.swm") != std::wstring::npos);

    // Dual-arch image discovery skips boot.wim & install2.swm while preserving install.swm/win11.swm and x64\sources\install.wim
    auto rootImages = dism::DismManager::instance().findInstallImages(tmpDir.wstring());
    bool foundMainSwm = false;
    bool foundInstall2Swm = false;
    bool foundWin11Swm = false;
    bool foundX64Wim = false;
    bool foundBootWim = false;
    for (const auto& img : rootImages) {
        std::wstring low = core::toLower(img);
        if (low.find(L"boot.wim") != std::wstring::npos) foundBootWim = true;
        if (low.find(L"\\x64\\sources\\install.wim") != std::wstring::npos) foundX64Wim = true;
        if (low.find(L"\\sources\\install.swm") != std::wstring::npos) foundMainSwm = true;
        if (low.find(L"install2.swm") != std::wstring::npos) foundInstall2Swm = true;
        if (low.find(L"win11.swm") != std::wstring::npos) foundWin11Swm = true;
    }
    CHECK(foundMainSwm);
    CHECK(!foundInstall2Swm);
    CHECK(foundWin11Swm);
    CHECK(foundX64Wim);
    CHECK(!foundBootWim);

    // Offline registry subkey normalization
    CHECK(regoff::normalizeOfflineSubkey(L"HKLM\\SYSTEM\\CurrentControlSet\\Services\\UsbStor", false, L"ControlSet002") ==
          L"ControlSet002\\Services\\UsbStor");
    CHECK(regoff::normalizeOfflineSubkey(L"\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\OOBE", true, L"ControlSet001") ==
          L"Microsoft\\Windows\\CurrentVersion\\OOBE");
    CHECK(regoff::classifyTargetOs(10, 0, 19045) == regoff::TargetOsGeneration::WINDOWS_10);
    CHECK(regoff::classifyTargetOs(10, 0, 22631) == regoff::TargetOsGeneration::WINDOWS_11_21H2_23H2);
    CHECK(regoff::classifyTargetOs(10, 0, 26100) == regoff::TargetOsGeneration::WINDOWS_11_24H2_PLUS);

    // Truncated PE test via isPeExecutableCompatibleWithHost + Unattend collision/arch coverage
    std::filesystem::path badPe = tmpDir / L"bad.exe";
    touchFile(badPe);
    CHECK(!core::isPeExecutableCompatibleWithHost(badPe.wstring()));

    // Double-hyphen trailing trim when 15-char collision fallback shortens to "ABCDEFGHIJKL-PC"
    unattend::UnattendOptions colOpt;
    colOpt.computerName = L"12345678901-";
    colOpt.adminUsername = L"12345678901-";
    colOpt.architecture = L"arm64";
    colOpt.minimalOobeLocalAccountOnly = true;
    colOpt.bypassNro = true;
    std::wstring xmlMin = unattend::UnattendGenerator::generateXml(colOpt);
    CHECK(xmlMin.find(L"<ComputerName>12345678901-PC</ComputerName>") != std::wstring::npos);
    CHECK(xmlMin.find(L"<ComputerName>12345678901--PC</ComputerName>") == std::wstring::npos);
    CHECK(xmlMin.find(L"processorArchitecture=\"arm64\"") != std::wstring::npos);
    CHECK(xmlMin.find(L"<LocalAccounts>") != std::wstring::npos);
    CHECK(xmlMin.find(L"BypassNRO") != std::wstring::npos);
    CHECK(xmlMin.find(L"<AutoLogon>") == std::wstring::npos);
}

void testBcdAndDiskExtended() {
    CHECK(bcd::BcdManager::selectBackupsDirectory(L"X:\\tools", L"D:\\Temp", true, true) ==
          L"D:\\Temp\\vhdbootmgr_backups");
    CHECK(bcd::BcdManager::selectBackupsDirectory(L"D:\\tools", L"X:\\Temp", true, true) ==
          L"D:\\tools\\backups");
    CHECK(bcd::BcdManager::selectBackupsDirectory(L"C:\\ro", L"C:\\Temp", false, false) ==
          L"C:\\Temp\\vhdbootmgr_backups");

    // Rolling backup pruning preserves manual_*.bcd.bak files and keeps newest maxKeep auto backups
    std::error_code ec;
    std::filesystem::path bakDir =
        std::filesystem::temp_directory_path(ec) /
        (L"vhdbootmgr_ut_bak_" + std::to_wstring(GetCurrentProcessId()));
    TempDirScope bakGuard{ bakDir };
    std::filesystem::remove_all(bakDir, ec);
    std::filesystem::create_directories(bakDir, ec);
    CHECK(!ec);

    auto touch = [](const std::filesystem::path& p) {
        std::ofstream f(p, std::ios::binary);
        f << "bak";
    };
    std::filesystem::path manualBak = bakDir / L"manual_20260101_000000.bcd.bak";
    touch(manualBak);
    for (int i = 1; i <= 27; ++i) {
        std::wstring num = (i < 10) ? (L"0" + std::to_wstring(i)) : std::to_wstring(i);
        touch(bakDir / (L"bcd_20260101_000000_" + num + L".bcd.bak"));
    }
    size_t deleted = bcd::BcdManager::pruneBackupsInDir(bakDir.wstring(), 25);
    CHECK(deleted == 2);
    CHECK(std::filesystem::exists(manualBak, ec));
    CHECK(!std::filesystem::exists(bakDir / L"bcd_20260101_000000_01.bcd.bak", ec));
    CHECK(!std::filesystem::exists(bakDir / L"bcd_20260101_000000_02.bcd.bak", ec));
    CHECK(std::filesystem::exists(bakDir / L"bcd_20260101_000000_03.bcd.bak", ec));
    CHECK(std::filesystem::exists(bakDir / L"bcd_20260101_000000_27.bcd.bak", ec));

    // Locate path normalization & third-party EFI filtering
    CHECK(disk::normalizeLocateVhdPath(L"D:\\vhd\\Win11.vhdx") == L"\\vhd\\Win11.vhdx");
    auto thirdParty = disk::filterThirdPartyEfiFolderNames({
        L"Microsoft", L"Boot", L"ubuntu", L"systemd", L"rEFInd"
    });
    CHECK(thirdParty.size() == 3);
    if (thirdParty.size() == 3) {
        CHECK(thirdParty[0] == L"ubuntu");
        CHECK(thirdParty[1] == L"systemd");
        CHECK(thirdParty[2] == L"rEFInd");
    }

    // EBR 1 MiB sequential-logical gap reservation inside MBR extended container
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    disk::PhysicalDiskInfo extDisk;
    extDisk.diskNumber = 3;
    extDisk.sizeBytes = 1000ULL * kMiB;
    extDisk.partStyle = disk::PartitionStyle::MBR;
    extDisk.mbrPrimarySlotCount = 1;
    extDisk.mbrExtendedContainers.push_back({ 100ULL * kMiB, 400ULL * kMiB, 1 });
    disk::PartitionInfo lp;
    lp.partitionNumber = 2;
    lp.startingOffset = 101ULL * kMiB;
    lp.partitionLength = 100ULL * kMiB; // ends at 201 MiB; next logical needs 1 MiB EBR track -> starts 202 MiB
    lp.isLogical = true;
    lp.fsSig = core::FilesystemSignature::NTFS;
    lp.fsLabel = L"NTFS";
    lp.mbrPartitionType = 0x07;
    extDisk.partitions.push_back(lp);
    auto extGaps = disk::calculateUnallocatedGaps(extDisk.sizeBytes, extDisk.partStyle,
                                                  extDisk.partitions, 16ULL * kMiB,
                                                  extDisk.mbrExtendedContainers);
    bool found298Gap = false;
    for (const auto& g : extGaps) {
        if (g.startingOffset == 202ULL * kMiB && g.lengthBytes == 298ULL * kMiB) {
            found298Gap = true;
            break;
        }
    }
    CHECK(found298Gap);

    // Simulated MBR FORMAT_PART updates mbrPartitionType (0x0C for FAT32, 0x07 for NTFS)
    {
        disk::PhysicalDiskInfo mbrFmtDisk;
        mbrFmtDisk.diskNumber = 4;
        mbrFmtDisk.sizeBytes = 10000ULL * kMiB;
        mbrFmtDisk.partStyle = disk::PartitionStyle::MBR;
        mbrFmtDisk.mbrPrimarySlotCount = 1;
        disk::PartitionInfo mp;
        mp.partitionNumber = 1;
        mp.startingOffset = 1ULL * kMiB;
        mp.partitionLength = 4096ULL * kMiB;
        mp.mbrPartitionType = 0x07;
        mp.fsSig = core::FilesystemSignature::NTFS;
        mp.fsLabel = L"NTFS";
        mbrFmtDisk.partitions.push_back(mp);

        disk::PartitionPlan fmtPlan;
        fmtPlan.diskNumber = 4;
        fmtPlan.style = disk::PartitionStyle::MBR;
        disk::PlannedPartitionOp fop;
        fop.type = disk::PlannedOpType::FORMAT_PART;
        fop.displayPartNumber = 1;
        fop.targetStartOffset = mp.startingOffset;
        fop.formatTarget = disk::FormatPartitionTarget::FAT32_DATA;
        fmtPlan.steps.push_back(fop);
        auto simFmt = disk::simulatePartitionPlan(mbrFmtDisk, fmtPlan);
        CHECK(simFmt.valid);
        CHECK(!simFmt.projectedDisk.partitions.empty() &&
              simFmt.projectedDisk.partitions[0].mbrPartitionType == 0x0C);
    }

    // Bare-metal validator blocks WinPE Boot Media; per-partition safety blocks Dynamic Disks (LDM) and WinPE Boot Media
    {
        disk::PhysicalDiskInfo winpeDisk;
        winpeDisk.diskNumber = 5;
        winpeDisk.sizeBytes = 32000ULL * kMiB;
        winpeDisk.isWinPeBootMedia = true;
        CHECK(!disk::validateBareMetalTargetDisk(winpeDisk, {}).allowed);

        disk::PartitionInfo pTest;
        pTest.partitionNumber = 1;
        pTest.startingOffset = kMiB;
        pTest.partitionLength = 10000ULL * kMiB;
        CHECK(!disk::validatePartitionMutationSafety(winpeDisk, pTest, L"").allowed);

        disk::PhysicalDiskInfo dynDisk;
        dynDisk.diskNumber = 6;
        dynDisk.sizeBytes = 32000ULL * kMiB;
        dynDisk.isDynamicDisk = true;
        dynDisk.partitions.push_back(pTest);
        CHECK(!disk::validatePartitionMutationSafety(dynDisk, pTest, L"").allowed);
    }
}

void testV2StabilityAndWinPeRegressions() {
    // 1. HandleGuard & EmergencyRegistry lifecycle
    {
        HANDLE rPipe = INVALID_HANDLE_VALUE, wPipe = INVALID_HANDLE_VALUE;
        CHECK(CreatePipe(&rPipe, &wPipe, nullptr, 0));
        core::HandleGuard hg(rPipe);
        CHECK(hg.valid());
        HANDLE raw = hg.release();
        CHECK(!hg.valid() && raw == rPipe);
        CloseHandle(raw);
        CloseHandle(wPipe);

        std::wstring regName = L"ut_rec_" + std::to_wstring(GetCurrentProcessId());
        auto& er = core::EmergencyRegistry::instance();
        CHECK(er.registerMount({ core::MountRecord::Type::DRIVE_LETTER, regName, INVALID_HANDLE_VALUE, L"", 0, 0, L"" }));
        CHECK(er.isTracked(regName));
        CHECK(er.unregister(regName));
        CHECK(!er.isTracked(regName));
    }

    // 2. runProcess pipe stdout capture via System32 cmd.exe
    {
        wchar_t sysDir[MAX_PATH] = {};
        if (GetSystemDirectoryW(sysDir, MAX_PATH) > 0) {
            std::wstring cmdExe = std::wstring(L"\"") + sysDir + L"\\cmd.exe\" /c echo vhdbootmgr_v2_pipe_ok";
            auto pr = core::runProcess(cmdExe, L"", nullptr, 10000);
            CHECK(pr.exitCode == 0);
            CHECK(pr.stdoutStr.find(L"vhdbootmgr_v2_pipe_ok") != std::wstring::npos);
        }
    }

    // 3. Hiberfil signature check (WAKE clean vs HIBR/RSTR hibernated), UNC slashes & Volume GUID slash preservation
    {
        CHECK(!core::isHibernatedHiberfilHeader("WAKE", 4));
        CHECK(!core::isHibernatedHiberfilHeader("HIB", 3));
        CHECK(core::isHibernatedHiberfilHeader("HIBR", 4));
        CHECK(core::isHibernatedHiberfilHeader("hibr", 4));
        CHECK(core::isHibernatedHiberfilHeader("RSTR", 4));
        CHECK(core::isHibernatedHiberfilHeader("rstr", 4));

        CHECK(core::extractVhdRelativePath(L"\\\\\\server\\share\\vhd\\win11.vhdx").empty());
        CHECK(ui::isNetworkOrUncPath(L"//server/share/vhd"));
        CHECK(ui::isNetworkOrUncPath(L"\\\\server\\share\\vhd"));
        CHECK(!ui::isNetworkOrUncPath(L"\\\\.\\PhysicalDrive0"));
        CHECK(!ui::isNetworkOrUncPath(L"\\\\?\\C:\\vhd"));

        const std::wstring volRoot = L"\\\\?\\Volume{11111111-2222-3333-4444-555555555555}\\";
        CHECK(ui::stripFolderTrailingSlashes(volRoot) == volRoot);
        CHECK(ui::stripFolderTrailingSlashes(volRoot + L"vhd\\\\") == (volRoot + L"vhd"));
    }

    // 4. VhdxManager::normalizeSearchDirPath & relinkDifferencingParent missing paths
    {
        const std::wstring volRoot = L"\\\\?\\Volume{11111111-2222-3333-4444-555555555555}\\";
        CHECK(vhdx::VhdxManager::normalizeSearchDirPath(L"D:\\") == L"D:\\");
        CHECK(vhdx::VhdxManager::normalizeSearchDirPath(volRoot) == volRoot);
        CHECK(vhdx::VhdxManager::normalizeSearchDirPath(volRoot + L"\\vhd\\\\") == (volRoot + L"vhd"));

        std::wstring relinkErr;
        CHECK(!vhdx::VhdxManager::instance().relinkDifferencingParent(
            L"C:\\nonexistent_ut_child_a.vhdx", L"C:\\nonexistent_ut_parent_b.vhdx", &relinkErr));
        CHECK(relinkErr.find(L"itself") == std::wstring::npos);
    }

    // 5. Unattend empty-user "Admin" collision under minimalOobeLocalAccountOnly
    {
        unattend::UnattendOptions minCol;
        minCol.architecture = L"arm64";
        minCol.computerName = L"admin";
        minCol.adminUsername = L"";
        minCol.minimalOobeLocalAccountOnly = true;
        std::wstring xml = unattend::UnattendGenerator::generateXml(minCol);
        CHECK(xml.find(L"<ComputerName>admin-PC</ComputerName>") != std::wstring::npos);
        CHECK(xml.find(L"<Name>Admin</Name>") != std::wstring::npos);
    }

    // 6. Partition planner: MBR SHRINK_NTFS fsLabel match, [PLANNED] tag after delete-at-same-offset, 1 MiB EBR trailing gap
    {
        constexpr uint64_t kMiB = 1024ULL * 1024ULL;
        disk::PhysicalDiskInfo d;
        d.diskNumber = 9;
        d.sizeBytes = 20000ULL * kMiB;
        d.partStyle = disk::PartitionStyle::MBR;
        d.mbrPrimarySlotCount = 1;
        disk::PartitionInfo p1;
        p1.partitionNumber = 1;
        p1.startingOffset = 1ULL * kMiB;
        p1.partitionLength = 4096ULL * kMiB;
        p1.mbrPartitionType = 0x07;
        p1.fsSig = core::FilesystemSignature::UNKNOWN;
        p1.fsLabel = L"NTFS";
        d.partitions.push_back(p1);

        disk::PartitionPlan pShrink;
        pShrink.diskNumber = 9;
        pShrink.style = disk::PartitionStyle::MBR;
        disk::PlannedPartitionOp sop;
        sop.type = disk::PlannedOpType::SHRINK_NTFS;
        sop.displayPartNumber = 1;
        sop.targetStartOffset = p1.startingOffset;
        sop.sizeMb = 1024;
        pShrink.steps.push_back(sop);
        auto simShrink = disk::simulatePartitionPlan(d, pShrink);
        CHECK(simShrink.valid);
        CHECK(simShrink.projectedDisk.partitions[0].partitionLength == 3072ULL * kMiB);

        disk::PartitionPlan pDelCreate;
        pDelCreate.diskNumber = 9;
        pDelCreate.style = disk::PartitionStyle::MBR;
        disk::PlannedPartitionOp dop;
        dop.type = disk::PlannedOpType::DELETE_PART;
        dop.displayPartNumber = 1;
        dop.targetStartOffset = p1.startingOffset;
        pDelCreate.steps.push_back(dop);
        disk::PlannedPartitionOp cop;
        cop.type = disk::PlannedOpType::CREATE_IN_GAP;
        cop.createRole = disk::CustomPartRole::BASIC_DATA_NTFS;
        cop.sizeMb = 1024;
        pDelCreate.steps.push_back(cop);
        auto simDC = disk::simulatePartitionPlan(d, pDelCreate);
        CHECK(simDC.valid && simDC.projectedDisk.partitions.size() == 1);
        CHECK(simDC.projectedDisk.partitions[0].volumeDevicePath == L"[PLANNED]");

        // Extended container [100, 500) MiB: lp1 [101, 201), lp2 [252, 352) -> 50 MiB trailing gap (1 MiB EBR track before lp2)
        disk::PhysicalDiskInfo extD;
        extD.diskNumber = 10;
        extD.sizeBytes = 1000ULL * kMiB;
        extD.partStyle = disk::PartitionStyle::MBR;
        extD.mbrPrimarySlotCount = 1;
        extD.mbrExtendedContainers.push_back({ 100ULL * kMiB, 400ULL * kMiB, 1 });
        disk::PartitionInfo lp1, lp2;
        lp1.partitionNumber = 2; lp1.startingOffset = 101ULL * kMiB; lp1.partitionLength = 100ULL * kMiB; lp1.isLogical = true; lp1.mbrPartitionType = 0x07;
        lp2.partitionNumber = 3; lp2.startingOffset = 252ULL * kMiB; lp2.partitionLength = 100ULL * kMiB; lp2.isLogical = true; lp2.mbrPartitionType = 0x07;
        extD.partitions.push_back(lp1);
        extD.partitions.push_back(lp2);
        CHECK(disk::calculateContiguousTrailingGapBytes(extD, 2) == 50ULL * kMiB);
        extD.partitions[1].startingOffset = 202ULL * kMiB;
        CHECK(disk::calculateContiguousTrailingGapBytes(extD, 2) == 0ULL);
    }

    // 7. PreFlightValidator rejects UNC & missing paths
    {
        auto repUnc = core::PreFlightValidator::validateVhdx(L"\\\\server\\share\\win11.vhdx");
        CHECK(!repUnc.overallPass);
        auto repMiss = core::PreFlightValidator::validateVhdx(L"C:\\nonexistent_ut_pf\\missing.vhdx");
        CHECK(!repMiss.overallPass);
    }

    // 8. Shared cleanup helpers: extractProcessDetail, forceDeleteFile, cleanupHiveTransactionLogs
    {
        core::ProcessResult rErr;
        rErr.stdoutStr = L"out";
        rErr.stderrStr = L"  err detail \r\n";
        CHECK(core::extractProcessDetail(rErr) == L"err detail");
        core::ProcessResult rOut;
        rOut.stdoutStr = L"  out only  \n";
        CHECK(core::extractProcessDetail(rOut) == L"out only");

        std::error_code ecClean;
        TempDirScope tmpClean{
            std::filesystem::temp_directory_path(ecClean) /
            (L"vhdbootmgr_ut_clean_" + std::to_wstring(GetCurrentProcessId()))
        };
        std::filesystem::create_directories(tmpClean.dir, ecClean);
        std::wstring hive = (tmpClean.dir / L"BCD").wstring();
        for (const wchar_t* ext : { L"", L".LOG", L".LOG1", L".LOG2" }) {
            std::ofstream f(std::filesystem::path(hive + ext), std::ios::binary);
            f << "x";
            f.close();
            SetFileAttributesW((hive + ext).c_str(), FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN);
        }
        core::cleanupHiveTransactionLogs(hive);
        CHECK(std::filesystem::exists(hive, ecClean));
        CHECK(!std::filesystem::exists(hive + L".LOG", ecClean));
        CHECK(!std::filesystem::exists(hive + L".LOG1", ecClean));
        CHECK(!std::filesystem::exists(hive + L".LOG2", ecClean));
        CHECK(core::forceDeleteFile(hive));
        CHECK(!std::filesystem::exists(hive, ecClean));
        CHECK(core::forceDeleteFile(hive + L"_absent"));
    }

    // 9. BcdManager timeout bounds, localized BOOTMGR guard, path traversal rejection & hive validation
    {
        // Reject negative/whitespace-negative/overflow timeouts; ignore localized BOOTMGR description/device/path lines
        bcd::BcdBootMgr bmTimeoutBad;
        std::vector<bcd::BcdEntry> entsTimeoutBad;
        std::wstring badTimeoutBm =
            L"Windows-Start-Manager\n"
            L"---------------------\n"
            L"Bezeichner              {bootmgr}\n"
            L"Beschreibung            2026\n"
            L"Pfad                    \\EFI\\Microsoft\\Boot\\bootmgfw.efi\n"
            L"Standard                {current}\n"
            L"Anzeigeordnung          {current}\n"
            L"Zeitlimit                -5\n";
        std::wstring curOsOut =
            L"Windows-Startladeprogramm\n"
            L"-------------------------\n"
            L"Bezeichner              {11111111-1111-1111-1111-111111111111}\n"
            L"Beschreibung            Windows 11 Pro\n";
        CHECK(bcd::BcdManager::parseEnumOutput(
            badTimeoutBm, curOsOut, bmTimeoutBad, entsTimeoutBad, L"{11111111-1111-1111-1111-111111111111}"));
        CHECK(bmTimeoutBad.timeout == 30);
        CHECK(entsTimeoutBad.size() == 1);
        CHECK(entsTimeoutBad[0].isCurrent && entsTimeoutBad[0].isDefault);

        bcd::BcdBootMgr bmUnmappedTimeout;
        std::vector<bcd::BcdEntry> entsUnmapped;
        std::wstring unmappedBm =
            L"Windows Boot Manager\n"
            L"--------------------\n"
            L"Tunniste                {bootmgr}\n"
            L"Kuvaus                  2026\n"
            L"Oletus                  {11111111-1111-1111-1111-111111111111}\n"
            L"Aikakatkaisu            12\n";
        CHECK(bcd::BcdManager::parseEnumOutput(unmappedBm, curOsOut, bmUnmappedTimeout, entsUnmapped));
        CHECK(bmUnmappedTimeout.timeout == 12);
        CHECK(_wcsicmp(bmUnmappedTimeout.defaultGuid.c_str(), L"{11111111-1111-1111-1111-111111111111}") == 0);

        bcd::BcdBootMgr bmTimeoutOverflow;
        std::vector<bcd::BcdEntry> entsTimeoutOverflow;
        std::wstring overflowBm =
            L"Windows Boot Manager\n"
            L"--------------------\n"
            L"identifier              {bootmgr}\n"
            L"timeout                 4294967296\n";
        CHECK(bcd::BcdManager::parseEnumOutput(overflowBm, L"", bmTimeoutOverflow, entsTimeoutOverflow));
        CHECK(bmTimeoutOverflow.timeout == 30);

        bcd::BcdBootMgr bmTimeoutOk;
        std::vector<bcd::BcdEntry> entsTimeoutOk;
        std::wstring okBm =
            L"Windows Boot Manager\n"
            L"--------------------\n"
            L"identifier              {bootmgr}\n"
            L"timeout                 15\n";
        CHECK(bcd::BcdManager::parseEnumOutput(okBm, L"", bmTimeoutOk, entsTimeoutOk));
        CHECK(bmTimeoutOk.timeout == 15);

        // VHD device target path traversal / invalid character checks
        std::wstring tmpTarget;
        wchar_t tmpDrv = 0;
        CHECK(!bcd::BcdManager::buildVhdDeviceTarget(L"C:\\vhd\\..\\win11.vhdx", true, 0, tmpTarget));
        CHECK(!bcd::BcdManager::buildVhdDeviceTarget(L"..\\win11.vhdx", true, 0, tmpTarget));
        CHECK(!bcd::BcdManager::buildVhdDeviceTarget(L"C:\\vhd\\.\\win11.vhdx", true, 0, tmpTarget));
        CHECK(!bcd::BcdManager::buildVhdDeviceTarget(L"C:\\vhd\\bad:stream.vhdx", true, 0, tmpTarget));
        CHECK(!bcd::BcdManager::buildVhdDeviceTarget(L"C:\\vhd\\bad*name.vhdx", true, 0, tmpTarget));
        CHECK(!bcd::BcdManager::buildVhdDeviceTarget(L"C:\\vhd\\dir.\\win11.vhdx", true, 0, tmpTarget));
        CHECK(bcd::BcdManager::buildVhdDeviceTarget(L"E:\\.vhd\\win 11.vhdx", false, 0, tmpTarget, &tmpDrv));
        CHECK(tmpDrv == L'E');
        CHECK(tmpTarget == L"vhd=[E:]\\.vhd\\win 11.vhdx");

        // regf header & custom store / restore validation
        std::error_code ecBcd;
        TempDirScope tmpBcd{
            std::filesystem::temp_directory_path(ecBcd) /
            (L"vhdbootmgr_ut_bcd_" + std::to_wstring(GetCurrentProcessId()))
        };
        std::filesystem::create_directories(tmpBcd.dir, ecBcd);
        std::wstring badTxt = (tmpBcd.dir / L"not_bcd.txt").wstring();
        {
            std::ofstream f(std::filesystem::path(badTxt), std::ios::binary);
            f << "not a registry hive";
        }
        std::wstring shortRegf = (tmpBcd.dir / L"short_regf.bcd").wstring();
        {
            std::ofstream f(std::filesystem::path(shortRegf), std::ios::binary);
            f << "regf";
            for (int i = 0; i < 64; ++i) f.put('\0');
        }
        std::wstring fake512 = (tmpBcd.dir / L"fake_512.bcd").wstring();
        {
            std::ofstream f(std::filesystem::path(fake512), std::ios::binary);
            f << "regf";
            for (int i = 4; i < 512; ++i) f.put('\0');
        }
        CHECK(!bcd::BcdManager::isRegfHiveFile(badTxt));
        CHECK(!bcd::BcdManager::isRegfHiveFile(shortRegf));
        CHECK(bcd::BcdManager::isRegfHiveFile(fake512));

        auto& bcd = bcd::BcdManager::instance();
        CHECK(!bcd.selectCustomFileStore(badTxt));
        CHECK(!bcd.getLastStoreError().empty());
        CHECK(!bcd.selectCustomFileStore(shortRegf));
        CHECK(!bcd.selectCustomFileStore(fake512));
        CHECK(!bcd.restoreBackup(badTxt));
        CHECK(!bcd.restoreBackup(shortRegf));
        CHECK(!bcd.restoreBackup(fake512));
        CHECK(!bcd.selectExternalBootStore(L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\", -1, -1, false));
        CHECK(!bcd.getLastStoreError().empty());
        CHECK(bcd.selectActiveSystemStore());
        CHECK(bcd.getStoreType() == bcd::StoreType::ACTIVE_SYSTEM);
    }
}

int runAllTests() {
    testCoreUtils();
    testDiskLabelsShrinkAndBitLocker();
    testPartitionPlannerMbrExtendAndFat32();
    testBcdParserMultilingual();
    testDismParsers();
    testUnattendAndRegOffHelpers();
    testV2WinPeHardening();
    testSysInfoSignatures();
    testUtilsLoggerAndPeCompat();
    testDismRegOffAndUnattendExtended();
    testBcdAndDiskExtended();
    testV2StabilityAndWinPeRegressions();
    if (gFailures == 0) {
        std::cout << "All unit tests passed cleanly.\n";
        return 0;
    }
    std::cerr << gFailures << " unit test check(s) FAILED.\n";
    return 1;
}

} // namespace

#ifdef _MSC_VER
int main() {
    return runAllTests();
}
#else
int wmain() {
    return runAllTests();
}
#endif
