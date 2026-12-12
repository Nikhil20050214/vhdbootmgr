#include "core/sysinfo.hpp"
#include "core/guards.hpp"
#include "core/logger.hpp"
#include "core/utils.hpp"
#include <virtdisk.h>
#include <winioctl.h>
#include <cstddef>
#include <shobjidl.h>
#include <propkey.h>
#include <objbase.h>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <vector>

namespace core {

template <typename Fn>
static Fn resolveProc(HMODULE mod, const char* name) noexcept {
    if (!mod || !name) return nullptr;
    FARPROC fp = GetProcAddress(mod, name);
    if (!fp) return nullptr;
    static_assert(sizeof(Fn) == sizeof(FARPROC), "Function pointer size mismatch");
    Fn fn = nullptr;
    std::memcpy(&fn, &fp, sizeof(fn));
    return fn;
}

// ---------------------------------------------------------------------------
// checkElevation  –  returns true if the current process token is elevated
// ---------------------------------------------------------------------------
bool checkElevation() {
    HANDLE hToken = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
        LOG_WARN(L"OpenProcessToken failed for elevation check, error=" +
                 std::to_wstring(GetLastError()));
        return false;
    }
    HandleGuard tokenGuard(hToken);

    TOKEN_ELEVATION elevation = {};
    DWORD size = 0;
    if (!GetTokenInformation(hToken, TokenElevation, &elevation,
                             sizeof(elevation), &size)) {
        LOG_WARN(L"GetTokenInformation(TokenElevation) failed, error=" +
                 std::to_wstring(GetLastError()));
        return false;
    }
    return elevation.TokenIsElevated != 0;
}

// ---------------------------------------------------------------------------
// acquirePrivileges  –  enable the six privileges we need
// ---------------------------------------------------------------------------
bool acquirePrivileges() {
    HANDLE hToken = NULL;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken)) {
        LOG_ERR(L"OpenProcessToken failed for privilege acquisition, error=" +
                std::to_wstring(GetLastError()));
        return false;
    }
    HandleGuard tokenGuard(hToken);

    const wchar_t* privNames[] = {
        L"SeBackupPrivilege",
        L"SeRestorePrivilege",
        L"SeTakeOwnershipPrivilege",
        L"SeShutdownPrivilege",
        L"SeManageVolumePrivilege",
        L"SeSystemEnvironmentPrivilege"
    };
    static std::mutex s_privLogMtx;
    static int s_lastPrivState[6] = { -1, -1, -1, -1, -1, -1 }; // -1=unlogged, 0=warn, 1=ok, 2=optional-info

    bool allRequiredOk = true;
    bool uefiLookupFailed = false;
    bool uefiAdjustFailed = false;
    for (size_t idx = 0; idx < ARRAYSIZE(privNames); ++idx) {
        const wchar_t* privName = privNames[idx];
        const bool isUefiOnlyPriv = (idx == 5);
        TOKEN_PRIVILEGES tp = {};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

        if (!LookupPrivilegeValueW(NULL, privName, &tp.Privileges[0].Luid)) {
            if (isUefiOnlyPriv) {
                uefiLookupFailed = true;
                continue;
            }
            std::lock_guard<std::mutex> lk(s_privLogMtx);
            if (s_lastPrivState[idx] != 0) {
                LOG_WARN(std::wstring(L"Failed to lookup privilege: ") + privName);
                s_lastPrivState[idx] = 0;
            }
            allRequiredOk = false;
            continue;
        }
        if (!AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), NULL, NULL)
            || GetLastError() == ERROR_NOT_ALL_ASSIGNED) {
            if (isUefiOnlyPriv) {
                uefiAdjustFailed = true;
                continue;
            }
            std::lock_guard<std::mutex> lk(s_privLogMtx);
            if (s_lastPrivState[idx] != 0) {
                LOG_WARN(std::wstring(L"Failed to acquire privilege: ") + privName);
                s_lastPrivState[idx] = 0;
            }
            allRequiredOk = false;
            continue;
        }
        std::lock_guard<std::mutex> lk(s_privLogMtx);
        if (s_lastPrivState[idx] != 1) {
            LOG_INFO(std::wstring(L"Acquired privilege: ") + privName);
            s_lastPrivState[idx] = 1;
        }
    }

    // Query firmware type AFTER attempting to enable SeSystemEnvironmentPrivilege so Win7 UEFI succeeds
    if (uefiLookupFailed || uefiAdjustFailed) {
        const bool uefiHost = isUefiFirmware();
        std::lock_guard<std::mutex> lk(s_privLogMtx);
        if (!uefiHost) {
            if (s_lastPrivState[5] != 2) {
                LOG_INFO(std::wstring(uefiLookupFailed
                             ? L"Optional UEFI privilege unavailable on Legacy BIOS: "
                             : L"Optional UEFI privilege skipped on Legacy BIOS: ") + privNames[5]);
                s_lastPrivState[5] = 2;
            }
        } else {
            if (s_lastPrivState[5] != 0) {
                LOG_WARN(std::wstring(uefiLookupFailed
                             ? L"Failed to lookup privilege: "
                             : L"Failed to acquire privilege: ") + privNames[5]);
                s_lastPrivState[5] = 0;
            }
            allRequiredOk = false;
        }
    }
    return allRequiredOk;
}

// ---------------------------------------------------------------------------
// isUefiFirmware  –  works on Windows 7 SP1 through Windows 11/12
// ---------------------------------------------------------------------------
bool isUefiFirmware() {
    // 1. Primary path (Win8+): GetFirmwareType requires NO privileges and works non-elevated
    using PFN_GetFirmwareType = BOOL (WINAPI*)(PFIRMWARE_TYPE);
    HMODULE hKernel = GetModuleHandleW(L"kernel32.dll");
    if (hKernel) {
        auto pGetFirmwareType = resolveProc<PFN_GetFirmwareType>(hKernel, "GetFirmwareType");
        FIRMWARE_TYPE fwType = FirmwareTypeUnknown;
        if (pGetFirmwareType && pGetFirmwareType(&fwType) && fwType != FirmwareTypeUnknown) {
            return (fwType == FirmwareTypeUefi);
        }
    }

    // 2. Win7 SP1 / fallback path: GetFirmwareEnvironmentVariableW (requires SeSystemEnvironmentPrivilege)
    SetLastError(ERROR_SUCCESS);
    GetFirmwareEnvironmentVariableW(L"", L"{00000000-0000-0000-0000-000000000000}", nullptr, 0);
    DWORD err = GetLastError();
    if (err == ERROR_PRIVILEGE_NOT_HELD) {
        acquirePrivileges();
        SetLastError(ERROR_SUCCESS);
        GetFirmwareEnvironmentVariableW(L"", L"{00000000-0000-0000-0000-000000000000}", nullptr, 0);
        err = GetLastError();
    }
    if (err == ERROR_INVALID_FUNCTION) {
        return false;
    }

    // 3. Fallback when privilege wasn't held: check PEFirmwareType in Control key (1=BIOS, 2=UEFI)
    if (err == ERROR_PRIVILEGE_NOT_HELD) {
        HKEY hCtrl = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control", 0, KEY_READ, &hCtrl) == ERROR_SUCCESS) {
            DWORD peType = 0;
            DWORD cb = sizeof(peType);
            DWORD tp = 0;
            LSTATUS st = RegQueryValueExW(hCtrl, L"PEFirmwareType", nullptr, &tp, reinterpret_cast<BYTE*>(&peType), &cb);
            RegCloseKey(hCtrl);
            if (st == ERROR_SUCCESS && tp == REG_DWORD) {
                return (peType == 2);
            }
        }
        return false;
    }

    return (err == ERROR_ENVVAR_NOT_FOUND || err == ERROR_SUCCESS || err == ERROR_NOACCESS);
}

std::wstring getHostArchitecture() {
    using PFN_IsWow64Process2 = BOOL (WINAPI*)(HANDLE, USHORT*, USHORT*);
    HMODULE hKernel = GetModuleHandleW(L"kernel32.dll");
    if (hKernel) {
        auto pIsWow64Process2 = resolveProc<PFN_IsWow64Process2>(hKernel, "IsWow64Process2");
        if (pIsWow64Process2) {
            USHORT processMachine = 0;
            USHORT nativeMachine = 0;
            if (pIsWow64Process2(GetCurrentProcess(), &processMachine, &nativeMachine)) {
                constexpr USHORT kMachineI386  = 0x014Cu;
                constexpr USHORT kMachineAmd64 = 0x8664u;
                constexpr USHORT kMachineArm64 = 0xAA64u;
                switch (nativeMachine) {
                case kMachineAmd64: return L"amd64";
                case kMachineArm64: return L"arm64";
                case kMachineI386:  return L"x86";
                default:            break;
                }
            }
        }
    }

    SYSTEM_INFO si = {};
    GetNativeSystemInfo(&si);
    constexpr WORD kArchArm64 = 12;
    switch (si.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64: return L"amd64";
    case kArchArm64:                   return L"arm64";
    case PROCESSOR_ARCHITECTURE_INTEL: return L"x86";
    default:                           return L"";
    }
}

static std::wstring pickPreferredMountRoot(const std::vector<std::wstring>& mountPaths) {
    std::wstring bestMount;
    for (const auto& mp : mountPaths) {
        if (mp.size() == 3 && isAsciiDriveLetter(mp[0]) && mp[1] == L':' && mp[2] == L'\\') {
            return std::wstring(1, static_cast<wchar_t>(towupper(static_cast<wint_t>(mp[0])))) + L":";
        }
        if (bestMount.empty()) {
            bestMount = stripTrailingSlashes(mp);
        }
    }
    return bestMount;
}

static std::wstring extractHostVhdPath(const STORAGE_DEPENDENCY_INFO_TYPE_2& entry) {
    if (!entry.DependentVolumeRelativePath) return L"";
    std::wstring rel = entry.DependentVolumeRelativePath;
    if (!entry.HostVolumeName) {
        return rel;
    }

    std::wstring hostVol = entry.HostVolumeName;
    std::wstring chosenMount = pickPreferredMountRoot(getVolumeMountPaths(hostVol));

    std::wstring dosDeviceTarget;
    if (chosenMount.empty() && startsWithIgnoreCase(hostVol, L"\\Device\\")) {
        dosDeviceTarget = hostVol;
        // Resolve via volume GUID first so NTFS folder mount points work too, then fall back to A:..Z:.
        std::wstring volGuid = findVolumeGuidByDosTarget(hostVol);
        if (!volGuid.empty()) {
            chosenMount = pickPreferredMountRoot(getVolumeMountPaths(volGuid));
        }
    } else if (chosenMount.empty() && startsWithIgnoreCase(hostVol, L"\\\\?\\Volume{")) {
        std::wstring volDev = stripTrailingSlashes(hostVol);
        if (volDev.size() > 4) {
            dosDeviceTarget = queryDosDeviceDynamic(volDev.substr(4));
        }
    }

    if (chosenMount.empty() && !dosDeviceTarget.empty()) {
        DWORD drives = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if (!(drives & (1u << i))) continue;
            wchar_t drv[3] = { static_cast<wchar_t>(L'A' + i), L':', 0 };
            std::wstring dosTarget = queryDosDeviceDynamic(drv);
            if (!dosTarget.empty() && _wcsicmp(dosTarget.c_str(), dosDeviceTarget.c_str()) == 0) {
                chosenMount = drv;
                break;
            }
        }
    }

    if (chosenMount.empty()) {
        return rel;
    }
    if (!rel.empty() && rel[0] != L'\\') {
        rel = L"\\" + rel;
    }
    return chosenMount + rel;
}

static bool isPortableOperatingSystemEnabled() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control",
                      0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD val = 0;
    DWORD valSize = sizeof(val);
    bool enabled = (RegGetValueW(hKey, nullptr, L"PortableOperatingSystem",
                                 RRF_RT_REG_DWORD, nullptr, &val, &valSize) == ERROR_SUCCESS && val == 1);
    RegCloseKey(hKey);
    return enabled;
}

// ---------------------------------------------------------------------------
// detectEnvironment  –  WinPE check and self-VHDX host-volume detection
// ---------------------------------------------------------------------------
SystemInfo detectEnvironment() {
    SystemInfo info;
    static std::mutex s_envLogMtx;
    static bool s_envLoggedOnce = false;
    static bool s_lastWinPE = false;
    static bool s_lastInsideVHDX = false;
    static std::wstring s_lastVhdxPath;

    info.isWinPE = isWinPeEnvironment();

    // ---- Self-VHDX detection via GetStorageDependencyInformation ----
    DWORD sdiFallbackErr = ERROR_SUCCESS;
    {
        std::wstring winRoot = getWindowsDriveRoot();
        std::wstring sysVolPath = L"\\\\.\\" + std::wstring(1, winRoot[0]) + L":";

        HandleGuard volGuard(CreateFileW(
            sysVolPath.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));

        if (volGuard.valid()) {
            STORAGE_DEPENDENCY_INFO sdi = {};
            sdi.Version = STORAGE_DEPENDENCY_INFO_VERSION_2;
            ULONG sdiSize = sizeof(sdi);

            DWORD ret = GetStorageDependencyInformation(
                volGuard.get(),
                GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES,
                sdiSize, &sdi, &sdiSize);

            if (ret == ERROR_INSUFFICIENT_BUFFER && sdiSize >= sizeof(STORAGE_DEPENDENCY_INFO)) {
                std::vector<BYTE> buf(sdiSize, 0);
                auto* pSdi = reinterpret_cast<STORAGE_DEPENDENCY_INFO*>(buf.data());
                pSdi->Version = STORAGE_DEPENDENCY_INFO_VERSION_2;

                ret = GetStorageDependencyInformation(
                    volGuard.get(),
                    GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES,
                    sdiSize, pSdi, &sdiSize);

                if (ret == ERROR_SUCCESS && buf.size() >= sizeof(STORAGE_DEPENDENCY_INFO) && pSdi->NumberEntries > 0) {
                    info.isInsideVHDX = true;
                    info.currentVHDXPath = extractHostVhdPath(pSdi->Version2Entries[0]);
                } else if (ret != ERROR_SUCCESS) {
                    sdiFallbackErr = ret;
                    info.isInsideVHDX = isPortableOperatingSystemEnabled();
                }
            } else if (ret == ERROR_INSUFFICIENT_BUFFER) {
                sdiFallbackErr = ret;
                info.isInsideVHDX = isPortableOperatingSystemEnabled();
            } else if (ret == ERROR_SUCCESS && sdi.NumberEntries > 0) {
                info.isInsideVHDX = true;
                info.currentVHDXPath = extractHostVhdPath(sdi.Version2Entries[0]);
            } else if (ret != ERROR_SUCCESS) {
                sdiFallbackErr = ret;
                info.isInsideVHDX = isPortableOperatingSystemEnabled();
            }
        } else {
            LOG_WARN(L"Could not open " + sysVolPath + L" for VHDX detection, error=" +
                     std::to_wstring(GetLastError()));
        }
    }

    {
        std::lock_guard<std::mutex> lk(s_envLogMtx);
        bool changed = !s_envLoggedOnce ||
                       info.isWinPE != s_lastWinPE ||
                       info.isInsideVHDX != s_lastInsideVHDX ||
                       info.currentVHDXPath != s_lastVhdxPath;
        if (changed) {
            s_envLoggedOnce = true;
            s_lastWinPE = info.isWinPE;
            s_lastInsideVHDX = info.isInsideVHDX;
            s_lastVhdxPath = info.currentVHDXPath;

            LOG_INFO(info.isWinPE ? L"Environment: Windows PE (MiniNT)" : L"Environment: Standard Windows");
            if (info.isInsideVHDX) {
                LOG_INFO(info.currentVHDXPath.empty()
                             ? L"Boot medium: Native Virtual Disk (PortableOperatingSystem=1)"
                             : (L"Boot medium: Native Virtual Disk (" + info.currentVHDXPath + L")"));
            } else if (sdiFallbackErr == 0xC03A0015u || sdiFallbackErr == ERROR_NOT_SUPPORTED || sdiFallbackErr == ERROR_INVALID_FUNCTION) {
                LOG_INFO(L"Boot medium: Physical disk (not booted from a virtual disk)");
            } else if (sdiFallbackErr != ERROR_SUCCESS) {
                LOG_INFO(L"Boot medium check fallback: " + formatWin32ErrorSummary(sdiFallbackErr));
            }
        }
    }

    return info;
}

// ---------------------------------------------------------------------------
// findFreeDriveLetter / findFreeDriveLetterExcluding – scan Z -> D
// ---------------------------------------------------------------------------
wchar_t findFreeDriveLetterExcluding(const std::wstring& excludeLetters) {
    DWORD drives = GetLogicalDrives();
    if (drives == 0) {
        LOG_WARN(L"GetLogicalDrives returned 0, error=" +
                 std::to_wstring(GetLastError()));
        return 0;
    }
    std::wstring upperExcl;
    upperExcl.reserve(excludeLetters.size());
    for (wchar_t ch : excludeLetters) {
        if (ch != 0) {
            upperExcl.push_back(static_cast<wchar_t>(towupper(static_cast<wint_t>(ch))));
        }
    }
    for (int i = 25; i >= 3; --i) {   // Z=25 down to D=3
        if (!(drives & (1u << i))) {
            wchar_t candidate = static_cast<wchar_t>(L'A' + i);
            if (upperExcl.find(candidate) != std::wstring::npos) continue;
            wchar_t devName[3] = { candidate, L':', L'\0' };
            DWORD dosErr = ERROR_SUCCESS;
            if (queryDosDeviceDynamic(devName, &dosErr).empty() && dosErr == ERROR_FILE_NOT_FOUND) {
                return candidate;
            }
        }
    }
    LOG_WARN(L"No free drive letter found (D-Z all in use)");
    return 0;   // No free letter
}

wchar_t findFreeDriveLetter(wchar_t excludeLetter) {
    return findFreeDriveLetterExcluding(excludeLetter ? std::wstring(1, excludeLetter) : L"");
}

// ---------------------------------------------------------------------------
// isVolumeNTFS  –  query the file-system name on the given root path
// ---------------------------------------------------------------------------
bool isVolumeNTFS(const std::wstring& rootPath) {
    std::wstring normalized = ensureTrailingBackslash(rootPath);
    wchar_t fsName[MAX_PATH] = {};
    if (!GetVolumeInformationW(normalized.c_str(), NULL, 0, NULL, NULL,
                               NULL, fsName, MAX_PATH)) {
        LOG_WARN(L"GetVolumeInformationW failed for " + normalized +
                 L", error=" + std::to_wstring(GetLastError()));
        return false;
    }
    return _wcsicmp(fsName, L"NTFS") == 0;
}

// ---------------------------------------------------------------------------
// isBitLockerProtected  –  queries System.Volume.BitLockerProtection (Win7+)
//   with locked-volume fallback for minimal WinPE environments
// ---------------------------------------------------------------------------
static bool queryBitLockerShellProperty(const std::wstring& root, int& outStatus) {
    outStatus = -1;
    if (root.empty()) return false;

    struct ModuleGuard {
        HMODULE h = nullptr;
        ~ModuleGuard() { if (h) FreeLibrary(h); }
    };

    ModuleGuard ole32{ LoadLibraryW(L"ole32.dll") };
    ModuleGuard shell32{ LoadLibraryW(L"shell32.dll") };
    ModuleGuard propsys{ LoadLibraryW(L"propsys.dll") };
    if (!ole32.h || !shell32.h || !propsys.h) return false;

    using PFN_CoInitializeEx = HRESULT (WINAPI*)(LPVOID, DWORD);
    using PFN_CoUninitialize = void (WINAPI*)();
    using PFN_PropVariantClear = HRESULT (WINAPI*)(PROPVARIANT*);
    using PFN_PSGetPropertyKeyFromName = HRESULT (WINAPI*)(PCWSTR, PROPERTYKEY*);
    using PFN_SHCreateItemFromParsingName = HRESULT (WINAPI*)(PCWSTR, IBindCtx*, REFIID, void**);

    auto pCoInitializeEx = resolveProc<PFN_CoInitializeEx>(ole32.h, "CoInitializeEx");
    auto pCoUninitialize = resolveProc<PFN_CoUninitialize>(ole32.h, "CoUninitialize");
    auto pPropVariantClear = resolveProc<PFN_PropVariantClear>(ole32.h, "PropVariantClear");
    auto pPSGetKey = resolveProc<PFN_PSGetPropertyKeyFromName>(propsys.h, "PSGetPropertyKeyFromName");
    auto pSHCreateItem = resolveProc<PFN_SHCreateItemFromParsingName>(shell32.h, "SHCreateItemFromParsingName");

    if (!pCoInitializeEx || !pCoUninitialize || !pPropVariantClear || !pPSGetKey || !pSHCreateItem) {
        return false;
    }

    HRESULT hrCo = pCoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(hrCo) && hrCo != RPC_E_CHANGED_MODE) {
        return false;
    }
    struct CoInitGuard {
        PFN_CoUninitialize fn;
        bool active;
        ~CoInitGuard() { if (active && fn) fn(); }
    } coGuard{ pCoUninitialize, SUCCEEDED(hrCo) };

    PROPERTYKEY blKey = {};
    if (FAILED(pPSGetKey(L"System.Volume.BitLockerProtection", &blKey))) {
        return false;
    }

    constexpr GUID kIidIShellItem2 = {
        0x7E9FB0D3u, 0x919Fu, 0x4307u, { 0xAB, 0x2E, 0x9B, 0x18, 0x60, 0x31, 0x0C, 0x93 }
    };
    IShellItem2* pItem = nullptr;
    if (FAILED(pSHCreateItem(root.c_str(), nullptr, kIidIShellItem2,
                             reinterpret_cast<void**>(&pItem))) || !pItem) {
        return false;
    }
    struct ItemGuard {
        IShellItem2* p;
        ~ItemGuard() { if (p) p->Release(); }
    } itemGuard{ pItem };

    PROPVARIANT prop;
    std::memset(&prop, 0, sizeof(prop));
    struct PropVarGuard {
        PFN_PropVariantClear fn;
        PROPVARIANT* p;
        ~PropVarGuard() { if (fn && p) fn(p); }
    } propGuard{ pPropVariantClear, &prop };

    bool gotProp = false;
    if (SUCCEEDED(pItem->GetProperty(blKey, &prop))) {
        if (prop.vt == VT_I4) {
            outStatus = prop.lVal;
            gotProp = true;
        } else if (prop.vt == VT_UI4) {
            outStatus = static_cast<int>(prop.ulVal);
            gotProp = true;
        }
    }
    return gotProp;
}

static bool isUnderlyingExtentBitLocker(const std::wstring& volumeDevicePath) {
    if (volumeDevicePath.empty()) return false;
    HandleGuard vg(CreateFileW(volumeDevicePath.c_str(), 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr));
    if (!vg.valid()) return false;

    alignas(VOLUME_DISK_EXTENTS) BYTE stackBuf[4096] = {};
    std::vector<BYTE> dynBuf;
    BYTE* rawBuf = stackBuf;
    DWORD bufSize = static_cast<DWORD>(sizeof(stackBuf));
    DWORD bytesRet = 0;
    BOOL extOk = FALSE;
    for (int attempt = 0; attempt < 4; ++attempt) {
        extOk = DeviceIoControl(vg.get(), IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                                rawBuf, bufSize, &bytesRet, nullptr);
        if (extOk || GetLastError() != ERROR_INSUFFICIENT_BUFFER) break;
        const size_t nextSize = static_cast<size_t>(bufSize) * 2u;
        dynBuf.assign(nextSize, 0);
        rawBuf = dynBuf.data();
        if (!rawBuf) return false;
        bufSize = static_cast<DWORD>(dynBuf.size());
    }
    constexpr DWORD kMinHdr = static_cast<DWORD>(offsetof(VOLUME_DISK_EXTENTS, Extents));
    if (!extOk || !rawBuf || bytesRet < kMinHdr || bytesRet > bufSize) return false;

    const auto* vde = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(rawBuf);
    size_t avail = (bytesRet - kMinHdr) / sizeof(DISK_EXTENT);
    DWORD safeCount = static_cast<DWORD>((std::min)(static_cast<size_t>(vde->NumberOfDiskExtents), avail));
    for (DWORD i = 0; i < safeCount; ++i) {
        if (vde->Extents[i].StartingOffset.QuadPart < 0) continue;
        std::wstring phys = L"\\\\.\\PhysicalDrive" + std::to_wstring(vde->Extents[i].DiskNumber);
        if (detectDeviceFilesystemSignature(phys, static_cast<uint64_t>(vde->Extents[i].StartingOffset.QuadPart)) ==
            FilesystemSignature::BITLOCKER) {
            return true;
        }
    }
    return false;
}

bool isBitLockerProtected(const std::wstring& volume) {
    std::wstring root = ensureTrailingBackslash(volume);

    // 1. Primary check: Shell Property System System.Volume.BitLockerProtection
    //    Values: 1=On, 2=Off, 3=Encrypting, 4=Decrypting, 5=Suspended, 6=Locked
    int shellStatus = -1;
    if (queryBitLockerShellProperty(root, shellStatus)) {
        if (shellStatus == 1 || shellStatus == 3 || shellStatus == 4 || shellStatus == 5 || shellStatus == 6) {
            LOG_WARN(L"BitLocker protection/encryption detected on " + root +
                     L" (status=" + std::to_wstring(shellStatus) + L")");
            return true;
        }
        if (shellStatus == 2) {
            return false;
        }
    }

    // 2. Fallback check: GetVolumeInformationW + volume/physical extent probe (handles stripped WinPE/WinRE)
    std::wstring devPath = stripTrailingSlashes(root);
    if (devPath.size() == 6 &&
        (devPath.rfind(L"\\\\?\\", 0) == 0 || devPath.rfind(L"\\\\.\\", 0) == 0) &&
        isAsciiDriveLetter(devPath[4]) && devPath[5] == L':') {
        devPath.erase(0, 4);
    }
    std::wstring probeTarget;
    if (devPath.size() == 2 && isAsciiDriveLetter(devPath[0]) && devPath[1] == L':') {
        probeTarget = L"\\\\.\\" + devPath;
    } else if (!root.empty()) {
        wchar_t volGuid[128] = {};
        if (GetVolumeNameForVolumeMountPointW(root.c_str(), volGuid, ARRAYSIZE(volGuid))) {
            probeTarget = stripTrailingSlashes(volGuid);
        } else if (startsWithIgnoreCase(devPath, L"\\\\?\\Volume{")) {
            probeTarget = devPath;
        }
    }

    wchar_t fsName[MAX_PATH] = {};
    if (GetVolumeInformationW(root.c_str(), nullptr, 0, nullptr, nullptr,
                              nullptr, fsName, MAX_PATH)) {
        // In stripped WinPE (no propsys.dll), an unlocked, suspended, or actively encrypting BitLocker volume
        // is readable as NTFS/FAT32 and fvevol.sys virtualizes sector 0 on the volume handle.
        // Read raw sector 0 directly from the underlying PhysicalDrive extent to detect "-FVE-FS-".
        if (!probeTarget.empty() &&
            (detectDeviceFilesystemSignature(probeTarget, 0) == FilesystemSignature::BITLOCKER ||
             isUnderlyingExtentBitLocker(probeTarget))) {
            LOG_WARN(L"BitLocker OEM signature (-FVE-FS-) detected on readable volume " + volume);
            return true;
        }
        return false;
    }

    DWORD err = GetLastError();
    if (!probeTarget.empty()) {
        // 2a. Boot-sector signature fallback (works in stripped WinPE where propsys.dll & manage-bde.exe are absent)
        if (detectDeviceFilesystemSignature(probeTarget, 0) == FilesystemSignature::BITLOCKER ||
            isUnderlyingExtentBitLocker(probeTarget)) {
            LOG_WARN(L"BitLocker OEM signature (-FVE-FS-) detected in boot sector of " + volume);
            return true;
        }

        // 2b. Fallback handle probe when sector reads are blocked by volume lock
        HandleGuard devGuard(CreateFileW(probeTarget.c_str(), 0,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
        if (devGuard.valid()) {
            constexpr DWORD kFveLockedVolume = 0x80310000u;
            if (err == ERROR_ACCESS_DENIED || err == ERROR_LOCKED ||
                err == ERROR_UNRECOGNIZED_VOLUME || err == kFveLockedVolume) {
                LOG_WARN(L"Volume " + volume +
                         L" exists but GetVolumeInformationW failed with lock/access error=" +
                         std::to_wstring(err) + L" - likely BitLocker-locked");
                return true;
            }
        }
    }

    LOG_WARN(L"isBitLockerProtected: inconclusive for " + volume +
             L", GetVolumeInformationW error=" + std::to_wstring(err));
    return false;
}

FilesystemSignature classifyFilesystemSignatureBuffer(const uint8_t* buf, size_t len) {
    if (!buf || len < 512) {
        return FilesystemSignature::UNKNOWN;
    }
    if (std::memcmp(buf + 3, "-FVE-FS-", 8) == 0) {
        return FilesystemSignature::BITLOCKER;
    }
    if (std::memcmp(buf, "XFSB", 4) == 0) {
        return FilesystemSignature::XFS;
    }
    if (std::memcmp(buf + 3, "NTFS    ", 8) == 0) {
        return FilesystemSignature::NTFS;
    }
    if (std::memcmp(buf + 3, "EXFAT   ", 8) == 0) {
        return FilesystemSignature::EXFAT;
    }
    if (std::memcmp(buf + 0x52, "FAT32   ", 8) == 0) {
        return FilesystemSignature::FAT32;
    }
    if (len >= 0x440 && buf[0x438] == 0x53 && buf[0x439] == 0xEF) {
        return FilesystemSignature::EXT_FS;
    }
    if (len >= 0x1000 && std::memcmp(buf + 0xFF6, "SWAPSPACE2", 10) == 0) {
        return FilesystemSignature::LINUX_SWAP;
    }
    if (len >= 0x10048 && std::memcmp(buf + 0x10040, "_BHRfS_M", 8) == 0) {
        return FilesystemSignature::BTRFS;
    }
    return FilesystemSignature::UNKNOWN;
}

std::wstring filesystemSignatureName(FilesystemSignature sig) {
    switch (sig) {
    case FilesystemSignature::NTFS:       return L"NTFS";
    case FilesystemSignature::FAT32:      return L"FAT32";
    case FilesystemSignature::EXFAT:      return L"exFAT";
    case FilesystemSignature::BITLOCKER:  return L"BitLocker";
    case FilesystemSignature::EXT_FS:     return L"ext2/3/4";
    case FilesystemSignature::BTRFS:      return L"Btrfs";
    case FilesystemSignature::XFS:        return L"XFS";
    case FilesystemSignature::LINUX_SWAP: return L"Linux Swap";
    default:                              return L"RAW";
    }
}

FilesystemSignature detectDeviceFilesystemSignature(const std::wstring& devicePath,
                                                    uint64_t startOffsetBytes) {
    if (devicePath.empty()) {
        return FilesystemSignature::UNKNOWN;
    }
    ErrorModeGuard errGuard;
    HANDLE hDev = CreateFileW(
        devicePath.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hDev == INVALID_HANDLE_VALUE) {
        return FilesystemSignature::UNKNOWN;
    }
    HandleGuard devGuard(hDev);

    auto seekAndRead = [&](DWORD bytesToRead, std::vector<uint8_t>& outBuf) -> DWORD {
        if (startOffsetBytes > 0) {
            LARGE_INTEGER liOff = {};
            liOff.QuadPart = static_cast<LONGLONG>(startOffsetBytes);
            if (!SetFilePointerEx(hDev, liOff, nullptr, FILE_BEGIN)) {
                return 0;
            }
        } else {
            LARGE_INTEGER liZero = {};
            SetFilePointerEx(hDev, liZero, nullptr, FILE_BEGIN);
        }
        outBuf.assign(bytesToRead, 0);
        DWORD bytesRead = 0;
        if (!ReadFile(hDev, outBuf.data(), bytesToRead, &bytesRead, nullptr)) {
            return 0;
        }
        return bytesRead;
    };

    // 69632 bytes (68 KiB) is a multiple of both 512 and 4096 bytes and covers Btrfs at 0x10040
    std::vector<uint8_t> buf;
    DWORD readBytes = seekAndRead(69632u, buf);
    if (readBytes < 512) {
        readBytes = seekAndRead(4096u, buf);
    }
    if (readBytes < 512) {
        readBytes = seekAndRead(512u, buf);
    }
    if (readBytes < 512) {
        return FilesystemSignature::UNKNOWN;
    }
    return classifyFilesystemSignatureBuffer(buf.data(), static_cast<size_t>(readBytes));
}

std::wstring getWindowsDriveRoot() {
    wchar_t winDir[MAX_PATH] = {};
    if (GetWindowsDirectoryW(winDir, MAX_PATH) >= 2 && iswalpha(winDir[0]) && winDir[1] == L':') {
        return std::wstring(1, static_cast<wchar_t>(towupper(winDir[0]))) + L":\\";
    }
    return L"C:\\";
}

uint64_t getFreeSpaceBytes(const std::wstring& rootPath) {
    std::wstring normalized = ensureTrailingBackslash(rootPath);
    ULARGE_INTEGER freeBytesAvail = {}, totalBytes = {}, freeBytes = {};
    if (!GetDiskFreeSpaceExW(normalized.c_str(), &freeBytesAvail,
                              &totalBytes, &freeBytes)) {
        LOG_WARN(L"GetDiskFreeSpaceExW failed for " + normalized +
                 L", error=" + std::to_wstring(GetLastError()));
        return 0;
    }
    return freeBytesAvail.QuadPart;
}

} // namespace core
