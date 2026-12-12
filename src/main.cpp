// ============================================================================
//  main.cpp  –  vhdbootmgr entry point
// ============================================================================
#include "core/guards.hpp"
#include "core/logger.hpp"
#include "core/sysinfo.hpp"
#include "core/utils.hpp"
#include "core/validator.hpp"
#include "disk/disk_mgr.hpp"
#include "vhdx/vhdx_mgr.hpp"
#include "ui/console.hpp"
#include "ui/menus.hpp"
#include "bcd/bcd_mgr.hpp"

#include <windows.h>
#include <exception>
#include <sstream>
#include <string>
#include <vector>

namespace {

void writeCliText(DWORD stdHandleId, const std::wstring& text) {
    if (text.empty()) return;
    HANDLE hOut = GetStdHandle(stdHandleId);
    if (!hOut || hOut == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    DWORD mode = 0;
    if (GetConsoleMode(hOut, &mode)) {
        if (WriteConsoleW(hOut, text.c_str(), static_cast<DWORD>(text.size()), &written, nullptr)) {
            return;
        }
    }
    int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return;
    std::string utf8(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), &utf8[0], needed, nullptr, nullptr);
    DWORD bw = 0;
    WriteFile(hOut, utf8.data(), static_cast<DWORD>(utf8.size()), &bw, nullptr);
}

std::wstring decodeExceptionMessage(const char* rawMsg) {
    if (!rawMsg || rawMsg[0] == '\0') {
        return L"";
    }
    std::string what(rawMsg);
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, what.c_str(), static_cast<int>(what.size()), nullptr, 0);
    UINT cp = CP_UTF8;
    if (len <= 0) {
        DWORD sysAcp = 1252;
        GetLocaleInfoW(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                       reinterpret_cast<LPWSTR>(&sysAcp), sizeof(sysAcp) / sizeof(wchar_t));
        cp = (sysAcp != 0 && sysAcp != CP_UTF8) ? sysAcp : CP_ACP;
        len = MultiByteToWideChar(cp, 0, what.c_str(), static_cast<int>(what.size()), nullptr, 0);
    }
    if (len <= 0) {
        return L"";
    }
    std::wstring wmsg(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(cp, 0, what.c_str(), static_cast<int>(what.size()), &wmsg[0], len);
    return wmsg;
}

void printCliUsage() {
    writeCliText(STD_OUTPUT_HANDLE,
        L"vhdbootmgr v1.0.0 - Windows Native-Boot VHDX & Disk Manager\n\n"
        L"Usage:\n"
        L"  vhdbootmgr.exe              Launch interactive 6-module TUI\n"
        L"  vhdbootmgr.exe --check      Run headless system/UEFI/tool preflight check\n"
        L"  vhdbootmgr.exe --diag       Print full diagnostic report and exit\n"
        L"  vhdbootmgr.exe --version    Print version string and exit\n"
        L"  vhdbootmgr.exe --help       Print this CLI usage summary\n");
}

int runHeadlessCheck(const core::SystemInfo& sysInfo) {
    bool allCriticalOk = true;
    const bool uefi = core::isUefiFirmware();
    const std::wstring arch = core::getHostArchitecture();
    const std::wstring exeDir = core::getExecutableDirectory();
    const std::wstring winRoot = core::getWindowsDriveRoot();

    std::wostringstream out;
    out << L"vhdbootmgr v1.0.0 -- Preflight Check\n"
        << L"====================================\n"
        << L"[PASS] Elevation    : Administrator\n"
        << L"[PASS] Environment  : "
        << (sysInfo.isWinPE ? L"Windows PE (MiniNT)"
                            : (sysInfo.isInsideVHDX ? L"Native-Boot VHDX" : L"Standard Windows"))
        << L" (" << (arch.empty() ? L"unknown" : arch) << L")\n"
        << L"[PASS] Firmware     : " << (uefi ? L"UEFI" : L"Legacy BIOS") << L"\n";

    std::vector<std::wstring> dismExtra;
    std::vector<std::wstring> bootsectExtra;
    std::vector<std::wstring> reagentcExtra;
    const std::wstring hostArchLower = core::toLower(arch);
    if (sysInfo.isWinPE) {
        dismExtra.push_back(winRoot + L"sources");
        if (!core::equalsIgnoreCase(winRoot, L"X:\\")) {
            dismExtra.push_back(L"X:\\sources");
        }
        bootsectExtra.push_back(winRoot + L"sources");
        bootsectExtra.push_back(L"X:\\sources");
        reagentcExtra.push_back(winRoot + L"sources");
        reagentcExtra.push_back(L"X:\\sources");
    }
    if (!exeDir.empty()) {
        bootsectExtra.push_back(exeDir);
        reagentcExtra.push_back(exeDir);
    }
    // Scan mounted volumes for setup media bootsect.exe (\boot\ & dual-arch \<arch>\boot\)
    {
        DWORD driveMask = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if ((driveMask & (1u << i)) == 0) continue;
            std::wstring drvRoot = std::wstring(1, static_cast<wchar_t>(L'A' + i)) + L":\\";
            if (sysInfo.isWinPE && core::equalsIgnoreCase(drvRoot, winRoot)) continue;
            if (hostArchLower == L"amd64" || hostArchLower == L"x64") {
                bootsectExtra.push_back(drvRoot + L"x64\\boot");
                bootsectExtra.push_back(drvRoot + L"amd64\\boot");
            } else if (hostArchLower == L"arm64") {
                bootsectExtra.push_back(drvRoot + L"arm64\\boot");
            } else if (hostArchLower == L"x86") {
                bootsectExtra.push_back(drvRoot + L"x86\\boot");
            }
            bootsectExtra.push_back(drvRoot + L"boot");
            bootsectExtra.push_back(drvRoot + L"sources");
        }
    }

    auto checkTool = [&](const wchar_t* name, const std::vector<std::wstring>& extra, bool critical, bool preferExtraFirst = false) {
        std::vector<std::wstring> searchDirs;
        if (preferExtraFirst) {
            searchDirs.insert(searchDirs.end(), extra.begin(), extra.end());
        }
        wchar_t sysDirBuf[MAX_PATH] = {};
        if (GetSystemDirectoryW(sysDirBuf, ARRAYSIZE(sysDirBuf)) > 0) {
            searchDirs.emplace_back(sysDirBuf);
        }
        if (!preferExtraFirst) {
            searchDirs.insert(searchDirs.end(), extra.begin(), extra.end());
        }

        std::wstring compatibleFound;
        std::wstring incompatibleFound;
        std::error_code ec;
        for (const auto& dir : searchDirs) {
            if (dir.empty()) continue;
            std::wstring cand = core::ensureTrailingBackslash(dir) + name;
            if (std::filesystem::is_regular_file(cand, ec) && !ec) {
                std::wstring quoted = L"\"" + cand + L"\"";
                if (core::isPeExecutableCompatibleWithHost(quoted)) {
                    compatibleFound = quoted;
                    break;
                }
                if (incompatibleFound.empty()) {
                    incompatibleFound = quoted;
                }
            }
        }
        if (!compatibleFound.empty()) {
            out << L"[PASS] Tool " << name << L": " << compatibleFound << L"\n";
        } else if (!incompatibleFound.empty()) {
            out << (critical ? L"[FAIL] Tool " : L"[WARN] Tool ") << name << L": " << incompatibleFound
                << L" (PE architecture incompatible with host)\n";
            if (critical) allCriticalOk = false;
        } else if (critical) {
            out << L"[FAIL] Tool " << name << L": MISSING\n";
            allCriticalOk = false;
        } else {
            out << L"[WARN] Tool " << name << L": not found (optional in WinPE)\n";
        }
    };

    checkTool(L"dism.exe", dismExtra, true, sysInfo.isWinPE);
    checkTool(L"diskpart.exe", {}, true);
    checkTool(L"bcdedit.exe", {}, true);
    checkTool(L"bcdboot.exe", {}, true);
    checkTool(L"reagentc.exe", reagentcExtra, false);
    checkTool(L"bootsect.exe", bootsectExtra, false);
    checkTool(L"manage-bde.exe", {}, false);
    if (sysInfo.isWinPE) {
        checkTool(L"wpeutil.exe", {}, false);
    }

    out << L"Result: " << (allCriticalOk ? L"READY" : L"MISSING CRITICAL TOOLS") << L"\n";
    writeCliText(STD_OUTPUT_HANDLE, out.str());
    return allCriticalOk ? 0 : 1;
}

int runHeadlessDiag(const core::SystemInfo& sysInfo, const std::wstring& logPath) {
    std::wostringstream out;
    out << L"vhdbootmgr v1.0.0 -- System & VHDX Diagnostics\n"
        << L"==============================================\n"
        << L"Environment : "
        << (sysInfo.isWinPE ? L"Windows PE (MiniNT)"
                            : (sysInfo.isInsideVHDX ? L"Native-Boot VHDX" : L"Standard Windows"))
        << L"\n";
    if (sysInfo.isInsideVHDX && !sysInfo.currentVHDXPath.empty()) {
        out << L"Active VHDX : " << sysInfo.currentVHDXPath << L"\n";
    }
    out << L"Firmware    : " << (core::isUefiFirmware() ? L"UEFI" : L"Legacy BIOS") << L"\n"
        << L"Arch        : " << core::getHostArchitecture() << L"\n"
        << L"Log File    : " << logPath << L"\n\n";

    auto disks = disk::enumerateDisks();
    bool anyOfflineDisk = false;
    out << L"Physical Disks (" << disks.size() << L"):\n";
    for (const auto& d : disks) {
        out << L"  Disk " << d.diskNumber << L": " << d.model
            << L" | " << d.getFormattedSize()
            << L" | " << d.getBusTypeString()
            << L" | " << d.getPartStyleString()
            << L" | Parts=" << d.partitions.size();
        if (d.isSystemOrBoot) out << L" [SYSTEM]";
        if (d.isWinPeBootMedia) out << L" [WINPE MEDIA]";
        if (d.isDynamicDisk) out << L" [DYNAMIC LDM]";
        if (d.isOffline) {
            out << L" [OFFLINE]";
            anyOfflineDisk = true;
        }
        out << L"\n";
    }
    if (anyOfflineDisk) {
        out << L"  Note: Offline disks do not expose volumes or VHDX files until brought online.\n";
    }

    auto esps = disk::enumerateBootStorePartitions(true);
    out << L"\nBoot Store Partitions (UEFI ESP / Legacy MBR) (" << esps.size() << L"):\n";
    for (const auto& esp : esps) {
        bool espOffline = false;
        for (const auto& dk : disks) {
            if (dk.diskNumber == esp.diskNumber && dk.isOffline) {
                espOffline = true;
                break;
            }
        }
        out << L"  Disk " << esp.diskNumber << L" Part " << esp.partitionNumber
            << (esp.isMbrBootStore ? L" [MBR]" : L" [ESP]")
            << L" (" << core::formatBytes(esp.sizeBytes) << L")"
            << (esp.currentDriveLetter ? (L" [" + std::wstring(1, esp.currentDriveLetter) + L":]") : (espOffline ? L" [OFFLINE]" : L" [Hidden]"))
            << (esp.isActiveLockedBcd ? L" [ACTIVE LOCKED BCD]" : L"")
            << L"\n";
    }

    auto& vMgr = vhdx::VhdxManager::instance();
    auto roots = vMgr.scanAndBuildTree();
    std::vector<std::shared_ptr<vhdx::VhdxNode>> flat;
    vMgr.flattenNodes(roots, flat);
    out << L"\nVirtual Disks (" << flat.size() << L"):\n";
    for (const auto& n : flat) {
        auto report = core::PreFlightValidator::validateVhdx(n->fullPath);
        out << L"  " << n->fullPath
            << L" [" << n->getTypeString() << L", " << n->getLinkStatusString() << L"]"
            << L" -> " << (report.overallPass ? L"READY" : L"PROBLEMS FOUND") << L"\n";
    }
    writeCliText(STD_OUTPUT_HANDLE, out.str());
    return 0;
}

} // namespace

int wmain(int argc, wchar_t* argv[])
{
    enum class CliMode { TUI, CHECK, DIAG };
    CliMode mode = CliMode::TUI;
    if (argc > 1) {
        std::wstring arg = core::toLower(core::trim(argv[1]));
        if (argc == 2 && (arg == L"--version" || arg == L"-v")) {
            writeCliText(STD_OUTPUT_HANDLE, L"vhdbootmgr v1.0.0\n");
            return 0;
        }
        if (argc == 2 && (arg == L"--help" || arg == L"-h" || arg == L"/?")) {
            printCliUsage();
            return 0;
        }
        if (argc == 2 && arg == L"--check") {
            mode = CliMode::CHECK;
        } else if (argc == 2 && arg == L"--diag") {
            mode = CliMode::DIAG;
        } else {
            writeCliText(STD_ERROR_HANDLE, L"Unknown or invalid arguments.\n\n");
            printCliUsage();
            return 1;
        }
    }

    // 1. Check elevation -------------------------------------------------------
    if (!core::checkElevation()) {
        writeCliText(STD_ERROR_HANDLE,
            L"ERROR: vhdbootmgr requires Administrator privileges.\n"
            L"Right-click and select 'Run as administrator'.\n");
        return 1;
    }

    // 2. Register Ctrl+C handler with RAII cleanup before CRT teardown -------
    SetConsoleCtrlHandler(core::consoleCtrlHandler, TRUE);
    struct CtrlHandlerCleanup {
        ~CtrlHandlerCleanup() noexcept { SetConsoleCtrlHandler(core::consoleCtrlHandler, FALSE); }
    } ctrlCleanup;

    // 3. Detect privileges/environment without disk writes for read-only CLI flags
    std::wstring exeDir = core::getExecutableDirectory();
    bool isWinPE = core::isWinPeEnvironment();
    bool isRamdiskExe = isWinPE && core::isWinPeRamdiskPath(exeDir);

    if (mode != CliMode::TUI) {
        core::Logger::instance().setConsoleEcho(false);
        if (!core::acquirePrivileges()) {
            LOG_WARN(L"Some privileges could not be acquired; certain features may be limited.");
        }
        try {
            auto sysInfo = core::detectEnvironment();
            if (mode == CliMode::CHECK) {
                return runHeadlessCheck(sysInfo);
            }
            std::wstring envTempDir = core::getWindowsDriveRoot() + L"Windows\\Temp\\";
            DWORD needed = GetTempPathW(0, nullptr);
            if (needed > 0) {
                std::vector<wchar_t> tmpBuf(static_cast<size_t>(needed) + 1, L'\0');
                DWORD written = GetTempPathW(needed + 1, tmpBuf.data());
                if (written > 0 && written <= needed) {
                    envTempDir.assign(tmpBuf.data(), written);
                }
            }
            bool exeLikelyWritable = !exeDir.empty();
            if (exeLikelyWritable) {
                std::wstring exeRoot = core::ensureTrailingBackslash(
                    std::filesystem::path(exeDir).root_path().wstring());
                if (GetDriveTypeW(exeRoot.c_str()) == DRIVE_CDROM) {
                    exeLikelyWritable = false;
                } else {
                    DWORD attrs = GetFileAttributesW(core::stripTrailingSlashes(exeDir).c_str());
                    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY)) {
                        exeLikelyWritable = false;
                    }
                }
            }
            std::wstring expectedLogPath = core::Logger::selectLogPath(exeDir, envTempDir, isWinPE, exeLikelyWritable);
            return runHeadlessDiag(sysInfo, expectedLogPath + L" (read-only --diag; not written)");
        } catch (const std::exception& e) {
            std::wstring wmsg = decodeExceptionMessage(e.what());
            writeCliText(STD_ERROR_HANDLE, L"Fatal error: " + wmsg + L"\n");
            return 2;
        } catch (...) {
            writeCliText(STD_ERROR_HANDLE, L"Fatal: unknown exception\n");
            return 2;
        }
    }

    // 4. Initialize logger for interactive TUI (fall back to %TEMP% on WinPE RAMDisk, empty exeDir, or read-only media)
    std::wstring tempPath = core::getTempDirectory();
    std::wstring logPath = core::Logger::selectLogPath(exeDir, tempPath, isWinPE, true);
    if (exeDir.empty() || isRamdiskExe) {
        core::Logger::instance().init(logPath);
    } else {
        core::Logger::instance().init(logPath, true);
        if (!core::Logger::instance().isInitialized()) {
            std::wstring failedPath = logPath;
            logPath = core::Logger::selectLogPath(exeDir, tempPath, isWinPE, false);
            core::Logger::instance().init(logPath);
            LOG_WARN(L"Exe directory is read-only/unwritable (" + failedPath + L"); switched log to: " + logPath);
        }
    }
    LOG_INFO(L"vhdbootmgr v1.0 starting");
    LOG_INFO(L"Log file: " + logPath);

    // 5. Acquire privileges (now logged to file) --------------------------------
    if (!core::acquirePrivileges()) {
        LOG_WARN(L"Some privileges could not be acquired; certain features may be limited.");
    }

    // 6. Detect environment ----------------------------------------------------
    auto sysInfo = core::detectEnvironment();

    if (sysInfo.isWinPE) {
        LOG_INFO(L"Running in Windows PE environment");
    }
    if (sysInfo.isInsideVHDX) {
        LOG_INFO(L"Running inside VHDX: " + sysInfo.currentVHDXPath);
    }

    // 7. Initialize console TUI ------------------------------------------------
    ui::initConsole();
    if (!ui::isInteractiveConsole()) {
        ui::restoreConsole();
        LOG_ERR(L"Interactive TUI requires a Windows console (stdin/stdout are redirected or non-console)");
        writeCliText(STD_ERROR_HANDLE,
            L"ERROR: Interactive TUI requires a Windows console.\n"
            L"Use --check, --diag, --version, or --help when running with redirected stdin/stdout.\n");
        return 1;
    }

    // 8. Run main menu ---------------------------------------------------------
    try {
        ui::runMainMenu(sysInfo);
    } catch (const std::exception& e) {
        bcd::BcdManager::instance().closeCurrentStore();
        ui::restoreConsole();
        std::wstring wmsg = decodeExceptionMessage(e.what());
        LOG_ERR(L"Fatal exception: " + wmsg);
        writeCliText(STD_ERROR_HANDLE, L"Fatal error: " + wmsg + L"\n");
        return 2;
    } catch (...) {
        bcd::BcdManager::instance().closeCurrentStore();
        ui::restoreConsole();
        LOG_ERR(L"Fatal: unknown exception");
        writeCliText(STD_ERROR_HANDLE, L"Fatal: unknown exception\n");
        return 2;
    }

    // 9. Clean shutdown --------------------------------------------------------
    bcd::BcdManager::instance().closeCurrentStore();
    ui::restoreConsole();
    writeCliText(STD_OUTPUT_HANDLE, L"vhdbootmgr: session ended. All temporary mounts and handles cleanly released.\n");
    LOG_INFO(L"vhdbootmgr session ended normally");
    return 0;
}
