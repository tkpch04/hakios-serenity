# HakiOS - Xiaomi Redmi A5 (`serenity`)

> **First community HakiOS (Darwin 22.5 / iOS 16.5) port on a Unisoc SoC with full ARM Mali-G57 GPU hardware acceleration, native SC2355 Wi-Fi, native AGDSP audio, standalone dual-boot menu, 64 GB persistent storage, and on-device decrypted `.ipa` sideloading.**

This repository contains the complete device-specific source tree - bare-metal chainloader (`sprdloader`), custom XNU kernel drivers, Mesa/Panfrost Darwin patches, native iOS 16.5 IPA installer, kernel config, and image/chainboot tooling - to run **HakiOS (Darwin 22.5.0 / `xnu-8796.121.2`, iOS 16.5)** on the **Xiaomi Redmi A5 (`25028RN03A`, codename `serenity`)** powered by the **Unisoc T7250 (`UMS9230E`, T615 rebrand)** and **ARM Mali-G57 MC1**.

---

## Table of Contents

1. [Hardware & Feature Support Matrix](#hardware--feature-support-matrix)
2. [Known Quirks & Limitations](#known-quirks--limitations)
3. [Architecture Overview](#architecture-overview)
4. [Prerequisites](#prerequisites)
5. [Step-by-Step Build Guide](#step-by-step-build-guide)
6. [Booting HakiOS (Standalone Dual-Boot & One-Shot)](#booting-hakios-standalone-dual-boot--one-shot)
7. [Persistent Storage (64 GB Android DSU / 120 MiB Fallback)](#persistent-storage-64-gb-android-dsu--120-mib-fallback)
8. [Sideloading Decrypted `.ipa` Apps](#sideloading-decrypted-ipa-apps)
9. [Returning to Android & Restoring Stock](#returning-to-android--restoring-stock)
10. [Porting to Other Unisoc (`ums9230`) Devices](#porting-to-other-unisoc-ums9230-devices)
11. [Repository Layout](#repository-layout)
12. [Legal & Compliance](#legal--compliance)
13. [Credits](#credits)

---

## Hardware & Feature Support Matrix

| Subsystem | Status | Implementation / Technical Details |
| --- | --- | --- |
| **CPU / SMP** | **Working** | 7 cores (CPU 0-6) run XNU (`Darwin 22.5.0`); CPU 7 is reserved as a dedicated bare-metal EL1 watcher, audio PCM, touch, and eMMC I/O server |
| **GPU / Acceleration** | **Working** | ARM Mali-G57 MC1 @ 768 MHz (`0x23100000`) via custom `hakios.mali` XNU driver (full pre/post-submit CPU D-cache coherency for non-coherent Mali DMA) + Panfrost `libOSMesa.8.dylib` (`patches/z-panfrost-darwin.patch`) + 4096-slot `eagl.c` IOSurface texture table |
| **Display & Backlight** | **Working** | 720x1640 32bpp framebuffer (`MiniIOMobileFramebuffer`), MIPI-DSI brightness control, display sleep/wake |
| **Touchscreen** | **Working** | Novatek NT36528A SPI capacitive multi-touch (`sprdloader/novatek.h`) + 5-finger hold gesture to exit cleanly back to Android |
| **Buttons** | **Working** | Power lock/wake + Volume keys via SC2730 PMIC EIC |
| **Dual-Boot Menu** | **Working** | PC-less, no-timeout cyclic boot picker in `sprdloader` using **Volume Up** (next) + **Power** (select) with PMIC watchdog paused: `Android 15`, `HakiOS (iOS 16.5)`, `Reboot` |
| **Wi-Fi** | **Working** | Native Unisoc SC2355 2.4 GHz & 5 GHz (`drivers/wifi/hakios.sc2355.c`, `hakios.sc2355_wpa.c`), WPA2/WPA3, persistent credentials, soft off/on toggle, white status bar signal indicator |
| **Audio** | **Working** | Native Unisoc AGDSP (non-destructive SIPC wake) + VBC v4 (`dsp_startup` / `hw_params` / `trigger`) + SC2730 codec + FourSemi FS1588 Smart PA (`sprdloader/sprdaudio.h`, `drivers/audio/hakios.sprd_audio.c`) |
| **Haptics / Buzzer** | **Working** | SC2730 PMIC vibra / buzzer |
| **Battery & Charging** | **Working** | SC2730 FGU/ADC battery percentage, voltage, charging state, and RTC |
| **Persistent Storage** | **Working** | Non-destructive 64 GB HFSX `/private/var` backed by Android DSU (`HDSU` CRC32-verified extent table at `LBA 11864032`), with automatic fallback to a 120 MiB eMMC HFSX volume |
| **Stock Apps & Widgets** | **Working** | All 32 stock iOS 16.5 system apps (Calculator, Clock, Notes, Calendar, Files, Weather, Maps, Music, etc.) promoted from `staged_system_apps` into `/Applications`, plus Home Screen Widgets |
| **IPA Sideloading** | **Working** | Built-in Home Screen wiggle-mode `+` -> **Install IPA** sheet backed by root daemon `/redwood/bin/installerd` (direct LaunchServices + MobileContainerManager registration, no Mac or Apple ID required) |
| **USB Networking** | **Working** | Optional Unisoc MUSB gadget networking (`drivers/net/hakios.musb_net.c`) |
| **Bluetooth** | Not implemented | - |
| **Cellular / Modem** | Not implemented | - |

---

## Known Quirks & Limitations

- **Settings -> iPhone Storage bar vs. About**: `Settings -> General -> About` accurately reports **64 GB** when DSU storage is active, while the `iPhone Storage` breakdown bar still reads the separate 2.3 GB read-only root APFS container (`/`). Actual writable `/private/var` capacity is 64 GB.
- **YouTube in Safari**: Video playback and audio work smoothly, currently capped at 360p in Safari.
- **App Store**: Apple's stock App Store requires FairPlay enrollment (not supported on-device); use the built-in Home Screen **Install IPA** sideloader for decrypted `.ipa` apps instead.

---

## Architecture Overview

### 1. Non-Destructive Dual-Boot Chainloader (`sprdloader/`)
- Installed into the inactive **`boot_b`** partition (leaving stock Android untouched).
- Presents a standalone, no-timeout boot menu on startup (**Volume Up** cycles options, **Power** selects; **Volume Down** is never required) with the SC2730 PMIC watchdog paused while waiting.
- Also supports automated one-shot boot by writing `HAKIOS_BOOT_ONCE` to `/dev/pmsg0` (`pmsg-ramoops-0` at `0xfffb8000`) and rebooting.
- On 5-finger exit from XNU, writes `HWRST_STATUS_NORMAL` (`0x40`) to `SC2730_RST_STATUS` before chaining Android so the device reboots cleanly into Android instead of offline charging mode.
- Drops from **EL2 to EL1**, wakes secondary CPUs via PSCI with an EL2->EL1 trampoline, and brings up Unisoc hardware:
  - **SC2730 PMIC**: FGU/ADC battery, RTC, vibra/haptics, EIC buttons, WDT control.
  - **Novatek NT36528A**: SPI capacitive touch polling.
  - **ARM Mali-G57 MC1**: Power domain & 768 MHz clock enable (`sprdloader/sprdmali.h`).
  - **Unisoc WCN (SC2355)**: Shared memory / SIPC setup (`sprdloader/sprdwcn.h`).
  - **Unisoc AGDSP Audio**: Non-destructive wake of the U-Boot-booted AGDSP via `PMU_APB 0x850` + mailbox `0x64`, followed by SIPC VBC v4 playback init (`cmd=4/9/6/7`), SC2730 codec, and FourSemi FS1588 Smart PA over I2C6 (`sprdloader/sprdaudio.h`).
- **7 + 1 Core Split**: CPUs 0-6 jump into XNU (`Darwin 22.5.0`), while **CPU 7** stays in `sprdloader` as a dedicated EL1 service core handling eMMC block I/O (`sdhci.h`, including bounds-checked `HDSU` extent translation), touch events, and audio PCM streaming.

### 2. Custom XNU Drivers (`drivers/`)
- **`drivers/gpu/`** (`hakios.mali.c`, `hakios.mali.cpp`, `hakios_mali_ums9230.h`): ARM Mali-G57 MC1 (`0x23100000`) Job Manager, 4-level AArch64 MMU/AS management, unconditional pre-submit and post-submit CPU D-cache PoC maintenance for `MiniIOSurface` buffers, and Darwin userland bridge for Panfrost.
- **`drivers/wifi/`** (`hakios.sc2355.c`, `hakios.sc2355_wpa.c`): Native Unisoc SC2355 SIPC/SBLOCK Wi-Fi driver implementing `Apple80211` station ops, 2.4/5 GHz scanning, WPA2/WPA3 handshake, and soft power toggle without tearing down STA VIF / SBLOCK rings.
- **`drivers/audio/`** (`hakios.sprd_audio.c`): CoreAudio PCM bridge to the CPU 7 / AP_VBC FIFO audio pipeline.
- **`drivers/net/`** (`hakios.musb_net.c`): Optional Unisoc MUSB USB gadget networking driver.

### 3. Native iOS 16.5 IPA Installer (`userland/installer/`)
- **`installerd.m`** (`/redwood/bin/installerd`, LaunchDaemon `com.hakios.installerd.plist`): Root daemon listening on `/var/run/com.hakios.installerd.sock` with built-in multi-threaded `zlib` ZIP/ZIP64 extraction, automatic Mach-O executable permissions, bundle container creation in `/var/containers/Bundle/Application/<UUID>`, and direct iOS 16.5 `LSApplicationWorkspace` + `MobileContainerManager` registration (bypassing `installd`).
- **`sb_installer.m`** (`/redwood/lib/libhakios.installer.dylib`): Runtime Objective-C hook on `SBHEditingWidgetButton` adding **Add Widget** / **Install IPA** to the Home Screen wiggle-mode `+` button, with an App-Store-style IPA scanner and live progress UI.
- **`tools/adhoc_sign.py`**: Pure-Python ARM64 Mach-O ad-hoc codesigner embedding `LC_CODE_SIGNATURE` (`CSMAGIC_CODEDIRECTORY` + `CSMAGIC_EMBEDDED_ENTITLEMENTS`) on Linux/WSL without external `ldid`.

### 4. Kernel, GPU & Userland Patches (`patches/`)
- **`patches/hakios-xnu-kernel-serenity.diff`**: Platform integration diff against `oosexgang/hakios-xnu-kernel`.
- **`patches/z-panfrost-darwin.patch`**: Mesa Panfrost patch to build `libOSMesa.8.dylib` for Darwin/iOS on Mali-G57.
- **`patches/userland-eagl-installer.patch`**: Expands `eagl.c` IOSurface texture table (`256 -> 4096` slots, fixing black-box text/keyboard rendering with 32+ apps and widgets) and auto-loads `/redwood/lib/libhakios.installer.dylib` from `inject_sb.c`.

---

## Prerequisites

- **Device**: Xiaomi Redmi A5 (`serenity`, `25028RN03A`) with an **unlocked bootloader** and root/ADB access (for flashing `boot_b` and images).
- **Build Host**: Linux or WSL2 (Ubuntu 22.04/24.04 recommended) with:
  - `clang`, `lld`, `llvm-objcopy` (`aarch64-linux-gnu` target)
  - `python3`, `git`, `bash`
  - **Theos** (`$HOME/theos`) and the `oosexgang/hakios-xnu-kernel` build environment
- **User-Supplied Files** *(not included in this repository)*:
  - Official Apple **iOS 16.5 IPSW** (for extracting Darwin/iOS userland files)
  - Stock `boot_b.img` backup from your own device (recommended before flashing `boot_b`)

---

## Step-by-Step Build Guide

### Step 1: Clone the Base Kernel & This Repository
```bash
mkdir -p ~/hakios-work && cd ~/hakios-work
git clone https://github.com/oosexgang/hakios-xnu-kernel.git
git clone https://github.com/tkpch04/hakios-serenity.git serenity
```

### Step 2: Apply Patches & Copy Custom Drivers
```bash
cd ~/hakios-work/hakios-xnu-kernel
git apply ~/hakios-work/serenity/patches/hakios-xnu-kernel-serenity.diff
git apply ~/hakios-work/serenity/patches/userland-eagl-installer.patch

# Copy custom Unisoc drivers into the hakios-xnu-kernel tree
cp -v ~/hakios-work/serenity/drivers/gpu/*   drivers/gpu/
cp -v ~/hakios-work/serenity/drivers/wifi/*  drivers/wifi/
cp -v ~/hakios-work/serenity/drivers/audio/* drivers/audio/
cp -v ~/hakios-work/serenity/drivers/net/*   drivers/net/
```

### Step 3: Build the Custom XNU Kernel (`Darwin 22.5.0`)
Update the `COMMON` / `SERENITY` paths at the top of `tools/build-mali-kernel.sh` if your workspace is not `~/hakios-work`, then run:
```bash
mkdir -p ~/hakios-work/serenity/build
bash ~/hakios-work/serenity/tools/build-mali-kernel.sh
```
This configures `xnu-8796.121.2` with `configs/serenity.config`, syncs drivers, builds `mach.development.bcm2837`, and copies the result to `build/hakios-kernel-mali`.

### Step 4: Build `sprdloader` (Bare-Metal Chainloader)
```bash
HAKIOS_COMMON=~/hakios-work/hakios-xnu-kernel \
  bash ~/hakios-work/serenity/sprdloader/build.sh
```
This produces `sprdloader/sprdloader.bin`.

### Step 5: Build Panfrost `libOSMesa.8.dylib`
Apply `patches/z-panfrost-darwin.patch` to your Mesa/Panfrost tree (following the upstream HakiOS Mesa build docs) to produce the Mali-G57 `libOSMesa.8.dylib`.

### Step 6: Build APFS Images, Pack Payload & Flash `boot_b`
1. Build `root_serenity.apfs` (includes `eagl.c` fix, `libOSMesa.8.dylib`, `installerd`, and `libhakios.installer.dylib`) and `system_serenity.apfs` (promotes all 32 staged stock apps into `/Applications`):
   ```bash
   MALI_GL=1 bash ~/hakios-work/serenity/tools/mk-serenity-images.sh
   ```
2. Pack `sprdloader.bin` + `hakios-kernel-mali` using `tools/pack-payload.py` and `tools/chainboot_serenity.py` to produce `build/boot_b_mali.img`.
3. Flash `boot_b_mali.img` to `boot_b` and write `root_serenity.apfs` (`LBA 11810816`) + `system_serenity.apfs` (Extent 0 `LBA 14903296`, Extent 1 `LBA 9963816`).

---

## Booting HakiOS (Standalone Dual-Boot & One-Shot)

- **Standalone (no PC needed)**: Power on or reboot the phone. `sprdloader` displays the dual-boot menu with no timeout:
  - Press **Volume Up** to cycle: `Android 15` -> `HakiOS (iOS 16.5)` -> `Reboot`
  - Press **Power** to boot the highlighted option.
- **Automated one-shot from Android (ADB/root)**:
  ```bash
  adb shell "su -c 'printf HAKIOS_BOOT_ONCE > /dev/pmsg0 && sync && reboot'"
  ```

---

## Persistent Storage (64 GB Android DSU / 120 MiB Fallback)

`sprdloader` exposes a persistent Case-Sensitive Journaled HFSX `/private/var` volume (`/dev/ufs_darwin_data`, boot-args `ufs_write=1 var_hfs=ufs_darwin_data`):

1. **64 GB Android DSU mode (optional, zero GPT changes)**:
   - Allocate a DSU `system_gsi` container in Android (`gsi_tool install --gsi-size 63999836160 --userdata-size 67108864`), then immediately disable it for Android (`gsi_tool disable`) so Android boots normally.
   - `gsid` stores `system_gsi` blocks in plaintext beneath `dm-default-key` on `userdata` (`mmcblk0p81`). Format a Case-Sensitive Journaled HFSX volume (ensuring root directory `cnid=2` has permissions `040755`), write its non-zero blocks into the linear extents from `/metadata/gsi/dsu/dsu/lp_metadata`, and write the CRC32-verified `HDSU` extent table (`HDSU_MAGIC = 0x55534448`) to `HDSU_TABLE_LBA` (`11864032`).
   - All writes in `sdhci_write_dsu_extent()` are strictly bounds-checked against the declared DSU extents inside `mmcblk0p81`.
   - Removable at any time from Android via `gsi_tool wipe`.
2. **120 MiB fallback**: If no valid `HDSU` table is present, `sprdloader` automatically falls back to the 120 MiB HFSX region at `DARWIN_DATA_LBA` (`13268992`).

---

## Sideloading Decrypted `.ipa` Apps

1. Download any decrypted `.ipa` file directly in **Safari** on HakiOS (or place it in **Files -> On My iPhone** / `/var/mobile/Downloads`).
2. Long-press an empty area on the iOS Home Screen to enter wiggle mode.
3. Tap the top-left **`+`** button and choose **Install IPA** (choose **Add Widget** for the normal iOS widget gallery).
4. Tap **INSTALL** next to your `.ipa`. `installerd` unpacks the archive, sets up its container in `/var/containers/Bundle/Application/`, registers it with LaunchServices, and places the app icon straight onto your Home Screen (persisted on the 64 GB `/private/var` volume across reboots).

---

## Returning to Android & Restoring Stock

- **Return to Android**: Hold **5 fingers** on the touchscreen (writes `HWRST_STATUS_NORMAL` and chains straight into Android) or reboot and select `Android 15` in the dual-boot menu.
- **Restore stock `boot_b`**: Use `tools/restore-stock.ps1` or `fastboot flash boot_b <your-stock-boot_b.img>`.

---

## Porting to Other Unisoc (`ums9230`) Devices

The **Unisoc T7250 (`UMS9230E`)** belongs to the **`ums9230` SoC family**, sharing the same core memory map, Mali-G57 GPU, SC2355 WCN, SC2730 PMIC, and AUDCP/AGDSP audio subsystem as:
- **Unisoc T606**
- **Unisoc T612**
- **Unisoc T615**
- **Unisoc T616**
- **Unisoc T7250**

### What You Can Reuse Directly
- `sprdloader/start.S`, `sprdloader/sprdloader.c`, `sprdloader/sdhci.h` (EL2->EL1, SMP trampoline, dual-boot menu, CPU 7 server, `HDSU` extent mapper)
- `sprdloader/sprdmali.h` & `drivers/gpu/hakios.mali.*` (Mali-G57 MC1 @ `0x23100000`)
- `sprdloader/sprdwcn.h` & `drivers/wifi/hakios.sc2355*` (SC2355 Wi-Fi)
- `sprdloader/sprdaudio.h` & `drivers/audio/hakios.sprd_audio.c` (AGDSP SIPC + VBC v4 + SC2730 codec)
- `sprdloader/sprdperiph.h` (SC2730 PMIC FGU/ADC/RTC/Vibra/EIC/WDT)
- `userland/installer/` & `tools/adhoc_sign.py` (SoC-independent iOS 16.5 IPA sideloader)

### What You Need to Adapt per Board
1. **Display (`sprdloader/serenity.h`)**: Update framebuffer base address, resolution, stride, and MIPI-DSI backlight command for your panel.
2. **Touchscreen (`sprdloader/novatek.h`)**: Replace or adapt if your device uses a different touch IC (e.g., Goodix, FocalTech, OmniVision, Chipone).
3. **Smart PA (`sprdloader/sprdaudio.h`)**: Update the I2C bus/address/GPIO wake sequence if your board uses a different speaker amplifier than the FourSemi FS1588.
4. **Ramoops / Partition LBAs**: Verify your device's `ramoops` address from `/proc/iomem` and eMMC partition offsets from `sgdisk`/`parted`.

---

## Repository Layout

```text
.
├── configs/serenity.config             # XNU kernel configuration for serenity
├── device.conf                         # HakiOS device manifest
├── docs/AUDIO_STATUS.md                # AGDSP + VBC v4 + SC2730 + FS1588 audio architecture
├── drivers/
│   ├── audio/hakios.sprd_audio.c       # XNU CoreAudio PCM bridge
│   ├── gpu/                            # Mali-G57 MC1 XNU driver (UMS9230)
│   ├── net/hakios.musb_net.c           # Unisoc MUSB USB gadget networking
│   └── wifi/                           # Native Unisoc SC2355 Wi-Fi + WPA2/WPA3
├── patches/
│   ├── hakios-xnu-kernel-serenity.diff # Base XNU platform diff
│   ├── userland-eagl-installer.patch   # eagl 4096-surface fix + installer dylib loader
│   └── z-panfrost-darwin.patch         # Mesa Panfrost Darwin/iOS patch
├── sprdloader/                         # Bare-metal EL2->EL1 chainloader, dual-boot menu & CPU7 server
├── tools/                              # Image packing, chainboot, ad-hoc codesigner & helper scripts
└── userland/installer/                 # Native iOS 16.5 decrypted .ipa sideloader (installerd + SB hook)
```

---

## Legal & Compliance

- **No proprietary files are distributed in this repository.**
- This repository contains **only** original open-source loader code, drivers, patches, userland tools, and build scripts.
- Apple iOS IPSW/DMG/APFS images and vendor firmware binaries (`l_agdsp*`, `wcnmodem*`, `frsm*`, touch firmware, `.ini` files) are strictly excluded and must be obtained/extracted by the user from their own device and official Apple IPSW.
- Requires an unlocked bootloader. Provided strictly for educational and research purposes.

---

## Credits

- **HakiOS / `oosexgang`** for the `hakios-xnu-kernel` project and community ecosystem.
- **`melvincarroz/ios-hyper`** for the Home Screen wiggle-mode IPA installer and `zipread.h` architecture adapted here for iOS 16.5.
- **Panfrost / Mesa** contributors for open-source ARM Mali GPU support.
- Ported and verified live on silicon by **Timothy Kenneth** (`@tkpch04` / Telegram: `@Maxwimaxson`).
