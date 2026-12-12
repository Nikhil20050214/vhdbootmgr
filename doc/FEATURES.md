# `vhdbootmgr` v1.0 — Features & Capabilities Specification

Verified against [`app.manifest`](../resources/app.manifest), [`menus.cpp`](../src/ui/menus.cpp), [`console.cpp`](../src/ui/console.cpp), and [`screen_*.cpp`](../src/ui/screens/screen_vhdx.cpp).

---

## 1. Environments, Elevation & Global Controls

### Supported Runtime Environments

| Environment | Banner Badge | Runtime Behavior |
|---|---|---|
| **Standard Windows** (7 SP1–11 `24H2+` / Server) | `[Windows]` | Active System BCD edits the live host boot menu; kernel-locked active host ESP blocks direct wipe (`[5]->[R]` warns safely). |
| **Native-Boot VHDX** | `[Windows] [Booted from Virtual Disk]` | Detected via `GetStorageDependencyInformation` (`HOST_VOLUMES`) or `PortableOperatingSystem == 1`. Currently booted image is locked as `[ACTIVE OS]`. |
| **Windows PE (WinPE)** | `[WinPE]` *(plus `[Booted from Virtual Disk]` if applicable)* | Detected via `HKLM\SYSTEM\CurrentControlSet\Control\MiniNT`. Active BCD points to volatile `X:` RAMDisk / boot media (use `[4]->[S]` for External EFI or External MBR `\Boot\BCD`); WinPE boot media (`boot.wim` USB) is protected from wipes (`[WINPE MEDIA]`); `X:` RAMDisk VHDX/DISM targets are blocked; `SAN Policy = OfflineAll` disks prompt to online cleanly; logs/backups/driver-harvest staging redirect off `X:`. |

- **Manifest Gates:** `requireAdministrator`, `activeCodePage=UTF-8`, `longPathAware=true`, `SegmentHeap`, `PerMonitorV2`, and Windows 7–11 `supportedOS` GUIDs.
- **Token Privileges (`acquirePrivileges()`):** Acquires `SeBackupPrivilege`, `SeRestorePrivilege`, `SeTakeOwnershipPrivilege`, `SeShutdownPrivilege`, `SeManageVolumePrivilege`, and `SeSystemEnvironmentPrivilege`.

### TUI Navigation, Input Safety & Persistence
- **Navigation Keys:** `[↑]`/`[↓]`/`[K]`/`[J]`, `[Home]`/`[End]`, `[PgUp]`/`[PgDn]`, `[1]`–`[9]` quick pickers, `[Enter]`, `[Esc]`/`[Q]`.
- **Console Ergonomics:** `[+]`/`[-]` font zoom (`14–36` px) across Main Menu and screens/modals, `[H]`/`[?]` screen Help modal, `[F5]` refresh (where supported), VT100 alternate screen buffer (`\x1b[?1049h`/`l`) with clean state restore, `ENABLE_QUICK_EDIT_MODE` disabled so mouse clicks never stall progress, and `InputPasteGuard` (`Ctrl+V` / `Shift+Ins` / Right-Click path paste with outer quote stripping and multi-line space normalization).
- **Persistent Target Context Banner:** `drawScreenFrame(..., targetContext)` renders a yellow `Target: Disk <N> — ...` summary on Row 4 across Module 5 screens/wizards/confirmations and Module 4 external-EFI prompts.
- **Logging & Backups:** UTF-8 session log (`<exeDir>\vhdbootmgr.log` or off-RAMDisk `%TEMP%\vhdbootmgr.log` in WinPE, rotates `> 5 MiB` normally or `> 1 MiB` on WinPE RAMDisk to `.log.1`); rolling BCD auto-backups (`bcd_YYYYMMDD_HHMMSS[_NN].bcd.bak`, cap `25` newest auto files, keeping `manual_*.bcd.bak` separate) gated by `runBcdMutationWithBackupGate()`; Module 3 session snapshots (`backups\offline_<timestamp>\`, or off-`X:` in WinPE, auto-cleaned and unregistered from `EmergencyRegistry` on exit).

---

## 2. Main Menu ([`ui/menus.cpp`](../src/ui/menus.cpp))

| Key | Module Name | Badge | Entrypoint |
|---|---|---|---|
| `[1]` | Virtual Disk & Sandbox Manager | `[Virtual Disks]` | `runVhdxMenu` |
| `[2]` | Install Windows from ISO | `[OS Installer]` | `runIsoBuilderMenu` |
| `[3]` | Customize Offline Windows | `[Settings]` | `runOfflineCustomizerMenu` |
| `[4]` | Boot Menu & Startup Options | `[Boot Menu]` | `runBcdManagerMenu` |
| `[5]` | Drive Partition & UEFI Boot Setup | `[Drive Setup]` | `runDiskProvisionerMenu` |
| `[6]` | Boot Health Check & Logs | `[Health Check]` | `runDiagnosticsMenu` |
| `[Esc]` / `[Q]` | Exit confirmation modal | — | Clean teardown |

---

## 3. Feature Breakdown by Module (`[1]`–`[6]`)

### Module 1: Virtual Disk & Sandbox Manager (`[1]`, [`screen_vhdx.cpp`](../src/ui/screens/screen_vhdx.cpp))
Scans drive roots and `\vhd\` folders recursively (plus session dirs) and renders a Parent → Child → Grandchild tree with `[Fixed]`/`[Dynamic]`/`[Differencing]` types, `Physical / Virtual` sizes, and priority status badges (`[ACTIVE OS]`, `[MOUNTED <L>:]`, `[OK]`, `[BROKEN PARENT]`, `[ID MISMATCH]`, `[RO]`).

| Hotkey | Action | Protection & Behavior |
|---|---|---|
| `[C]` | Create Standalone VHD/VHDX | Prompts folder (rejects UNC), filename (auto `.vhdx`), size (`1–2040 GB` `.vhd`, `1–65536 GB` `.vhdx`), Dynamic vs Fixed (warns on low space), and GPT+NTFS `"VHD_OS"` vs Blank. |
| `[D]` | Create Differencing Sandbox | Creates child matching `.vhd`/`.vhdx` container family, blocks `ACTIVE_BOOT_OS` parent & UNC, and locks parent `READONLY`. |
| `[R]` | Reset Sandbox Copy | Blocks non-differencing, `ACTIVE_BOOT_OS`, and nodes with local children; stages `.reset_tmp_<pid>` and swaps atomically via `MoveFileExW`. |
| `[M]` | Merge Sandbox into Base | Blocks non-differencing, `ACTIVE_BOOT_OS`, grandchildren, and direct siblings sharing parent/`DataWriteGuid`; merges `MergeDepth=1` and recreates fresh child. |
| `[P]` | Shrink Unused Space (Compact) | Blocks Fixed, `ACTIVE_BOOT_OS`, mounted disks, and parents with children; uses temporary RO + `NO_DRIVE_LETTER` attach for NTFS trim with offline fallback. |
| `[E]` | Expand Virtual Disk | Expands Fixed or Dynamic VHD/VHDX (`ExpandVirtualDisk`) and automatically extends the trailing primary NTFS partition inside the virtual disk (failing cleanly if guest resize is skipped or fails). |
| `[L]` | Reconnect to Base (Relink) | Non-differencing blocked; updates `ParentPath` metadata and marks target parent `READONLY`. |
| `[A]` / `[U]` | Mount / Unmount | `[A]` prompts View Only vs Allow Changes (extra warning if parent has children), supports unpartitioned/RAW disks, and assigns letter; `[U]` flushes & detaches (`DetachVirtualDisk` + `diskpart` fallback). |
| `[S]` | Scan Custom Path | Scans any custom folder path or unlettered volume path for `.vhd`/`.vhdx` images not on default roots. |
| `[O]` | Toggle Read-Only Lock | Blocks `ACTIVE_BOOT_OS` upfront and blocks unlocking while children depend on the image. |
| `[X]` | Delete Virtual Disk | Blocks `ACTIVE_BOOT_OS`; warns if mounted or if dependent children exist. |

---

### Module 2: Install Windows from ISO (`[2]`, [`screen_iso.cpp`](../src/ui/screens/screen_iso.cpp))
Supports `.iso`, mounted optical/folder roots, `.wim`, `.esd`, and split `.swm` sets (automatically skipping `boot.wim`):

- **Mode `[1]` VHDX Install:** Targets Windows 7 (`.vhd` MBR) or Windows 8–11+ (`.vhdx` GPT), configures shared features, applies via DISM, flushes/detaches, and presents a Step 5 Boot Menu chooser (prioritizing same-drive External EFI so host BCD stays clean).
- **Mode `[2]` Standard Bare-Metal Install:** Audited by all **5 bare-metal safety layers** (`SYSTEM DRIVE`, `PAGEFILE`, `VHDX HOST` including raw `PhysicalDrive0..63`, `INSTALL SOURCE`, and `EXE DRIVE`), verifies `BareMetalTargetIdentity` pre-wipe, requires typing exact **`WIPE DISK <N>`**, provisions UEFI GPT (`500 MB EFI + 16 MB MSR + OS + Recovery`; requires `>= 560 MiB` disk) or BIOS MBR (`500 MB Active System Reserved + OS + id=27 WinRE`, `<= 2 TiB`), stages `Winre.wim`, installs & verifies `bcdboot` + `bootsect`, and hides Boot/Recovery drive letters.
- **Shared Deployment Checklist (`[1-9]`, `[S]` Start):**
  1. First-Time Setup (`Auto Admin` / `Standard OOBE` + Win11 `24H2+` `<LocalAccounts>` / `Stock Setup`)
  2. Local Admin Username
  3. Custom PC Name
  4. Win11 Hardware Bypass & Auto-BitLocker Opt-Out (version-gated)
  5. Drivers (`None`, `Folder/.inf`, or `Copy Non-Microsoft Drivers from Master PC` — arch-checked & pre-exported before disk wipe)
  6. USB/NVMe Boot & Fast Startup Tweaks
  7. *(Standard)* `GPT_UEFI` vs `MBR_BIOS`
  8. *(Standard)* WinRE Recovery (`0 MB` `< 18 GiB`, `750 MB` `18–20 GiB`, `1000 MB` `>= 20 GiB`)
  9. *(Standard)* Volume Label & NVRAM Mode (`Keep Master PC Untouched` vs `Update PC NVRAM`)

---

### Module 3: Customize Offline Windows (`[3]`, [`screen_customizer.cpp`](../src/ui/screens/screen_customizer.cpp))
Discovers offline Standard Windows drives (`[Std Drive]`), unmounted/offline volumes, and VHD/VHDX images (or `[C]` custom path; blocks live running OS drive). Performs read-only metadata discovery (`copy-before-RegLoadKeyW` + hibernation check), gates edits behind `View Only` vs `Allow Changes`, renders a 2-line OS telemetry header, snapshots `SYSTEM`/`SOFTWARE`/`.LOG*`/`unattend.xml` before the first write, and offers `[R]` sandbox reset before relink on RW base-image exit.

| Key | Option | Risk Badge | Summary |
|---|---|---|---|
| `[1]` | Windows To Go Portable Mode | `[CAUTION]` | Toggles `PortableOperatingSystem` across offline ControlSets. |
| `[2]` | USB & External NVMe Boot Support | `[SAFE]` | Writes `BootDriverFlags=0x14` (or Win7 `usbstor`..`usbxhci` `Start=0` + `30s` PnP timeout). |
| `[3]` | Disable Fast Startup | `[SAFE]` | Sets `HiberbootEnabled=0` and `HibernateEnabled=0`. |
| `[4]` | Change Offline PC Name | `[SAFE]` | NetBIOS-sanitized name (`1..15` chars) across all ControlSets & Tcpip hostnames. |
| `[5]` | Install Drivers from Folder / `.inf` | `[CAUTION]` | DISM `/Add-Driver` with `/ScratchDir` redirected off `X:` in WinPE. |
| `[6]` | Copy Drivers from This PC | `[CAUTION]` | Exports host drivers (`/Online`) or offline Windows partition drivers (`/Image` in WinPE, staging off `X:`) & injects offline (blocks arch mismatch). |
| `[7]` | Automated First-Time Setup | `[CAUTION]` | Writes UTF-8 `Windows\Panther\unattend.xml` (overwrite prompt if present). |
| `[8]` | Skip Win11 Hardware & Account Checks | `[CAUTION]` | Blocked Win7/8; Win10 skips `LabConfig`; Win11 injects `LabConfig`/`MoSetup`/`BypassNRO`/`HideOnlineAccountScreens` (Win11 `24H2+` advises `[7]` `<LocalAccounts>` `unattend.xml` & `POPCNT`/`SSE4.2`). |
| `[9]` | Advanced Registry Editor | `[HIGH RISK]` | Normalized `REG_DWORD` / `REG_SZ` editor across `SYSTEM` or `SOFTWARE`. |
| `[U]` | Revert All Changes *(Session Undo)* | `[Undo]` | Unloads temporary hives and restores pre-edit binary hives and `unattend.xml`. |

---

### Module 4: Boot Menu & Startup Options (`[4]`, [`screen_bcd.cpp`](../src/ui/screens/screen_bcd.cpp))
Displays Boot Manager timeout, `displayorder` entries (`#1`, `#2`, ...), `[DEFAULT]`, `[CURRENT]`, `[Classic]`, and `[Auto-HW]` badges, including clean `0`-entry Boot Manager states.

- **`[S]` Store Switcher:** Switch between Active System BCD, temporarily mounted External EFI (`\EFI\Microsoft\Boot\BCD`) or External Legacy BIOS MBR (`\Boot\BCD`) partitions (shows `Use Option 1` if host-locked; prompts with `Target:` banner to initialize a clean 0-entry Windows Boot Manager when empty), or custom `.bcd` files.
- **Entry & Menu Actions:** `[Enter/E]` Edit submenu (`[1]` Rename, `[2]` Path / Auto-Find vs Fixed Drive, `[3]` `detecthal`, `[4]` Classic vs Modern menu, `[5]` Duplicate, `[6-7]` Reorder); `[A]` Add VHD/VHDX (`[1-9]`/`[C]`, 4 Win8+/Win7 modes + Read-Only pre-check, automatically sets `{default}` on newly initialized 0-entry stores); `[D]` Make Default; `[T]` Timeout (`0–9999`); `[L]` Classic Text Menu; `[B]` One-Shot Boot & Immediate Reboot; `[X]` Delete Entry (blocks `{bootmgr}`, `{fwbootmgr}`, `{current}`, active UUID, `{memdiag}`, and settings containers, and prompts an extra confirmation warning before deleting WinPE/WinRE `ramdisk=` entries); `[U]` Backup & Restore (`[1]` Quick Save, `[2-9]`+ Restore, `[S]` Manual Export `manual_*.bcd.bak`, `[L]` Manual Import/Validate).

---

### Module 5: Drive Partition & UEFI Boot Setup (`[5]`, [`screen_disk.cpp`](../src/ui/screens/screen_disk.cpp))
Split view with Row-4 `Target:` banner, Physical Disks table (with `[WINPE MEDIA]`, `[DYNAMIC LDM]`, and `[OFFLINE]` status tags), proportional visual layout bar, and Partition table identifying `NTFS`, `FAT32`, `exFAT`, `ext2/3/4`, `Btrfs`, `XFS`, `Linux Swap`, `BitLocker`, `MSR`, and `RAW` via raw boot-sector forensics.

- **`[C]` Custom Partition Manager (Plan-Then-Execute, Basic Disk Safe):**
  - Stages `[N]` Create in Gap (`NTFS`/`FAT32`/`exFAT`/GPT `EFI FAT32`/GPT `16 MB MSR` with duplicate-MSR check), `[S]` Shrink NTFS, `[E]` Extend Volume (with Basic-disk right-hand contiguity check & diagnostics naming blocking/extendable partitions), `[F]` Format & Convert Role (auto-converts GPT EFI <-> Basic Data Type IDs & attributes), and `[X]` Delete Partition into an in-memory Pending Plan.
  - Displays live `CURRENT:` vs `PLANNED:` layout bars, supports `Enter`/`MAX` for `100%` gap claiming, `[Z]` Undo, `[D]` Discard, `[H]` Help, live `[L]` Drive Letter (Assign/Change/Remove when plan empty), and `[A]` Apply (requiring typed **`APPLY PLAN`** when Format or Delete is queued).
- **`[S]` Setup / Repair Boot Files (Non-Destructive, UEFI & MBR BIOS):**
  - Cross-disk EFI/MBR boot partition selection or missing-ESP creation (`260–500 MB` FAT32) on GPT drives, plus Active MBR partition setup (`\Boot\BCD` + `bcdboot /f BIOS` + `bootsect /nt60 /mbr`) on Legacy BIOS drives.
  - `[1]` Standard Windows OS Partition (`repairStandardWindowsEfi` / `repairStandardWindowsMbr`, BitLocker 48-digit unlock), `[2]` Virtual Disk (`scaffoldUefiBootloader` / MBR VHDX registration), or `[3]` Initialize Empty Windows Boot Manager (`0` entries, backs up existing Microsoft BCD while keeping all third-party `\EFI\*` bootloaders intact).
- **`[R]` Wipe & Rebuild EFI Bootloader (Formats ESP `<= 1 GiB`):**
  - Supports `[0] Start Empty` (`0`-entry Boot Manager) or selective Boot Entries Checklist (pre-checking only non-WinPE Windows installs on the ESP's own disk), BitLocker unlock, and red `\EFI\*` third-party bootloader warnings before typed **`REBUILD`** confirmation.
- **`[P]` Prepare Blank Drive:** Full 5-layer safety check + `BareMetalTargetIdentity` verification + typed **`WIPE DISK <N>`** confirmation -> wipes drive into `500 MB EFI + 16 MB MSR + NTFS \vhd\` (`>= 560 MiB` disk) with a 0-entry clean BCD store and hides ESP.

---

### Module 6: Boot Health Check & Logs (`[6]`, [`screen_diag.cpp`](../src/ui/screens/screen_diag.cpp))
Runs a 6-point pre-flight check on any listed or custom (`[C]`) `.vhd`/`.vhdx`:
1. Host Drive Format (`NTFS`) *(Critical)*
2. Writable File Attributes (no `READONLY`, `ENCRYPTED`, `COMPRESSED`) *(Critical)*
3. Free Space for Full Virtual Expansion (`free >= virtual - physical`) *(Critical)*
4. Host Drive BitLocker Status (`propsys.dll` + `-FVE-FS-` + lock probe) *(Warning)*
5. Differencing Parent Chain Integrity (`<= 16` hops, cycle/existence/`UniqueId` check) *(Critical)*
6. Duplicate `[locate]` Path Collisions (`A:`–`Z:`, unwinding `SUBST`/Volume GUIDs) *(Warning)*

Includes contextual `[F]` Read-Only unlock directly inside failed reports and `[L]` 5,000-line UTF-8/ACP Log Viewer.
