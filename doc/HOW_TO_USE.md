# vhdbootmgr v1.0 — Complete User Manual & Playbooks

Welcome to **vhdbootmgr**! This guide explains how to launch the program, navigate every screen safely, understand all safety badges and typed confirmations, and follow step-by-step playbooks for common Windows VHDX, Dual-Boot, Bare-Metal, and UEFI recovery workflows.

## Table of Contents

1. [Requirements, Environments, and First Launch](#1-requirements-environments-and-first-launch)
2. [Keyboard Shortcuts, Copy/Paste, and Logs](#2-keyboard-shortcuts-copypaste-and-logs)
3. [Safety Gates, Badges, and Typed Confirmations](#3-safety-gates-badges-and-typed-confirmations)
4. [Module-by-Module Walkthrough](#4-module-by-module-walkthrough)
   - [`[1]` Virtual Disk and Sandbox Manager](#1-virtual-disk-and-sandbox-manager)
   - [`[2]` Install Windows from ISO (VHDX & Bare-Metal Standard)](#2-install-windows-from-iso)
   - [`[3]` Customize Offline Windows (Tweaks, Drivers, Undo)](#3-customize-offline-windows)
   - [`[4]` Boot Menu and Startup Options (BCD Manager)](#4-boot-menu-and-startup-options-bcd-manager)
   - [`[5]` Drive Partition and Boot Setup (Plan-Then-Execute & UEFI / MBR Tools)](#5-drive-partition-and-boot-setup)
   - [`[6]` Boot Health Check and Logs](#6-boot-health-check-and-logs)
5. [Real-World Step-by-Step Playbooks](#5-real-world-step-by-step-playbooks)
6. [Troubleshooting and Frequently Asked Questions](#6-troubleshooting-and-frequently-asked-questions)

---

## 1. Requirements, Environments, and First Launch

### Prerequisites
- **Operating System:** Windows 7 SP1, Windows 8/8.1, Windows 10, Windows 11 (including 24H2+), Windows Server, or Windows PE (WinPE).
- **Administrator Privileges:** The embedded manifest automatically triggers UAC on Full Windows; in WinPE it runs elevated automatically.
- **NTFS Host Partition (UEFI/VHDX Native Boot of Windows 8/10/11):** VHD/VHDX files cannot native-boot from FAT32, exFAT, or network shares.

### Environment Modes (Shown in Top-Right Banner)

- **`[Windows]`** — Running from normal desktop/server Windows.
  - **Active System BCD** edits your PC's live Windows boot menu.
  - Windows locks your running PC's EFI partition against wiping. To wipe/rebuild the EFI partition of your currently running Windows disk, boot into a WinPE USB and run Module `[5]` → `[R]`.
- **`[Windows] [Booted from Virtual Disk]`** *(or `[WinPE] [Booted from Virtual Disk]`)* — Running from inside a booted `.vhd` or `.vhdx` OS.
  - Your live booted image is tagged `[ACTIVE OS]` in Module `[1]` and protected from deleting, resetting, merging, compacting, or Read-Only toggling.
- **`[WinPE]`** — Running from a Windows PE recovery or installation USB stick.
  - The default **Active System BCD** inside WinPE points only to the temporary `X:` RAMDisk. Before editing boot menus in `[4]`, press `[S]` to switch to your real drive's External EFI or External MBR (`\Boot\BCD`) boot partition.

> **Tip:** Place `vhdbootmgr.exe` on a writable USB data partition (not `X:\`) so `vhdbootmgr.log` and `backups\` persist across reboots.

---

## 2. Keyboard Shortcuts, Copy/Paste, and Logs

### Global Controls (Every Screen)

| Key | Action |
| :--- | :--- |
| `Up` / `Down` or `K` / `J` | Move highlight cursor up / down |
| `Home` / `End` | Jump to first / last row |
| `PgUp` / `PgDn` | Scroll faster through long lists, modals, or logs |
| `1` – `9` | Instant-select numbered menu choices |
| `Enter` | Select / open / confirm highlighted item |
| `+` / `=` | Increase console text size (+2 px, up to 36 px) |
| `-` / `_` | Decrease console text size (-2 px, down to 14 px) |
| `H` or `?` | Open detailed Help guide for the current screen |
| `F5` | Refresh / rescan disks, virtual disks, or logs |
| `Esc` or `Q` | Cancel prompt / close popup / return to previous menu |

### Pasting Paths Quickly
Because elevated Admin consoles block drag-and-drop from non-elevated Explorer windows:
1. In Windows Explorer, hold `Shift` + Right-Click a file → **Copy as path**.
2. Inside any `vhdbootmgr` text prompt, press `Ctrl+V`, `Shift+Insert`, or Right-Click (outside Windows Terminal) to paste. Surrounding `"..."` quotes are stripped automatically.

### QuickEdit Disabled by Design
Mouse QuickEdit selection is disabled so clicking inside the window while `DISM` or `diskpart` runs **never** freezes installation progress.

### Where Logs & Backups Are Saved
- **Session Log:** `<exe folder>\vhdbootmgr.log` (falls back off `X:` or to `%TEMP%\` in WinPE). Automatically rotates logs larger than `5 MiB` (or `1 MiB` on WinPE `X:` RAMDisk) to `.log.1`.
- **BCD Backups:** `<exe folder>\backups\` (falls back to `%TEMP%\vhdbootmgr_backups\`). Every BCD edit saves an automatic backup first (keeps the newest 25).
- **Module 3 Snapshots:** Before your first edit in **Allow Changes** mode, saves a temporary snapshot (`SYSTEM`, `SOFTWARE`, `unattend.xml`) off WinPE `X:` RAMDisk for 1-key `[U]` Undo, and removes it automatically on clean exit.

---

## 3. Safety Gates, Badges, and Typed Confirmations

### 5-Layer Disk & Partition Protection
Destructive actions block automatically if the target disk or partition holds:
1. Active running Windows OS (`C:` or WinPE `X:`, plus the physical WinPE `boot.wim` boot USB/media)
2. Active kernel-locked Boot / BCD store
3. Active Windows pagefiles (`pagefile.sys`)
4. Host volume of any attached VHD/VHDX/ISO
5. The drive hosting `vhdbootmgr.exe` (or your selected ISO/WIM source)

### Persistent Target Context Banner (Modules 4 & 5)
Row 4 directly beneath the screen title always displays hardware identity:

```text
Target: Disk <N> — <Model> | Part <P>: <Role/FS> (<Size>, <Letter/Hidden>)
```

Always double-check this line before confirming any change.

### Typed Safety Confirmations (Case-Sensitive)

| Action | Required Confirmation |
| :--- | :--- |
| `[2]` → `[2]` Wipe & Standard Install onto Disk N | `WIPE DISK <N>` |
| `[5]` → `[P]` Erase Entire Disk N & Prep GPT | `WIPE DISK <N>` |
| `[5]` → `[R]` Wipe & Rebuild EFI Partition Only | `REBUILD` |
| `[5]` → `[C]` → `[A]` Apply Plan with Format or Delete | `APPLY PLAN` |

All other prompts use clear `[Y]` / `[N or Esc]` dialogs.

---

## 4. Module-by-Module Walkthrough

### `[1]` Virtual Disk and Sandbox Manager

Automatically scans drive roots and `\vhd\` folders for `.vhd` and `.vhdx` images and displays parent → child chains as an indented tree.

#### Status Badges

| Badge | Meaning |
| :--- | :--- |
| `[ACTIVE OS]` | Currently booted VHDX (cannot be edited or deleted while running) |
| `[MOUNTED X:]` | Attached as a drive letter right now |
| `[OK]` | Healthy standalone image or properly linked child |
| `[BROKEN PARENT]` | Base image missing or moved → use `[L]` Relink or check path |
| `[ID MISMATCH]` | Parent was modified after child creation → use `[R]` Reset |
| `[RO]` | Read-Only lock enabled (recommended for shared Base images; Windows native boot **cannot** boot an `[RO]` image directly — create a writable Sandbox Copy `[D]` to boot instead) |

#### Menu Keys
- **`[C]` Create New VHDX:** Prompts folder (defaults to `<Drive>:\vhd`), filename, virtual size in GB (`1–2040 GB` for `.vhd`, `1–65536 GB` for `.vhdx`), Dynamic vs. Fixed size, and GPT+NTFS formatting vs. Blank disk.
- **`[D]` Create Sandbox Copy (Differencing Child):** Creates a lightweight copy linked to the selected Base image and marks the Base image `[RO]`. Boot the Sandbox Copy instead of the Base image so you can discard mistakes anytime.
- **`[R]` Reset Sandbox Copy:** Replaces a child sandbox cleanly with a fresh zero-change copy while keeping the exact same filename for your Boot Menu. (Must have no children.)
- **`[M]` Save Sandbox Changes into Base (Merge):** Pushes changes from a sandbox up into its direct parent and builds a fresh clean sandbox. Blocked if sibling sandboxes or grandchildren exist.
- **`[P]` Compact:** Reclaims unused blocks from an unmounted, childless Dynamic/Differencing disk (falls back to offline compaction if online attach is unavailable).
- **`[E]` Expand:** Enlarges the virtual capacity (`1–2040 GB` `.vhd`, `1–65536 GB` `.vhdx`) of an unmounted disk and automatically extends the trailing primary NTFS partition inside it.
- **`[L]` Relink Parent:** Updates the parent path inside a moved differencing disk. Do not use if parent contents already changed — use `[R]` Reset instead.
- **`[A]` Mount Drive / `[U]` Unmount Drive:** `[A]` lets you pick `[1]` View Only (Read-Only) or `[2]` Allow Changes (Read-Write). If mounting a Base image Read-Write that has Sandbox children, it warns you first because modifying a parent breaks child links.
- **`[O]` Toggle Read-Only Lock:** Locks or unlocks the file's Read-Only attribute (blocked while children depend on it or on `[ACTIVE OS]`).
- **`[S]` Scan Custom Path:** Scans an arbitrary directory or unlettered volume path for `.vhd`/`.vhdx` images.
- **`[X]` Delete:** Permanently removes a disk (blocked on `[ACTIVE OS]`; warns if children exist).

---

### `[2]` Install Windows from ISO

Choose between two deployment modes:
- **`[1]` VHDX Install** — Deploys Windows inside a single `.vhdx` (Win 8–11+ GPT) or `.vhd` (Win 7 MBR) file without touching existing drives.
- **`[2]` Standard Install** — Wipes one chosen non-system drive and installs Windows onto bare-metal partitions cleanly.

#### Step 1 — Pick Media & Edition
Auto-detects `.iso` files in `.\iso\`, `<exeDir>\iso\`, or `.\`. You can also paste any `.iso`, mounted DVD drive (`E:`), `install.wim`, `install.esd`, or `install*.swm` path, then pick the Windows edition (Home, Pro, etc.) from the numbered list.

#### Step 2 — Configure Shared Deployment Checklist (`[1]`–`[9]`, press `[S]` to Start)
- **`[1]` First-Time Setup Mode:**
  - **Auto Admin:** Skips OOBE completely and creates an auto-logon local Admin.
  - **Standard OOBE:** Lets you finish OOBE manually while allowing a Local Account (on Win 11 24H2+, generates `<LocalAccounts>` cleanly).
  - **Stock Setup:** Unmodified Microsoft OOBE.
- **`[2]` Local Admin Account:** Customize username (active in Auto Admin or 24H2+ OOBE).
- **`[3]` Custom PC Name:** Leave blank for random `DESKTOP-XXXXXX` or enter a custom name.
- **`[4]` Win11 Bypasses:** Skips TPM/RAM/SecureBoot/CPU checks & Auto-BitLocker (Win 10 disables Auto-BitLocker only; Win 7/8 `N/A`).
- **`[5]` Add Drivers:** None, Folder/`.inf`, or Copy Non-Microsoft Drivers from this Master PC (in WinPE, exports offline Windows partition drivers via `DISM /Image` while staging off `X:`; blocks architecture mismatch).
- **`[6]` USB/NVMe Tweaks:** Enables `BootDriverFlags=0x14` (or Win 7 USB boot drivers) and disables Fast Startup.
- **`[7]` Boot Style *(Standard only)*:** UEFI (GPT) vs. Legacy BIOS (MBR; max 2 TiB).
- **`[8]` WinRE Recovery *(Standard only)*:** Auto-sizes the Recovery partition (skipped on drives `< 18 GiB`).
- **`[9]` Label & Firmware Mode *(Standard only)*:** Partition label (`"Windows"`) and firmware mode (**Keep Master PC Untouched** vs. **Update PC NVRAM**).

#### Step 3 — Deployment & Boot Registration
- **VHDX Install:** Creates image → DISM applies OS → applies tweaks/drivers → flushes & detaches → Step 5 asks **which** Boot Menu should receive the entry (prioritizes same-drive External EFI so your PC's main BCD stays clean).
- **Standard Install:** Pre-exports Master-PC drivers *before* touching disks → verifies hardware identity → prompts typed `WIPE DISK <N>` → partitions, applies OS, stages WinRE, installs UEFI/BIOS bootloader, hides Boot/Recovery letters, and flushes disk caches.

---

### `[3]` Customize Offline Windows

Works on **both** Standard Windows drives (e.g., `D:\Windows` — never your active `C:\`) and VHD/VHDX images (or press `[C]` for a custom folder/file path).

Choose **`[1]` View Only** (safe inspection) or **`[2]` Allow Changes** (Read-Write). The header displays OS Name, Build, Architecture, ComputerName, and current flags. Before your first edit, `vhdbootmgr` automatically snapshots `SYSTEM`, `SOFTWARE`, and `unattend.xml` so you can undo everything at any time.

#### Options & Risk Badges

| Key | Option | Risk | Notes |
| :--- | :--- | :--- | :--- |
| `[1]` | Windows To Go Portable Mode | `[CAUTION]` | Toggles `PortableOperatingSystem` |
| `[2]` | USB & External NVMe Boot Support | `[SAFE]` | Configures early storage boot drivers |
| `[3]` | Disable Fast Startup | `[SAFE]` | Prevents hibernation locks on VHDX |
| `[4]` | Change Offline PC Name | `[SAFE]` | Updates NetBIOS/ComputerName across hives |
| `[5]` | Install Drivers from Folder / `.inf` | `[CAUTION]` | Redirects DISM scratch off `X:` in WinPE |
| `[6]` | Copy Drivers from This PC | `[CAUTION]` | Host `/Online` or WinPE offline Windows `/Image` harvest (blocks arch mismatch) |
| `[7]` | Automated First-Time Setup | `[CAUTION]` | Writes `Panther\unattend.xml` |
| `[8]` | Skip Win11 Hardware & Account Checks | `[CAUTION]` | Injects `LabConfig`/`MoSetup` & `BypassNRO` (24H2+ advises `[7]` `<LocalAccounts>` & `POPCNT`/`SSE4.2`) |
| `[9]` | Advanced Registry Editor | `[HIGH RISK]` | Writes DWORD or String into `SYSTEM`/`SOFTWARE` |
| `[U]` | Revert All Changes from Session | `[Undo]` | Appears after first edit; restores session snapshot |

#### Exiting After Editing a Base Image
If you edited a Base VHDX that has child sandboxes, `vhdbootmgr` offers to `[R]` Reset those children cleanly before falling back to Relink.

---

### `[4]` Boot Menu and Startup Options (BCD Manager)

Displays your Boot Menu sorted by `displayorder` (`#1`, `#2`, ...) with `[DEFAULT]`, `[CURRENT]`, `[Classic]` (F8 Safe Mode enabled), and `[Auto-HW]` (`detecthal`) badges.

#### Store Switcher (`[S]`)
- **`[1]` Active System Boot Menu:** Your running PC — or `X:` RAMDisk inside WinPE.
- **External EFI / MBR Partitions:** Mounts a temporary drive letter, flushes, and hides it on exit (supports both `\EFI\Microsoft\Boot\BCD` and Legacy BIOS `\Boot\BCD`). A live locked host store cleanly shows `"Use Option 1"`.
- **Empty External Boot Store Prompt:** If an external EFI ESP or MBR Active partition has **no** Microsoft BCD yet, shows the Target banner and offers `[Y]` to initialize a clean 0-entry Windows Boot Manager and open it right away.
- **Open Custom `.bcd` File:** Opens any standalone `.bcd` store file.

#### Main Keys
- **`[Enter / E]` Edit Highlighted Entry:** `[1]` Rename, `[2]` Change VHD Path / Auto-Find vs. Fixed Drive, `[3]` Toggle `detecthal`, `[4]` Classic vs. Modern menu, `[5]` Duplicate, `[6]` Move Up, `[7]` Move Down.
- **`[A]` Add Virtual Disk to Boot Menu:** Lists found VHDXs or accepts a custom path; offers Win 8+ / Win 7 and Auto-Find `[locate]` vs. Fixed Drive + Read-Only check.
- **`[D]` Set Default:** Sets the highlighted entry as Default.
- **`[T]` Timeout:** Sets Boot Menu timeout (`0–9999` seconds).
- **`[L]` Classic Text Menu:** Switches the Default OS to Classic Text Menu (enables the F8 Safe Mode menu).
- **`[B]` One-Shot Boot & Restart Now:** Boots the selected entry once on the next restart without changing your permanent default.
- **`[X]` Delete Entry:** Deletes the selected entry (Active OS, `{bootmgr}`, `{fwbootmgr}`, and `{memdiag}` are blocked).
- **`[U]` Backup & Restore Submenu:**
  - `[1]` Quick Save Backup Now
  - `[2–9]+` Restore Listed Backup
  - `[S]` Save Backup to Manual File
  - `[L]` Load / Restore Any `.bcd` File

---

### `[5]` Drive Partition and Boot Setup

The top panel lists physical drives (NVMe/SATA/USB/SCSI/Virtual, GPT/MBR/RAW, Status). The bottom panel draws a proportional layout bar:

```text
[1:EFI 500M] [2:NTFS 100G] [FREE 4G]
```

It cleanly classifies NTFS, FAT32, exFAT, `ext2/3/4`, Btrfs, XFS, Linux Swap, BitLocker, MSR, and RAW partitions.

#### A. `[C]` Custom Partition Manager *(Plan-Then-Execute, Basic Disk Safe)*
Stages all edits into an in-memory **Pending Plan** first and displays `CURRENT:` vs. `PLANNED:` layout bars so you can verify everything before writing to disk.
- **`[N]` Stage Create Partition in Unallocated Gap (`>= 16 MB`):** NTFS, FAT32, exFAT, GPT EFI FAT32 (`>= 32 MB`), or GPT 16 MB MSR (auto-detects whether the disk already has an MSR). Press `Enter` or type `MAX` to claim 100% of the gap.
- **`[S]` Stage Shrink NTFS Volume:** Queries `diskpart shrink querymax` bounds before staging.
- **`[E]` Stage Extend Volume:** Extends into contiguous right-hand unallocated space (`Enter` / `MAX` claims 100%). Basic disks cannot extend across a partition in the middle — the popup explicitly names which partition is blocking you and which partition *can* extend.
- **`[F]` Stage Format & Convert Role:** Formats to NTFS, FAT32, exFAT Basic Data, or GPT EFI FAT32, automatically converting GPT EFI ↔ Basic Data Type IDs.
- **`[X]` Stage Delete Single Partition:** Warns on Linux, BitLocker, or Offline OS partitions.
- **`[L]` Live Drive Letter Options:** Assign, Change, or Remove & Hide drive letters (requires an empty pending plan).
- **`[A]` Apply Plan:** Shows a complete summary; requires typing `APPLY PLAN` if Format or Delete is in the queue; executes step-by-step matching GUID/offsets.
- **`[Z]` Undo Last Step** | **`[D]` Discard Plan** | **`[H]` Help Modal**

#### B. `[S]` Setup / Repair Boot Files *(Non-Destructive, UEFI & MBR BIOS)*
Preserves GRUB, `systemd-boot`, rEFInd, and existing BCD entries. On **GPT** disks, uses an existing ESP, a cross-disk ESP, or creates a missing 260–500 MB FAT32 ESP (`\EFI\Microsoft\Boot\BCD`). On **Legacy BIOS MBR** disks, configures an Active System Reserved / OS partition (`\Boot\BCD` via `bcdboot /f BIOS` + `bootsect /nt60 /mbr`):
- **`[1]` Repair / Add Standard Windows OS Partition:** E.g., `D:\Windows` (includes BitLocker 48-digit recovery-key unlock if locked).
- **`[2]` Install Boot Files & Add VHD / VHDX Auto-Find Entry**
- **`[3]` Initialize Empty Windows Boot Manager (0 OS Entries):** Backs up any existing Microsoft BCD to `backups\` and keeps all `\EFI\*` bootloaders intact.

#### C. `[R]` Wipe & Rebuild EFI Bootloader *(Formats ESP `<= 1 GiB` Only)*
Scans Windows OS installs, BitLocker volumes, and VHDXs, then opens a checklist:
- **`[0]` Start Empty:** Deploy a clean 0-entry Windows Boot Manager right away.
- **`[Space]`** Toggle individual Windows OS or VHDX entries.
- **`[A]` / `[N]`** Check All / Clear All.
- **`[B]`** Unlock BitLocker.

Active Windows on *other* drives starts unchecked so unwanted entries are never added automatically. Scans `\EFI\*` before wiping, warns in **RED** about Linux/GRUB/rEFInd folders that would be deleted, and requires typing `REBUILD`.

#### D. `[P]` Prepare Blank Drive *(Erase Entire Disk)*
Protected by all 5 safety layers and requires typing `WIPE DISK <N>`. Wipes the selected drive (`>= 560 MiB`) into `500 MB FAT32 EFI` + `16 MB MSR` + `NTFS Data (\vhd\)` with a clean 0-entry Windows Boot Manager, and hides the EFI drive letter.

---

### `[6]` Boot Health Check and Logs

Pick any discovered VHD/VHDX (or press `[C]` to paste a custom path) to run a **6-Point Pre-Flight Boot Readiness Scan**:

| # | Check | Severity | Details |
| :--- | :--- | :--- | :--- |
| 1 | Host Drive Format (NTFS) | **Critical** | Blocks FAT32, exFAT, and UNC network paths |
| 2 | Writable File Check | **Critical** | Blocks Read-Only, EFS encrypted, and NTFS compressed files |
| 3 | Free Space for Full Virtual Size | **Critical** | Verifies Dynamic/Differencing expansion room |
| 4 | Host Drive BitLocker Protection | **Warning** | Informs about BitLocker locks |
| 5 | Parent Chain Integrity | **Critical** | Walks up to 16 hops checking loops and GUIDs |
| 6 | Duplicate `[locate]` Path Collisions | **Warning** | Catches identical `\vhd\` paths across drives |

- If Read-Only failed, press **`[F]`** right inside the report to unlock and re-scan.
- Press **`[L]`** on the main `[6]` screen to view the newest 5,000 lines of `vhdbootmgr.log`.

---

## 5. Real-World Step-by-Step Playbooks

### Playbook 1: Create a Portable Windows 11 USB/NVMe SSD with Sandbox Protection
1. Connect your target external NVMe/USB drive.
2. Open `[5]` Drive Setup → highlight that drive → press `[P]` Prepare Blank Drive → type `WIPE DISK <N>` → enter a label (e.g., `VHD_OS`).
3. Return to Main Menu → `[2]` Install Windows from ISO → `[1]` VHDX Install.
   - Save to `<USB>:\vhd\win11_base.vhdx` (e.g., 64 GB, Dynamic, GPT+NTFS).
   - Configure tweaks (`[4]` Bypass, `[6]` USB/NVMe Boot ON).
   - On Step 5 (**Choose Target Boot Menu**), pick **Skip** (you want to boot the Sandbox copy, not the Base).
4. Open `[1]` Virtual Disks → select `win11_base.vhdx` → press `[D]` Create Sandbox Copy → name it `win11_sandbox.vhdx` (Base becomes `[RO]` automatically).
5. Open `[5]` Drive Setup → select the USB drive → press `[S]` Setup EFI → pick `[2]` Virtual Disk → select `\vhd\win11_sandbox.vhdx`. *(Only touches the USB's EFI partition — your PC's BCD stays untouched.)*
6. Open `[6]` Health Check → test `win11_sandbox.vhdx` → confirm **READY TO BOOT**.

### Playbook 2: Bare-Metal Windows Install (From Master PC or WinPE)
1. Connect the target blank drive (or boot the target PC via a WinPE USB).
2. Open `[2]` Install Windows from ISO → `[2]` Standard Install → select ISO & edition → select target drive.
3. Review checklist `[1]`–`[9]`:
   - Set `[5]` **Copy Non-Microsoft Drivers from Master PC** (from live OS via `/Online` on a Master PC, or harvested from an existing offline Windows partition via `/Image` when running in WinPE).
   - Check `[7]` UEFI (GPT) vs. Legacy (MBR), `[8]` WinRE Recovery, and `[9]` NVRAM mode:
     - **On Master PC:** Keep Master PC Untouched
     - **In WinPE on target PC:** Update PC NVRAM
4. Press `[S]`, verify Drive Model/Serial/Size, and type `WIPE DISK <N>`.

### Playbook 3: Safely Partition a Dual-Boot Linux + Windows Drive (`[C]`)
1. Open `[5]` Drive Setup → select your disk → press `[C]` Custom Partition Manager.
2. Highlight your Windows NTFS partition → press `[S]` Shrink → enter MB.
3. Review the `CURRENT:` vs. `PLANNED:` layout bars and the new Unallocated Gap.
4. Press `[N]` Create → pick NTFS / FAT32 / exFAT → enter size or `MAX` → enter label.
5. Review the Pending Plan list (undo any mistake with `[Z]`).
6. Press `[A]` Apply Plan → confirm → execute safely without touching Linux.

### Playbook 4: Recover a Broken EFI Partition Without Adding Wrong OS Entries
1. Boot into Windows (or WinPE USB if the broken ESP is on your main drive).
2. Open `[5]` → select the drive with the ESP → press `[R]` Wipe & Rebuild EFI.
   - If your ESP is on a different drive, pick it from the cross-disk list.
   - If third-party folders (`\EFI\ubuntu`, `\EFI\refind`) exist and you want to **keep** them, press `Esc` and use `[S]` → `[1]`/`[2]`/`[3]` instead of `[R]`.
3. In the Boot Entries Checklist:
   - Press `[0]` **Start Empty** for a completely blank 0-entry Boot Manager, **or**
   - Check **only** the Windows/VHDX installs you actually want in the boot menu.
4. Type `REBUILD` to execute cleanly.

---

## 6. Troubleshooting and Frequently Asked Questions

**Q: My VHDX fails at boot with BSOD `0x12F` or "inaccessible / read-only"?**  
**A:** Windows Native Boot refuses to boot a file with the Read-Only attribute `[RO]`, NTFS compression, or EFS encryption — or you tried booting the `[RO]` Base image directly instead of its writable Sandbox Copy. Run `[6]` Health Check: if it is a standalone disk, press `[F]` inside the report to clear `[RO]`; otherwise boot its `[D]` Sandbox Copy.

**Q: Why does `[5]` → `[C]` → `[E]` Extend say I cannot extend Part 2 when 50 GB is free?**  
**A:** Windows Basic disks can **only** extend a partition into unallocated space immediately to its **right**. If another partition (such as a 500 MB EFI or Recovery partition) sits between Part 2 and the free gap, Part 2 cannot jump over it. The dialog tells you exactly which partition sits in the way and which partition sits next to the free space.

**Q: Why did `[5]` → `[R]` fail or warn about "active Windows locks the live ESP"?**  
**A:** Windows locks its own live EFI System Partition BCD hive while booted. Use `[4]` → Option 1 for normal boot menu edits, or boot from WinPE to wipe/rebuild your main PC's EFI partition.

**Q: Why does `[2]` → `[2]` block MBR mode on a 4 TB drive?**  
**A:** Standard MBR partition tables cap at 2 TiB ($2^{32}$ sectors $\times$ 512 bytes). Switch checklist option `[7]` to **UEFI (GPT Layout)**.

**Q: Where did my WinPE logs go after rebooting?**  
**A:** Launching from the volatile `X:\` RAMDisk stores logs in `%TEMP%`, which disappears on reboot. Keep `vhdbootmgr.exe` on a writable USB drive partition instead.