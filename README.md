# HakiOS - Xiaomi Redmi A5 (`serenity`)

> **First community HakiOS (Darwin 22.5 / iOS 16.5) port on a Unisoc SoC with full ARM Mali-G57 GPU hardware acceleration, native SC2355 Wi-Fi, and native AGDSP audio.**

This repository contains the complete device-specific source tree - bare-metal chainloader (`sprdloader`), custom XNU kernel drivers, Mesa/Panfrost Darwin patches, kernel config, and image/chainboot tooling - to run **HakiOS (Darwin 22.5.0 / `xnu-8796.121.2`, iOS 16.5)** on the **Xiaomi Redmi A5 (`25028RN03A`, codename `serenity`)** powered by the **Unisoc T7250 (`UMS9230E`, T615 rebrand)** and **ARM Mali-G57 MC1**.

---

## Table of Contents

1. [Hardware Support Matrix](#hardware-support-matrix)
2. [Known Quirks & Limitations](#known-quirks--limitations)
3. [Architecture Overview](#architecture-overview)
4. [Prerequisites](#prerequisites)
5. [Step-by-Step Build Guide](#step-by-step-build-guide)
6. [Booting HakiOS (Non-Destructive One-Shot)](#booting-hakios-non-destructive-one-shot)
7. [Returning to Android & Restoring Stock](#returning-to-android--restoring-stock)
8. [Porting to Other Unisoc (`ums9230`) Devices](#porting-to-other-unisoc-ums9230-devices)
9. [Repository Layout](#repository-layout)
10. [Legal & Compliance](#legal--compliance)
11. [Credits](#credits)

---

## Hardware Support Matrix

| Subsystem | Status | Implementation / Technical Details |
| --- | --- | --- |
| **CPU / SMP** | **Working** | 7 cores (CPU 0–6) run XNU (`Darwin 22.5.0`); CPU 7 is reserved as a dedicated bare-metal EL1 watcher, audio PCM, touch, and eMMC I/O server |
| **GPU / Acceleration** | **Working** | ARM Mali-G57 MC1 @ 768 MHz (`0x23100000`) via custom `hakios.mali` XNU driver + Panfrost `libOSMesa.8.dylib` (`patches/z-panfrost-darwin.patch`); smooth native SpringBoard translucent blur |
| **Display & Backlight** | **Working** | 720x1640 32bpp framebuffer (`MiniIOMobileFramebuffer`), MIPI-DSI brightness control, display sleep/wake |
| **Touchscreen** | **Working** | Novatek NT36528A SPI capacitive multi-touch (`sprdloader/novatek.h`) + 5-finger hold gesture to exit back to Android |
| **Buttons** | **Working** | Power lock/wake + Volume keys via SC2730 PMIC EIC |
| **Wi-Fi** | **Working** | Native Unisoc SC2355 2.4 GHz & 5 GHz (`drivers/wifi/hakios.sc2355.c`, `hakios.sc2355_wpa.c`), WPA2/WPA3, persistent credentials, soft off/on toggle, white status bar signal indicator |
| **Audio** | **Working** | Native Unisoc AGDSP (non-destructive SIPC wake) + VBC v4 (`dsp_startup` / `hw_params` / `trigger`) + SC2730 codec + FourSemi FS1588 Smart PA (`sprdloader/sprdaudio.h`, `drivers/audio/hakios.sprd_audio.c`) |
| **Haptics / Buzzer** | **Working** | SC2730 PMIC vibra / buzzer |
| **Battery & Charging** | **Working** | SC2730 FGU/ADC battery percentage, voltage, charging state, and RTC |
| **USB Networking** | **Working** | Optional Unisoc MUSB gadget networking (`drivers/net/hakios.musb_net.c`) |
| **Bluetooth** | Not implemented | - |
| **Cellular / Modem** | Not implemented | - |

---

## Known Quirks & Limitations

- **5-finger exit while USB is plugged in**: Triggering the 5-finger return-to-Android gesture while USB power is connected may occasionally land in offline charging mode. Simply press Power to boot normally into Android.
- **Volatile `/private/var` (ramfs)**: Booting is completely non-destructive and leaves Android intact in slot A; some runtime userland state resets on reboot.
- **YouTube in Safari**: Video playback and audio work smoothly (including ads), currently capped at 360p in Safari.
- **App Store**: App Store opens to the prompt and crashes on launch (standard HakiOS userland limitation).

---

## Architecture Overview

### 1. Non-Destructive One-Shot Chainloader (`sprdloader/`)
- Installed into the inactive **`boot_b`** partition (leaving stock Android in `boot_a` untouched).
- Triggered on-demand by writing a magic marker (`HAKIOS_BOOT_ONCE`) to `/dev/pmsg0` (`pmsg-ramoops-0` at `0xfffb8000`) and rebooting. On normal reboots without the marker, the device boots straight back into Android.
- Drops from **EL2 to EL1**, wakes secondary CPUs via PSCI with an EL2->EL1 trampoline, and brings up Unisoc hardware:
  - **SC2730 PMIC**: FGU/ADC battery, RTC, vibra/haptics, EIC buttons.
  - **Novatek NT36528A**: SPI capacitive touch polling.
  - **ARM Mali-G57 MC1**: Power domain & 768 MHz clock enable (`sprdloader/sprdmali.h`).
  - **Unisoc WCN (SC2355)**: Shared memory / SIPC setup (`sprdloader/sprdwcn.h`).
  - **Unisoc AGDSP Audio**: Non-destructive wake of the U-Boot-booted AGDSP via `PMU_APB 0x850` + mailbox `0x64`, followed by SIPC VBC v4 playback init (`cmd=4/9/6/7`), SC2730 codec, and FourSemi FS1588 Smart PA over I2C6 (`sprdloader/sprdaudio.h`).
- **7 + 1 Core Split**: CPUs 0–6 jump into XNU (`Darwin 22.5.0`), while **CPU 7** stays in `sprdloader` as a dedicated EL1 service core handling eMMC block I/O (`sdhci.h`), touch events, and audio PCM streaming.

### 2. Custom XNU Drivers (`drivers/`)
- **`drivers/gpu/`** (`hakios.mali.c`, `hakios.mali.cpp`, `hakios_mali_ums9230.h`): ARM Mali-G57 MC1 (`0x23100000`) Job Manager, MMU/AS management, and Darwin userland bridge for Panfrost.
- **`drivers/wifi/`** (`hakios.sc2355.c`, `hakios.sc2355_wpa.c`): Native Unisoc SC2355 SIPC/SBLOCK Wi-Fi driver implementing `Apple80211` station ops, 2.4/5 GHz scanning, WPA2/WPA3 handshake, and soft power toggle without tearing down STA VIF / SBLOCK rings.
- **`drivers/audio/`** (`hakios.sprd_audio.c`): CoreAudio PCM bridge to the CPU 7 / AP_VBC FIFO audio pipeline.
- **`drivers/net/`** (`hakios.musb_net.c`): Optional Unisoc MUSB USB gadget networking driver.

### 3. Kernel & GPU Patches (`patches/`)
- **`patches/hakios-xnu-kernel-serenity.diff`**: Platform integration diff against `oosexgang/hakios-xnu-kernel`.
- **`patches/z-panfrost-darwin.patch`**: Mesa Panfrost patch to build `libOSMesa.8.dylib` for Darwin/iOS on Mali-G57.

---

## Prerequisites

- **Device**: Xiaomi Redmi A5 (`serenity`, `25028RN03A`) with an **unlocked bootloader** and root/ADB access (for `/dev/pmsg0` one-shot trigger and flashing `boot_b`).
- **Build Host**: Linux or WSL2 (Ubuntu 22.04/24.04 recommended) with:
  - `clang`, `lld`, `llvm-objcopy` (`aarch64-linux-gnu` target)
  - `python3`, `git`, `bash`
  - **Theos** (`$HOME/theos`) and the `oosexgang/hakios-xnu-kernel` build environment
- **User-Supplied Files** *(not included in this repository)*:
  - Official Apple **iOS 16.5 IPSW** (for extracting Darwin/iOS userland files)
  - Stock `boot_a.img` backup from your own device (recommended before flashing `boot_b`)

---

## Step-by-Step Build Guide

### Step 1: Clone the Base Kernel & This Repository
```bash
mkdir -p ~/hakios-work && cd ~/hakios-work
git clone https://github.com/oosexgang/hakios-xnu-kernel.git
git clone https://github.com/tkpch04/hakios-serenity.git serenity
```

### Step 2: Apply the Serenity Patch & Copy Custom Drivers
```bash
cd ~/hakios-work/hakios-xnu-kernel
git apply ~/hakios-work/serenity/patches/hakios-xnu-kernel-serenity.diff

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

### Step 5: Build Panfrost `libOSMesa.8.dylib` (Optional / GPU Acceleration)
Apply `patches/z-panfrost-darwin.patch` to your Mesa/Panfrost tree (following the upstream HakiOS Mesa build docs) to produce the Mali-G57 `libOSMesa.8.dylib` injected into the iOS rootfs.

### Step 6: Pack the Kernel Payload & `boot_b` Image
1. Prepare the APFS/HFS images from your own iOS 16.5 IPSW using `tools/mk-serenity-images.sh`.
2. Pack `sprdloader.bin` + `hakios-kernel-mali` using `tools/pack-payload.py` and `tools/chainboot_serenity.py` to generate your `boot_b` image.
3. Flash **only** the inactive `boot_b` slot (never overwrite `boot_a`!):
   ```bash
   fastboot flash boot_b build/boot_b_hakios.img
   ```

---

## Booting HakiOS (Non-Destructive One-Shot)

From Android (with root/ADB) or using `boot_ios.ps1` / `tools/boot-hakios.ps1`:
```bash
adb shell "su -c 'echo HAKIOS_BOOT_ONCE > /dev/pmsg0 && reboot'"
```
The device will chainboot through `sprdloader` into XNU and land on the **iOS 16.5 Home Screen** with Mali-G57 GPU acceleration, Wi-Fi, touch, and audio active.

---

## Returning to Android & Restoring Stock

- **Return to Android**: Hold **5 fingers** on the touchscreen (or force-reboot with Power). Because the trigger is one-shot, the next normal boot automatically returns to stock Android.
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
- `sprdloader/start.S`, `sprdloader/sprdloader.c`, `sprdloader/sdhci.h` (EL2->EL1, SMP trampoline, CPU 7 server)
- `sprdloader/sprdmali.h` & `drivers/gpu/hakios.mali.*` (Mali-G57 MC1 @ `0x23100000`)
- `sprdloader/sprdwcn.h` & `drivers/wifi/hakios.sc2355*` (SC2355 Wi-Fi)
- `sprdloader/sprdaudio.h` & `drivers/audio/hakios.sprd_audio.c` (AGDSP SIPC + VBC v4 + SC2730 codec)
- `sprdloader/sprdperiph.h` (SC2730 PMIC FGU/ADC/RTC/Vibra/EIC)

### What You Need to Adapt per Board
1. **Display (`sprdloader/serenity.h`)**: Update framebuffer base address, resolution, stride, and MIPI-DSI backlight command for your panel.
2. **Touchscreen (`sprdloader/novatek.h`)**: Replace or adapt if your device uses a different touch IC (e.g., Goodix, FocalTech, OmniVision, Chipone).
3. **Smart PA (`sprdloader/sprdaudio.h`)**: Update the I2C bus/address/GPIO wake sequence if your board uses a different speaker amplifier than the FourSemi FS1588.
4. **Ramoops / Partition LBAs**: Verify your device's `ramoops` address from `/proc/iomem` and eMMC partition offsets from `sgdisk`/`parted`.

---

## Repository Layout

```text
.
├── configs/serenity.config            # XNU kernel configuration for serenity
├── device.conf                        # HakiOS device manifest
├── docs/AUDIO_STATUS.md               # AGDSP + VBC v4 + SC2730 + FS1588 audio architecture
├── drivers/
│   ├── audio/hakios.sprd_audio.c      # XNU CoreAudio PCM bridge
│   ├── gpu/                           # Mali-G57 MC1 XNU driver (UMS9230)
│   ├── net/hakios.musb_net.c          # Unisoc MUSB USB gadget networking
│   └── wifi/                          # Native Unisoc SC2355 Wi-Fi + WPA2/WPA3
├── patches/
│   ├── hakios-xnu-kernel-serenity.diff
│   └── z-panfrost-darwin.patch
├── sprdloader/                        # Bare-metal EL2->EL1 chainloader & CPU7 server
└── tools/                             # Image packing, chainboot, and helper scripts
```

---

## Legal & Compliance

- **No proprietary files are distributed in this repository.**
- This repository contains **only** original open-source loader code, drivers, patches, and build scripts (~465 KB of pure source).
- Apple iOS IPSW/DMG/APFS images and vendor firmware binaries (`l_agdsp*`, `wcnmodem*`, `frsm*`, touch firmware, `.ini` files) are strictly excluded and must be obtained/extracted by the user from their own device and official Apple IPSW.
- Requires an unlocked bootloader. Provided strictly for educational and research purposes.

---

## Credits

- **HakiOS / `oosexgang`** for the `hakios-xnu-kernel` project and community ecosystem.
- **Panfrost / Mesa** contributors for open-source ARM Mali GPU support.
- Ported and verified live on silicon by **Timothy Kenneth** (`@tkpch04` / Telegram: `@Maxwimaxson`).
