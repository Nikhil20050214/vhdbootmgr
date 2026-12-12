# vhdbootmgr v1.0 — Windows Native-Boot VHDX & Disk Manager

**vhdbootmgr** is a standalone, single-executable (`vhdbootmgr.exe`), C++17 native Win32 TUI and diagnostic tool for deploying, customizing, and maintaining **Native-Boot Windows VHDX** environments, UEFI/GPT disks, and Windows BCD boot entries without external runtime dependencies.

> [!IMPORTANT]
> - **Administrator Privileges Required:** Disk, VHDX, BCD, DISM, and offline registry operations require an elevated **Command Prompt** or **Windows Terminal** (`Run as administrator`).
> - **Standalone Binary:** Compiled binaries link statically against the GCC C++/unwind runtime (`-static -static-libgcc -static-libstdc++`) on MinGW UCRT64 (`api-ms-win-crt-*-l1-1-0.dll` inbox Windows UCRT API-sets) or statically embed the CRT on MSVC (`/MT`). Static IAT imports use only standard inbox Windows DLLs (`KERNEL32.dll`, `USER32.dll`, `ADVAPI32.dll`, `VirtDisk.dll`, `VERSION.dll`); `ole32.dll`/`shell32.dll`/`propsys.dll` are loaded dynamically when available outside stripped WinPE/WinRE.

---

## Key Capabilities & Safety Architecture

- **6 Integrated Modules:** VHDX Lifecycle (including `[E]` Expand), Windows ISO/WIM Deployment (`DISM`), Offline Windows Customizer (Registry + `unattend.xml`), BCD Boot Entry Manager, Disk & Partition Manager (`diskpart`), and System Diagnostics (`--check` / `--diag`).
- **WinPE & WinRE Hardening (v1.0):** Protects live WinPE boot media (`[WINPE MEDIA]`), blocks unsafe mutations on Dynamic LDM disks (`[DYNAMIC LDM]`) and hibernated volumes (copy-before-load registry reads), detects `SAN Policy = OfflineAll` disks (`[OFFLINE]`), redirects temp/logs/backups/driver-staging off the volatile `X:` RAMDisk, and supports localized/CJK/low-resolution WinPE consoles.
- **Typed Destructive Confirmation Gates:** Full disk wipes, partition plan format/delete batches, and complete ESP wipes enforce explicit case-sensitive typed phrases (`WIPE DISK <N>`, `APPLY PLAN`, `REBUILD`), while VHDX/BCD/RAMDisk deletions and session rollbacks use explicit confirmation modals.
- **Read-Only Default (`--check` / `--diag`):** Headless CLI flags (`--version`, `--help`, `--check`, `--diag`) perform zero filesystem writes (no temp probe or log creation) and can be run safely from scripts or diagnostics.
- **Pre-Dispatch Input & Path Validation:** [`validator.hpp`](src/core/validator.hpp) (`PreFlightValidator`) runs 6-point boot readiness checks, while [`utils.hpp`](src/core/utils.hpp), [`bcd_mgr.hpp`](src/bcd/bcd_mgr.hpp), and [`disk_mgr.hpp`](src/disk/disk_mgr.hpp) validate drive letters (`isAsciiDriveLetter`), bounded integers (`parseBoundedUint64`), CLI-safe text (`sanitizeCliArgText`), BCD identifiers (`isValidIdentifier`), and 5-layer partition safety (`validatePartitionMutationSafety`).
- **UEFI/GPT-Aware ESP Servicing:** Safely mounts and manages the EFI System Partition (`diskpart` / `bcdboot`) without exposing raw drive letters permanently.

---

## Project Layout

```text
.
├── .gitignore                         # Ignores build*/, *.exe, *.o, *.res, *.log*, *.tmp, *.bak
├── CMakeLists.txt                     # Industry-standard CMake build (MinGW-w64 & MSVC)
├── Makefile                           # GNU Make / mingw32-make build for g++ / MinGW-w64
├── README.md                          # Overview, compile guide & documentation index
├── doc/
│   ├── HOW_TO_USE.md                  # Step-by-step operator manual & playbooks
│   ├── FEATURES.md                    # Module capabilities & hotkeys reference
│   └── IMPLEMENTATION.md              # Architecture, Win32 APIs & CLI contracts
├── resources/
│   ├── app.rc                         # Windows resource script (manifest + version info)
│   └── app.manifest                   # UAC requireAdministrator, UTF-8 ACP, longPathAware, SegmentHeap, PerMonitorV2
├── tests/
│   └── unit_tests.cpp                 # Non-elevated CTest unit tests (vhdbootmgr_tests)
└── src/
    ├── main.cpp                       # CLI flags (--check, --diag, --version, --help) & TUI loop
    ├── core/                          # Logger, Win32 process runner, sysinfo, utils, validator
    ├── disk/                          # Disk & partition enumeration / GPT+ESP layout
    ├── vhdx/                          # Native VirtDisk.dll VHDX lifecycle
    ├── bcd/                           # bcdedit & bcdboot wrapper + parser
    ├── os/                            # DISM WIM/ESD deploy, offline registry hive & unattend.xml
    └── ui/                            # Double-buffered Win32 console engine, menus & 6 screens
```

---

## How to Compile (Windows Command Prompt)

Large C++ projects avoid custom `.bat` scripts and instead use **CMake** (`CMakeLists.txt`) or **GNU Make** (`Makefile`) so that header dependencies are tracked automatically and only modified files are recompiled in parallel. All three standard methods below produce a standalone `vhdbootmgr.exe` with zero external compiler DLLs required.

### Prerequisites (Choose One C++17 Toolchain)
- **MinGW-w64 (`g++`):** [MSYS2](https://www.msys2.org/) (`pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-make`), [w64devkit](https://github.com/skeeto/w64devkit), or standalone MinGW-w64 (`g++`, `windres`, and `mingw32-make`).
- **CMake (optional, for Method 1):** CMake 3.20+ alongside MinGW-w64 or Visual Studio.
- **Microsoft Visual Studio (MSVC, optional):** Visual Studio 2019/2022/2026 Build Tools with **"Desktop development with C++"** (`cl.exe` + `rc.exe`).

> [!TIP]
> If `g++` / `make` / `mingw32-make` / `cmake` are installed (for example via MSYS2 UCRT64) but not yet on your `PATH`, add the toolchain folders before compiling:
> ```cmd
> set PATH=C:\msys64\ucrt64\bin;C:\msys64\usr\bin;%PATH%
> ```

---

### Method 1: CMake (`CMakeLists.txt`) — Recommended Build System

CMake generates native incremental build files, tracks `.hpp` header changes automatically, and supports MinGW-w64 (both `mingw32-make` and MSYS2 `make` / `Ninja`) as well as Visual Studio (MSVC). Run from the repository root:

**Option A — MinGW-w64 (`MinGW Makefiles` or MSYS2 `Unix Makefiles` / `Ninja`):**

```cmd
:: Using standalone MinGW-w64 / w64devkit (mingw32-make)
cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 4

:: Or using MSYS2 UCRT64 (make in usr\bin)
cmake -S . -B build -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 4
```

**Option B — Visual Studio (MSVC):**

```cmd
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

- Output path (MinGW): `build\vhdbootmgr.exe`
- Output path (Visual Studio): `build\Release\vhdbootmgr.exe`
- Optional CMake validation flags (MinGW): `-DVHDBOOTMGR_STRICT_ANALYZER=ON` (GCC `-fanalyzer` + strict warnings), `-DVHDBOOTMGR_UBSAN_TRAP=ON` (trap-mode UBSan)
- Run non-elevated unit tests (`VHDBOOTMGR_BUILD_TESTS=ON`, enabled by default):
  ```cmd
  ctest --test-dir build --output-on-failure -V
  ```

---

### Method 2: GNU Make (`Makefile`) — Standard `g++` Build Without CMake

If you have `g++` and `mingw32-make` (or MSYS2 `make`) without CMake, open Command Prompt in the repository root and run:

```cmd
make -j4                  &:: Or: mingw32-make -j4
```

Extra `Makefile` targets:

```cmd
make clean                &:: Remove the build\ directory (or mingw32-make clean)
make strict -j4           &:: Enable extra warnings & GCC -fanalyzer (run clean first if already built)
make test                 &:: Build and run non-elevated unit tests
```

- Output path: `build\vhdbootmgr.exe` (test binary: `build\vhdbootmgr_tests.exe`)

---

### Method 3: Direct `g++` (Zero Build Tools — Compiler Only)

If you only have `g++.exe` and `windres.exe` (included in every MinGW-w64 distribution) and want to compile directly in Command Prompt (`cmd.exe`) from the repository root, run this single command:

```cmd
if not exist build mkdir build && windres -I resources resources\app.rc -O coff -o build\app.res && g++ -std=c++17 -O2 -DNDEBUG -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -Isrc -Wall -Wextra -Werror -Wpedantic -static -static-libgcc -static-libstdc++ -municode src\main.cpp src\core\logger.cpp src\core\proc.cpp src\core\sysinfo.cpp src\core\utils.cpp src\core\validator.cpp src\disk\disk_mgr.cpp src\vhdx\vhdx_mgr.cpp src\bcd\bcd_mgr.cpp src\os\dism_mgr.cpp src\os\reg_off.cpp src\os\unattend.cpp src\ui\console.cpp src\ui\menus.cpp src\ui\screens\screen_vhdx.cpp src\ui\screens\screen_iso.cpp src\ui\screens\screen_customizer.cpp src\ui\screens\screen_bcd.cpp src\ui\screens\screen_disk.cpp src\ui\screens\screen_diag.cpp build\app.res -o build\vhdbootmgr.exe -lkernel32 -luser32 -ladvapi32 -lvirtdisk -luuid -lversion
```

---

## Quick Run & CLI Modes

Run from an **elevated Command Prompt** (`Run as administrator`):

```cmd
build\vhdbootmgr.exe            &:: Launch interactive 6-module TUI
build\vhdbootmgr.exe --check    &:: Run headless system/UEFI/tool preflight check
build\vhdbootmgr.exe --diag     &:: Print full diagnostic report & exit
build\vhdbootmgr.exe --version  &:: Print version string
build\vhdbootmgr.exe --help     &:: Print CLI usage summary
```

---

## Documentation Index

Additional guides live in `doc/`:

| Topic | Document |
| :--- | :--- |
| **Overview & Compiling** | [`README.md`](README.md) |
| **Step-by-Step Operator Manual** | [`doc/HOW_TO_USE.md`](doc/HOW_TO_USE.md) |
| **Features & Hotkeys Reference** | [`doc/FEATURES.md`](doc/FEATURES.md) |
| **Architecture, APIs & CLI Contracts** | [`doc/IMPLEMENTATION.md`](doc/IMPLEMENTATION.md) |
