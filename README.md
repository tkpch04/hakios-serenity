# HakiOS — Xiaomi Redmi A5 (`serenity`)

> **First community HakiOS (Darwin 22.5 / iOS 16.5) port on a Unisoc SoC with full ARM Mali-G57 GPU hardware acceleration, native SC2355 Wi-Fi, and native AGDSP audio.**

This repository contains the bare-metal chainloader (`sprdloader`), custom XNU kernel drivers, Mesa/Panfrost Darwin patches, and build tooling to run **HakiOS (Darwin 22.5.0 / `xnu-8796.121.2`, iOS 16.5)** on the **Xiaomi Redmi A5 (`25028RN03A`, codename `serenity`)** powered by the **Unisoc T7250 (`UMS9230E`, T615 rebrand)** and **ARM Mali-G57 MC1**.

---

## Hardware Support Matrix

| Subsystem | Status | Implementation / Notes |
| --- | --- | --- |
| **CPU / SMP** | Working | 7 cores (CPU 0–6) assigned to XNU (`Darwin 22.5.0`); CPU 7 runs as a dedicated EL1 watcher, audio, touch, and eMMC I/O server |
| **GPU / Acceleration** | Working | ARM Mali-G57 MC1 @ 768 MHz via custom `hakios.mali` driver + Panfrost `libOSMesa.8.dylib` (`patches/z-panfrost-darwin.patch`); smooth native SpringBoard translucent blur |
| **Display & Backlight** | Working | 720x1640 32bpp framebuffer (`MiniIOMobileFramebuffer`), MIPI-DSI brightness control, display lock/wake |
| **Touchscreen** | Working | Novatek NT36528A SPI capacitive multi-touch (`sprdloader/novatek.h`) + 5-finger return-to-Android gesture |
| **Buttons** | Working | Power lock/wake + Volume keys via SC2730 EIC |
| **Wi-Fi** | Working | Native Unisoc SC2355 2.4 GHz & 5 GHz (`drivers/wifi/hakios.sc2355.c`, `hakios.sc2355_wpa.c`), WPA2/WPA3, persistent credentials, soft off/on toggle, status bar signal indicator |
| **Audio** | Working | Native Unisoc AGDSP (non-destructive SIPC wake) + VBC v4 (`dsp_startup` / `hw_params` / `trigger`) + SC2730 codec + FourSemi FS1588 Smart PA (`sprdloader/sprdaudio.h`, `drivers/audio/hakios.sprd_audio.c`) |
| **Haptics / Buzzer** | Working | SC2730 PMIC vibra / buzzer |
| **Battery & Charging** | Working | SC2730 FGU/ADC battery level, voltage, charging state, and RTC |
| **USB Networking** | Working | Optional MUSB gadget networking (`drivers/net/hakios.musb_net.c`) |
| **Bluetooth** | Not implemented | — |
| **Cellular / Modem** | Not implemented | — |

### Known Quirks
- **5-finger return-to-Android with USB plugged in**: Triggering the 5-finger reboot gesture while USB power is connected may occasionally land in offline charging mode; press Power to boot normally into Android.
- **Volatile `/private/var` (ramfs)**: Booting is non-destructive and leaves Android intact in slot A; some userland state resets on reboot.

---

## Architecture Overview

1. **One-Shot Chainloader (`sprdloader/`)**:
   - Lives in `boot_b` and triggers on-demand via `/dev/pmsg0` (`HAKIOS_BOOT_ONCE`), so the phone boots stock Android by default and never permanently overwrites Android.
   - Drops from EL2 to EL1, brings up secondary cores, initializes Unisoc peripherals (SC2730 PMIC/FGU/RTC/Vibra, Novatek NT36528A SPI touch, Mali-G57 power/clocks, WCN SC2355, and non-destructive AGDSP SIPC audio), and jumps to XNU.
   - Reserves **CPU 7** as a bare-metal EL1 helper core servicing eMMC block I/O, touch events, and audio PCM streaming while **CPUs 0–6** run XNU.
2. **Custom XNU Drivers (`drivers/`)**:
   - `drivers/gpu/`: `hakios.mali.c`, `hakios.mali.cpp`, `hakios_mali_ums9230.h` — Mali-G57 MC1 (`0x23100000`) Job Manager + MMU/AS + shared memory bridge for Darwin userland.
   - `drivers/wifi/`: `hakios.sc2355.c`, `hakios.sc2355_wpa.c` — Native Unisoc SC2355 SIPC/SBLOCK Wi-Fi driver with `Apple80211` station ops and WPA handshake.
   - `drivers/audio/`: `hakios.sprd_audio.c` — CoreAudio PCM bridge to the AGDSP/VBC v4 pipeline.
   - `drivers/net/`: `hakios.musb_net.c` — Unisoc MUSB USB networking driver.
3. **Kernel & Mesa Patches (`patches/`)**:
   - `patches/hakios-xnu-kernel-serenity.diff` — Platform integration diff against `oosexgang/hakios-xnu-kernel`.
   - `patches/z-panfrost-darwin.patch` — Panfrost Mesa patch for Darwin/iOS `libOSMesa.8.dylib` on Mali-G57.

---

## Reusability for Other Unisoc (`ums9230`) Devices

The Unisoc **T7250 (`UMS9230E`)** belongs to the **`ums9230` SoC family**, which shares the same core peripheral layout, Mali-G57 GPU, SC2355 WCN, SC2730 PMIC, and AUDCP/AGDSP architecture as:
- **Unisoc T606**
- **Unisoc T612**
- **Unisoc T615**
- **Unisoc T616**
- **Unisoc T7250**

Porters targeting other `ums9230`-family devices can reuse `sprdloader`, the Mali-G57 driver, the SC2355 Wi-Fi driver, and the AGDSP audio pipeline, adapting mainly the board-specific display framebuffer address/resolution, touch controller driver, and Smart PA I2C/GPIO configuration.

---

## Repository Layout

```text
.
├── configs/serenity.config            # Kernel configuration for serenity
├── device.conf                        # HakiOS device manifest
├── docs/AUDIO_STATUS.md               # AGDSP + VBC v4 + SC2730 + FS1588 audio notes
├── drivers/
│   ├── audio/hakios.sprd_audio.c      # XNU audio bridge
│   ├── gpu/                           # Mali-G57 MC1 XNU driver (UMS9230)
│   ├── net/hakios.musb_net.c          # MUSB USB gadget networking
│   └── wifi/                          # Native Unisoc SC2355 Wi-Fi + WPA
├── patches/
│   ├── hakios-xnu-kernel-serenity.diff
│   └── z-panfrost-darwin.patch
├── sprdloader/                        # Bare-metal EL2->EL1 chainloader & CPU7 server
└── tools/                             # Image packing, chainboot, and helper scripts
```

---

## Legal & Compliance

- **No proprietary files are distributed in this repository.**
- This repository contains **only** original open-source loader code, drivers, patches, and build scripts.
- Apple iOS IPSW/DMG images and vendor firmware binaries (`l_agdsp*`, `wcnmodem*`, `frsm*`, touch firmware, `.ini` files) are strictly excluded and must be extracted by the user from their own device/IPSW.
- Requires an unlocked bootloader. Provided for educational and research purposes only.

---

## Credits

- **HakiOS / `oosexgang`** for the `hakios-xnu-kernel` project and community ecosystem.
- **Panfrost / Mesa** contributors for open-source ARM Mali GPU support.
- Ported and verified on silicon by **Timothy Kenneth** (`@tkpch04` / Telegram: `@Maxwimaxson`).
