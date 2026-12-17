# Audio Status - Redmi A5 (`serenity`, Unisoc T7250 / UMS9230E)

**Status: WORKING (live verified on silicon in iOS 16.5)**

## Architecture

Audio playback uses the native Unisoc AUDCP/AGDSP audio pipeline with zero proprietary binaries in this repository:

1. **Non-Destructive AGDSP Wake (`sprdloader/sprdaudio.h`)**:
   - U-Boot already boots the AGDSP firmware before `sprdloader` runs.
   - Instead of destructively resetting/reloading AUDCP, `sprd_agdsp_boot()` wakes the running AGDSP via `PMU_APB 0x850` and mailbox `0x64` (~0 ms wake time).
2. **SIPC + VBC v4 Control Path**:
   - Communicates with AGDSP over SIPC (`mailbox@641c0000`, dst 5, shared memory `0x94380000`).
   - `agdsp_vbc_start_playback()` issues the standard Unisoc VBC v4 sequence:
     - `cmd=4` (`dsp_startup`)
     - `cmd=9, id=3` (VBC DAC0 digital gain)
     - `cmd=6` (`dsp_hw_params`: 48 kHz, stereo, S16_LE)
     - `cmd=7` (`dsp_trigger`: START)
3. **Codec & Smart PA**:
   - SC2730 PMIC audio clocks + digital codec (48 kHz) + analog DACL -> SPKL.
   - FourSemi FS1588 Smart PA over I2C6 (`0x34`, OWC wake on AON GPIO 58).
4. **XNU Audio Driver (`drivers/audio/hakios.sprd_audio.c`)**:
   - Bridges Darwin/iOS CoreAudio PCM output to the CPU 7 EL1 audio server / AP_VBC FIFO.

## Compliance Note

Vendor firmware binaries (`l_agdsp*`, `frsm*.bin`) are **not** included in this repository. They remain on the device's stock partitions and are initialized by the stock bootloader.
