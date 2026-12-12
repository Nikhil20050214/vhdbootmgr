# `vhdbootmgr` v1.0 — Implementation & Architecture Guide

Technical blueprint verified against [`CMakeLists.txt`](../CMakeLists.txt), [`app.manifest`](../resources/app.manifest), and all `34` source files under [`src/`](../src/main.cpp).

---

## 1. Build System, Manifest & DLL Footprint

### CMake Targets & Compilation ([`CMakeLists.txt`](../CMakeLists.txt))
- **Standard:** C++17 (`CMAKE_CXX_EXTENSIONS OFF`).
- **Targets:**
  - `vhdbootmgr_core` (`OBJECT`, 19 `.cpp` units): `core/{logger,proc,sysinfo,utils,validator}.cpp`, `disk/disk_mgr.cpp`, `vhdx/vhdx_mgr.cpp`, `bcd/bcd_mgr.cpp`, `os/{dism_mgr,reg_off,unattend}.cpp`, `ui/{console,menus}.cpp`, `ui/screens/screen_{vhdx,iso,customizer,bcd,disk,diag}.cpp`.
  - `vhdbootmgr` (`EXECUTABLE`): `src/main.cpp` + `resources/app.rc` + `$<TARGET_OBJECTS:vhdbootmgr_core>`.
  - `vhdbootmgr_tests` (`EXECUTABLE`, gated by `VHDBOOTMGR_BUILD_TESTS=ON`): [`tests/unit_tests.cpp`](../tests/unit_tests.cpp) + `$<TARGET_OBJECTS:vhdbootmgr_core>` (no `app.rc` / UAC manifest; registered with CTest as `vhdbootmgr_unit_tests`).
- **Definitions:** `_UNICODE`, `UNICODE`, `WIN32_LEAN_AND_MEAN`, `NOMINMAX`, `_WIN32_WINNT=0x0A00`, `WINVER=0x0A00`.
- **Flags:**
  - **MinGW-w64:** `-Wall -Wextra -Werror -Wpedantic`, `-municode -static -static-libgcc -static-libstdc++`; `VHDBOOTMGR_STRICT_ANALYZER=ON` adds `-Wshadow -Wconversion -Wsign-conversion -Wnull-dereference -Wformat=2 -fanalyzer -Wno-analyzer-use-of-uninitialized-value -Wuninitialized -Wundef -Wlogical-op -Wduplicated-cond -Wduplicated-branches -Wrestrict -Wimplicit-fallthrough -Woverloaded-virtual -Wnon-virtual-dtor -Wredundant-decls -Wunused`; `VHDBOOTMGR_UBSAN_TRAP=ON` adds `-fsanitize=undefined -fsanitize-undefined-trap-on-error`.
  - **MSVC:** `/MT` (`/MTd`), `/W4 /WX /permissive- /utf-8`, optional `/analyze`, `/MANIFEST:NO`.
- **Makefile Parity (`Makefile`):** Mirrors `CMakeLists.txt` warning/strict flags (`-Wall -Wextra -Werror -Wpedantic` + `STRICT_FLAGS`), `-I resources` for `windres`, and `make test` (`vhdbootmgr_tests.exe`).

### Static Win32 Imports vs. Runtime Dynamic Loading
- **Statically Linked (`VHDBOOTMGR_LIBS`, 6 static/inbox libs):** `kernel32`, `user32`, `advapi32`, `virtdisk`, `uuid` (static GUID data), `version`. On MinGW UCRT64, binaries link inbox Windows UCRT API-set DLLs (`api-ms-win-crt-*-l1-1-0.dll`) while statically linking `libstdc++`/`libgcc`/`winpthread`; on MSVC `/MT`, CRT is statically embedded. Zero static `ole32.dll`, `SHELL32.dll`, `propsys.dll`, or `setupapi.dll` IAT entries exist, ensuring startup compatibility on stripped WinPE/WinRE images.
- **Dynamically Loaded (`LoadLibraryW` / `GetProcAddress`):**
  - `ole32.dll`, `shell32.dll`, `propsys.dll` (`CoInitializeEx`, `SHCreateItemFromParsingName`, `PSGetPropertyKeyFromName`) in [`sysinfo.cpp`](../src/core/sysinfo.cpp) — optional outside stripped WinPE.
  - `ntdll.dll!RtlGetVersion` ([`dism_mgr.cpp`](../src/os/dism_mgr.cpp), [`disk_mgr.cpp`](../src/disk/disk_mgr.cpp)).
  - `kernel32.dll!GetFirmwareType` & `IsWow64Process2` ([`sysinfo.cpp`](../src/core/sysinfo.cpp)) — preserves Win7 SP1 fallback.

### Manifest Runtime Effects ([`app.manifest`](../resources/app.manifest), [`app.rc`](../resources/app.rc))
- Embeds `RT_MANIFEST` (`1 24 "app.manifest"`) + `VS_VERSION_INFO` (`1.0.0.0`).
- `<activeCodePage>UTF-8</activeCodePage>` causes Win32 `GetACP()`, `CP_ACP`, and `CP_OEMCP` to return `65001` at runtime. Therefore all legacy `diskpart` script encoding and child console decoding MUST query `GetLocaleInfoW(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE)` or `LOCALE_IDEFAULTCODEPAGE`.

---

## 2. Core Engine, Mutex Hierarchy & RAII Guards

### Startup & Shutdown Lifecycle ([`main.cpp`](../src/main.cpp))
```text
CLI Flags (--version/--help/--check/--diag) -> checkElevation() -> SetConsoleCtrlHandler
  -> Logger::selectLogPath() & init() -> acquirePrivileges() -> detectEnvironment()
  -> ui::initConsole() -> ui::runMainMenu(sysInfo) [try/catch -> decodeExceptionMessage]
  -> BcdManager::closeCurrentStore() -> ui::restoreConsole() -> exit(0)
```

### Mutex Hierarchy & Emergency Teardown
[`EmergencyRegistry`](../src/core/guards.hpp) is process-immortal (`new EmergencyRegistry()`) and tears down active `MountRecord`s (`HIVE`, `VHDX`, `DRIVE_LETTER`, `TEMP_DIR`) in reverse LIFO order during `Ctrl+C` / `Close` / `Shutdown`:

```mermaid
flowchart LR
    Ctrl["consoleCtrlHandler()"] --> TdAll["EmergencyRegistry::teardownAll() (acquires TdMtx -> RegMtx, then releases)"]
    Ctrl -->|"after teardownAll returns"| UiHook["g_emergencyUiRestoreHook() -> restoreConsole()"]
    UiHook -->|"try_lock in emergency"| ConMtx["ui::g_consoleMtx (recursive)"]
    HiveMtx["OfflineRegistryPatcher::getHiveOpMutex() (recursive)"] --> TdMtx["EmergencyRegistry::teardownMutex() (std::mutex)"]
    ConMtx --> LogMtx["core::Logger::mtx_ (leaf)"]
```

- **Shared Helpers ([`utils.hpp`](../src/core/utils.hpp)) & Move-Only RAII Guards (`guards.hpp`, `disk_mgr.hpp`, `dism_mgr.cpp`, `utils.cpp`):**
  - `core::extractProcessDetail()`, `core::forceDeleteFile()`, and `core::cleanupHiveTransactionLogs()` centralize subprocess error extraction, attribute-reset file deletion, and `.LOG`/`.LOG1`/`.LOG2` cleanup across `bcd`, `disk`, `os`, and `vhdx`.
  - `ErrorModeGuard` (`SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX`), `HandleGuard`, `VirtualDiskGuard` (flushes `mountedDrive_`, retries `DetachVirtualDisk` 5×200ms, restores `READONLY` only if detached), `OfflineHiveGuard` (`RegFlushKey` + `RegUnLoadKeyW` 10×100ms), `TempMountGuard` (`DeleteVolumeMountPointW` + `DefineDosDeviceW(DDD_REMOVE_DEFINITION)`), `IsoMountGuard`, `disk::EspMountGuard` (flushes volume cache prior to unmount), `ScratchDirGuard`, `TempFileGuard`, `InputPasteGuard`, and `CoInitGuard`/`ModuleGuard`/`ItemGuard`.

### Subprocess Runner ([`proc.cpp`](../src/core/proc.cpp))
- Opens inheritable `NUL` stdin + anonymous stdout/stderr pipes (`HANDLE_FLAG_INHERIT` cleared on read handles).
- Uses `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` (`STARTUPINFOEXW`), `CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED`, attaches `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` before `ResumeThread`.
- Duplicates real OS thread handles (`DuplicateHandle`) for `CancelIoEx` + `CancelSynchronousIo` cancellation when `timeoutMs` expires, streams `\r`/`\n` chunks live, and decodes pipe streams line-by-line (strict UTF-8 -> `LOCALE_IDEFAULTCODEPAGE`).

### Sector-Aligned Raw Forensics ([`sysinfo.cpp`](../src/core/sysinfo.cpp))
`detectDeviceFilesystemSignature()` seeks to `startOffsetBytes` and reads `69,632 B` (136×512 = 17×4096 aligned) -> `4,096 B` -> `512 B` under `ErrorModeGuard`:

| `FilesystemSignature` | UI Label | Byte Offset | Magic | Min Length |
|---|---|---|---|---|
| `BITLOCKER` | `BitLocker` | `0x3` | `"-FVE-FS-"` (8 B) | `512` B |
| `XFS` | `XFS` | `0x0` | `"XFSB"` (4 B) | `512` B |
| `NTFS` | `NTFS` | `0x3` | `"NTFS    "` (8 B) | `512` B |
| `EXFAT` | `exFAT` | `0x3` | `"EXFAT   "` (8 B) | `512` B |
| `FAT32` | `FAT32` | `0x52` | `"FAT32   "` (8 B) | `512` B |
| `EXT_FS` | `ext2/3/4` | `0x438` | `0xEF53` (2 B LE) | `0x440` B |
| `LINUX_SWAP` | `Linux Swap` | `0xFF6` | `"SWAPSPACE2"` (10 B) | `0x1000` B |
| `BTRFS` | `Btrfs` | `0x10040` | `"_BHRfS_M"` (8 B) | `0x10048` B |

---

## 3. Subsystem Architecture (`Modules 1–6`)

```mermaid
flowchart LR
    Menus["ui/menus.cpp ([1]-[6])"] --> M1["screen_vhdx + vhdx_mgr"]
    Menus --> M2["screen_iso + dism_mgr"]
    Menus --> M3["screen_customizer + reg_off + unattend"]
    Menus --> M4["screen_bcd + bcd_mgr"]
    Menus --> M5["screen_disk + disk_mgr"]
    Menus --> M6["screen_diag + validator + logger"]
    M2 --> M1
    M2 --> M3
    M2 --> M4
    M2 --> M5
    M3 --> M1
    M3 --> M2
    M3 -.->|"getBackupsDirectory()"| M4
    M4 <-->|"ESP mount/flush/init"| M5
    M5 --> M1
    M6 --> M1
```

### Module 1: Virtual Disk Engine (`src/vhdx/`, `screen_vhdx.cpp`)
- **Key Types:** `VhdxType { UNKNOWN, FIXED, DYNAMIC, DIFFERENCING }`, `LinkStatus { OK, BROKEN_PARENT, ID_MISMATCH, ACTIVE_BOOT_OS }`, `VhdxNode`, `VhdxManager`.
- **Core Design:**
  - `openVhdxForInfo()` opens non-destructively (`VERSION_2` `GetInfoOnly=TRUE`, `VIRTUAL_DISK_ACCESS_NONE`, `NO_PARENTS` -> `VERSION_1` `RWDepth=0`).
  - `resolveAttachedDriveLetter()` queries `IOCTL_DISK_GET_DISK_ATTRIBUTES` and automatically brings `Offline` disks online via `diskpart` (`SAN Policy = OfflineAll` in WinPE) before resolving mounted letters. `collectLocalDriveRoots()` also enumerates online unlettered NTFS volumes via `FindFirstVolumeW`.
  - `expandVhdx()` invokes `ExpandVirtualDisk()` and optionally runs guest `diskpart extend` on unmounted VHD/VHDX images.
  - `isActiveBootOsVhdx()` evaluates `hasExplicitLocation` (`X:`, `\\?\`, `\\.\`) BEFORE `canonicalizeExistingPathLower()` so volume-relative kernel boot paths still match `ACTIVE_BOOT_OS`.
  - `scanAndBuildTree()`, `hasLocalChildren()`, and `mergeDifferencingChild()` skip sibling differencing disks sharing `DataWriteGuid` (`cand->type == DIFFERENCING && node.parentUniqueId == cand->parentUniqueId`) and prevent cycles (`wouldCreateCycle`). `mergeDifferencingChild()` opens child with `RWDepth = 2` for `MergeDepth = 1`.

### Module 2: DISM & Dual-Mode Installer (`src/os/dism_mgr.*`, `screen_iso.cpp`)
- **Key Types:** `WindowsVersionFamily { UNKNOWN, WINDOWS_7, WINDOWS_8, WINDOWS_10, WINDOWS_11, WINDOWS_FUTURE }`, `WimImageInfo`, `DismManager`; UI types `IsoInstallMode`, `OobeSetupMode`, `DriverSourceMode`, `DeploymentOptions`, `StoreSelectionRestorer`.
- **Core Design:** `mountIso()` wraps `OpenVirtualDisk(DEVICE_ISO)` inside `IsoMountGuard` with `SetVolumeMountPointW` / `DefineDosDeviceW` / new-CDROM delta drive resolution. `buildSwmArg()` resolves numbered split `.swm` sets while ignoring non-part stems (`build25.swm`). Driver export supports `/Online /Export-Driver` on full Windows and `exportOfflineDrivers()` (`/Image:<drv>:\ /Export-Driver`, `discoverMountedInstallImages()`, `selectDriverHarvestStagingDir()` off `X:`) in WinPE. Bare-metal install pre-exports drivers, locks `BareMetalTargetIdentity`, provisions GPT/MBR (`provisionBareMetalDisk`), applies image (`ScratchDir` off `X:` in WinPE), stages WinRE (`stageBareMetalWinRE`), installs & verifies bootloader (`installBareMetalBootloader`), and flushes volume write caches.

### Module 3: Offline Registry & Unattend (`src/os/reg_off.*`, `unattend.*`, `screen_customizer.cpp`)
- **Key Types:** `OfflineSettingsStatus`, `TargetOsGeneration`, `BypassApplyReport`, `SessionHiveSnapshot`, `UnattendOptions`, `OfflineRegistryPatcher`, `UnattendGenerator`.
- **Core Design:** Serialized by `getHiveOpMutex()` (`recursive_mutex`) loading `VHDBOOTMGR_TMP_SYS_<PID>` / `SFT_<PID>` via `OfflineHiveGuard`; `inspectSystem()` enables `readOnlyCopyFirst` so hive reads copy binary hives to temp storage before `RegLoadKeyW` (avoiding writes to hibernated or read-only target volumes), with `ntoskrnl.exe` `VS_VERSIONINFO` fallback. `createSessionSnapshot()` registers `TEMP_DIR` with `EmergencyRegistry` and copies hives + `.LOG*` + `unattend.xml` before the first edit for `[U]` `restoreSessionSnapshot()`. `UnattendGenerator::generateXml()` escapes XML 1.0, drops illegal surrogates/controls, prevents `ComputerName == adminUsername` SAM collisions (`-PC`), and supports Win11 `24H2+` `minimalOobeLocalAccountOnly` (`<LocalAccounts>`).

### Module 4: BCD Manager (`src/bcd/`, `screen_bcd.cpp`)
- **Key Types:** `StoreType { ACTIVE_SYSTEM, EXTERNAL_EFI, CUSTOM_FILE }`, `BootMenuPolicy { UNKNOWN, LEGACY, STANDARD }`, `BcdEntry`, `BcdBootMgr`, `BcdBackupInfo`, `VhdOsLoaderConfig`, `StoreSelectionSnapshot`, `BcdManager` (`kDefaultMaxAutoBackups = 25`).
- **Core Design:** `selectExternalBootStore()` (with `selectExternalMbrStore()` wrapper for Legacy BIOS MBR calls, tracking `currentExternalIsMbr_`) checks `isActiveLockedBcd` + sharing-lock probe (`lastStoreWasActiveLocked_`) and missing BCD (`lastStoreMissingBcd_`, paired with `initializeEmptyExternalBootStore()` `/nofirmwaresync`). `loadAndParse()` handles valid 0-entry stores, detects `ramdisk=` boot entries (`isRamdisk`), and prioritizes >=23-char localized keys (`kLongMultiWordKeys`). `addVhdxBootEntry()` infers UEFI/BIOS from the entry when target is `CUSTOM_FILE` and sets `{bootmgr}` `/default` when adding the first entry to a 0-entry store. `isProtectedIdentifier()` guards `{bootmgr}`, `{fwbootmgr}`, `{current}`, `currentActiveGuid_`, `{memdiag}`, settings containers, and `{default}` aliasing `{current}`. `triggerReboot()` tears down `EmergencyRegistry` before cascading `wpeutil` -> `InitiateSystemShutdownExW` -> `ExitWindowsEx` -> `shutdown.exe` -> `ntdll.dll!NtShutdownSystem`.

### Module 5: Physical Disk & UEFI Provisioner (`src/disk/`, `screen_disk.cpp`)
- **Key Constants & Types:** `ESP_GUID`, `MSR_GUID`, `RECOVERY_GUID`, `LINUX_FS_GUID`, `LINUX_SWAP_GUID`, `LINUX_ROOT_X64_GUID`, `MbrExtendedContainer`, `PhysicalDiskInfo` (`mbrPrimarySlotCount`, `isWinPeBootMedia`), `EspVolumeInfo`, `EspMountGuard`, `UefiBootSource`, `BareMetalTargetIdentity`, `PartitionMutationValidation`, `PlannedOpType`, `PlannedPartitionOp`, `PartitionPlan`, `SimulatedDiskState`, `PartitionPlanExecResult`, `DiscoveredWindowsInstall`, `RebuildEspResult`.
- **Plan-Then-Execute State Flow:**
  ```mermaid
  stateDiagram-v2
      [*] --> InspectLiveDisk: enumerateDisks() + targetContext
      InspectLiveDisk --> StageOp: "[N]/[S]/[E]/[F]/[X] queued"
      StageOp --> Simulate: simulatePartitionPlan(baseDisk, plan)
      Simulate --> StageOp: Valid -> PLANNED bar & queue ([Z] Undo / [D] Discard)
      Simulate --> ContiguityHint: Blocked Basic extend -> buildExtendContiguityHint()
      ContiguityHint --> StageOp
      StageOp --> ReviewApply: "[A] Apply Plan (APPLY PLAN gate if Format/Delete)"
      ReviewApply --> ExecuteStep: executePartitionPlan() + notifyEspDiskModified()
      ExecuteStep --> ReEnumerate: Match partition by GUID / offset ±1 MiB -> diskpart
      ReEnumerate --> ExecuteStep: Next step
      ReEnumerate --> [*]: Success or clean halt on first error
  ```
- **Compatibility & Recovery:** `isCrossGenWin7WinReMismatch()` skips cross-generation `reagentc` for Win7 targets on Win8+ hosts; `resolveReagentcPath()` probes `System32` -> `<winRoot>\sources` -> `X:\sources` (WinPE) -> `<exeDir>`; `resolveBootsectCommand()` probes `System32` -> `<winRoot>\sources` / `X:\sources` (WinPE) -> `<exeDir>` -> `<mediaRoot>\boot\bootsect.exe` -> WinPE drive scan (`\boot\` & `\sources\`); `initializeEmptyEspPreserveOthers()` backs up Microsoft BCD before 0-entry initialization while keeping `\EFI\*` folders; `cleanWipeAndRebuildEsp()` enforces `isSafeEspForWipe()` (`<= 1 GiB`).

### Module 6: Pre-Flight Validator & Log Viewer (`core/validator.*`, `screen_diag.cpp`)
Runs sequential `ValidationItem` checks (`Host NTFS`, `Writable`, `Expansion Free Space`, `BitLocker`, `16-Hop Parent Chain`, `Duplicate [locate] Collisions`) and provides a 5,000-line bounded `std::deque<std::wstring>` log viewer.

---

## 4. External CLI Contract Reference

All inbox tools are resolved via `core::resolveSystemToolPath()` (`"<System32>\<exe>"`) or `core::probeSystemToolPath()` for optional WinPE fallback locations:

| Tool | Exact Flags, Subcommands & Quoting Rules | Exit Handling & Fallbacks |
|---|---|---|
| `dism.exe` | `[/English] /Get-WimInfo /WimFile:"<p>" [/Index:<N>]`<br>`/Apply-Image /ImageFile:"<p>" [SWM] /Index:<N> /ApplyDir:<X>:\ [/ScratchDir:<dir>\$vhdbootmgr_scratch_<PID>$]`<br>`/Image:<X>:\ /Add-Driver /Driver:<norm> [/Recurse]`<br>`/Online \| /Image:<X>:\ /Export-Driver /Destination:<norm> [/ScratchDir:<dir>\$vhdbootmgr_scratch_<PID>$]` | Win8+ (`RtlGetVersion`) prepends `/English`; Exit `87` retries without `/English` (keeping `/LogPath:`). `/ApplyDir:<X>:\` & `/Image:<X>:\` MUST stay unquoted. Single `.inf` omits `/Recurse`. `/Online` export is blocked in WinPE in favor of `/Image:<X>:\`; external scratch also accepts writable non-`X:` FAT32/exFAT drives. |
| `diskpart.exe` | `/s "<TEMP>\<prefix>_<pid>_<seq>.txt"` encoded in **legacy ACP** (`LOCALE_IDEFAULTANSICODEPAGE`). Scripts: `select`, `online`, `clean`, `convert gpt\|mbr`, `create partition`, `format quick fs=...`, `set id=... override`, `gpt attributes=0x...`, `shrink querymax\|desired=`, `extend`, `assign`/`remove letter=`, `delete partition override`. | Pre-flight aborts (`exitCode = -1`) on non-ACP chars. `sizeMb == 0` / `extendMb == 0` omits `size=` (`MAX`). ESP wipe tolerates non-zero format exit only when unlocked, non-system, and `\EFI` write-probe passes. |
| `bcdboot.exe` | UEFI: `"<winDirNoTrailSlash>" /s <X:> /f UEFI [/v] [/d] [/addlast] [/nofirmwaresync]`<br>BIOS: `"<winDirNoTrailSlash>" /s <X:> /f BIOS [/v]` | Exit `87` / unknown-flag output progressively drops `/nofirmwaresync` -> `/addlast` -> `/d` on Win7/8 hosts; BIOS mode retries without `/f BIOS` (Win7 `bcdboot`) when `/f BIOS` is unsupported. |
| `bcdedit.exe` | `[ /store X:\EFI\Microsoft\Boot\BCD \| X:\Boot\BCD \| "<file>"]` + `/enum`, `/export`, `/import`, `/create`, `/copy`, `/delete`, `/deletevalue`, `/set`, `/displayorder`, `/default`, `/timeout`, `/bootsequence`. | `OSLOADER /v` non-zero without `looksLikeUnopenedStore` treated as 0-entry store; falls back `/enum /v` -> `/enum` -> `/enum all [/v]`. `/export`/`/import` used ONLY on `ACTIVE_SYSTEM`. |
| `reagentc.exe` | `/setreimage /path "<R:\Recovery\WindowsRE>" /target "<O:\Windows>"` | Probed across `System32` -> `<winRoot>\sources` -> `X:\sources` -> `<exeDir>`. Skipped if absent or Win7-on-Win8+ cross-gen; requires `exitCode == 0`, `Winre.wim`, and valid `ReAgent.xml`. |
| `bootsect.exe` | `<bootsectCmd> /nt60 <bootTarget> /mbr` | Probed across `System32` -> `<winRoot>\sources` / `X:\sources` -> `<exeDir>` -> `<mediaRoot>\boot\bootsect.exe` -> WinPE drive scan (`\boot\` & `\sources\`). Missing/non-zero fails Legacy BIOS bare-metal boot setup cleanly (`repairStandardWindowsMbr` / `installBareMetalBootloader`). |
| `manage-bde.exe` | `-unlock <X:> -RecoveryPassword <48-digit-key>` | Non-zero exit unmounts temporary letter and fails. |
| `wpeutil.exe` / `shutdown.exe` | `wpeutil.exe reboot` (WinPE primary)<br>`shutdown.exe /r /t 0 /f` (last-resort fallback) | Cascade: `wpeutil` -> `InitiateSystemShutdownExW` -> `ExitWindowsEx` -> `shutdown`. |
| `reg.exe` *(unattend)* | `reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE" /v BypassNRO /t REG_DWORD /d 1 /f` | Embedded in `unattend.xml` `specialize` whenever `bypassNro == true` (including `minimalOobeLocalAccountOnly == true`). |
