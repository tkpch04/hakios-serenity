/*
 * Redmi A5 (codename: serenity, SoC: Unisoc T7250 / UMS9230E) hardware definitions.
 *
 * Every physical address below was read directly from the live device's
 * /sys/firmware/fdt, /proc/iomem, /proc/cmdline, and /dev/block/by-name/uboot_log.
 */
#ifndef SERENITY_H
#define SERENITY_H

#include <stdint.h>

/* ---- Boot / Chainboot layout ---- */

/* U-Boot loads boot_b kernel to 0x80080000 (verified in uboot_log) */
#define KERNEL_PA           0x80080000ULL
#define CHAIN_OFFSET        0x40000u       /* 256 KiB reserved for sprdloader */

/* ---- DRAM layout (4 GiB: 0x80000000 .. 0x17fffefff) ---- */
/*
 * Contiguous unreserved System RAM in /proc/iomem:
 *   0x100000000 .. 0x17a67ffff (1958 MiB)
 *
 * XNU window: 1.5 GiB at 0x100000000..0x15fffffff.
 * Scratch/state region above XNU window (still well below 0x17a680000):
 *   0x170000000 : run marker (MARKER_PA)
 *   0x170100000 : panic log / pram (PANIC_LOG_BASE, 512 KiB)
 *   0x170200000 : chain_stub trampoline (CHAIN_STUB_PA)
 */
#define DRAM_BASE           0x80000000ULL
#define DRAM_SIZE           0x100000000ULL

#define XNU_PHYS_BASE       0x100000000ULL
#define XNU_MEM_SIZE        0x6c000000ULL  /* 1.6875 GiB: 0x100000000..0x16bffffff */

#define MARKER_PA           0x170000000ULL
#define PANIC_LOG_BASE      0x170100000ULL
#define PANIC_LOG_SIZE      0x80000u
#define CHAIN_STUB_PA       0x86000000ULL
#define SMP_TRAMPOLINE_PA   0x86010000ULL  /* < 4 GiB so Unisoc ATF PSCI_CPU_ON accepts it */
#define UFS_SHARED_PA       0x170200000ULL /* RDWBLOCK shared mailbox page */
#define TOUCH_SHARED_PA     0x170210000ULL /* SNRTOUCH shared ring page (16 KiB) */
#define BATTERY_SHARED_PA   0x170220000ULL /* RDWBATT! shared battery page (16 KiB) */
#define AUDIO_SHARED_PA     0x170240000ULL /* SPRDAUD! shared 128 KiB audio ring buffer */
#define AUDIO_SHARED_SIZE   0x20000u
#define NVT_FW_BUF_PA       0x170280000ULL /* 128 KiB scratch buffer for Novatek CSOT fw */
#define UFS_BUFFER_PA       0x170300000ULL /* 1 MiB eMMC read/write bounce buffer */
#define UFS_BUFFER_SIZE     0x100000u
#define UFS_VERIFY_PA       0x170400000ULL /* 1 MiB read-back verify buffer for BLOCK_OP_WRITE */

/* ---- Non-destructive eMMC layout for HakiOS iOS 16.5 (512-byte sectors) ---- */
/* cust (mmcblk0p79) starts at LBA 13576192 (2048 MiB); active EROFS uses 642.17 MiB.
 *   643..644 MiB (128 KiB) : novatek_ts_csot_fw.bin (touchscreen RAM firmware)
 *   644..648 MiB (4 MiB)   : root_serenity.apfs (/dev/md1)
 *   648..2048 MiB (1400 MiB): system_serenity.apfs Extent 0 (/dev/ufs_darwin)
 * super (mmcblk0p48) starts at LBA 1386496; unused -cow tail (Update state: none):
 *   sectors 8577320..10485760 (931.85 MiB): system_serenity.apfs Extent 1 (/dev/ufs_darwin) */
#define CUST_PART_LBA       13576192u
#define NVT_FW_LBA          (CUST_PART_LBA + 643u * 2048u)   /* 14893056: novatek_ts_csot_fw.bin */
#define NVT_FW_SIZE         (128u * 1024u)                   /* 131072 bytes = 256 sectors */
#define WCN_FW_LBA          (CUST_PART_LBA + 644u * 2048u)   /* 14895104: wcnmodem.bin (SC2355 Wi-Fi/BT) */
#define WCN_FW_SIZE         1319880u                         /* exact /odm/firmware/wcnmodem.bin size */
#define WCN_DRAM_BASE       0x87000000ULL                    /* wcn-mem@87000000 (8 MiB reserved) */
#define WCN_SYNC_PA         0x877fdc00ULL                    /* apcp-sync-addr (qogirl6_s_wssm_phy_offset_p) */
#define ROOT_APFS_LBA       (1386496u + 5090u * 2048u)       /* 11810816: root_serenity.apfs (md1, 20 MiB w/ Panfrost) */
#define ROOT_APFS_SIZE      (20u * 1024u * 1024u)            /* 20 MiB = 40960 sectors (super 5090..5110 MiB) */
#define FLASHBOOT_APFS_LBA  (1386496u + 10477568u)           /* 11864064: flashboot_serenity.apfs (md0) */
#define FLASHBOOT_APFS_SIZE (4u * 1024u * 1024u)             /* 4 MiB = 8192 sectors */
/* 5 MiB scratch slot in unused super -cow tail right before flashboot (for 720x1640 BGRA fbshot) */
#define FBSHOT_LBA          (1386496u + 10465280u)           /* 11851776 (super 5110 MiB, 6 MiB before flashboot) */
#define FBSHOT_SECTORS      ((PANEL_W * PANEL_H * 4u + 511u) / 512u) /* 9225 sectors (4.5 MiB) */
#define DARWIN_EXT0_LBA     (CUST_PART_LBA + 648u * 2048u)   /* 14903296 */
#define DARWIN_EXT0_BLKS4K  (1400u * 256u)                   /* 358400 blocks (1400 MiB) */
#define DARWIN_EXT1_LBA     (1386496u + 8577320u)            /* 9963816 */
#define DARWIN_EXT1_BLKS4K  ((10424320u - 8577320u) / 8u)    /* 230875 blocks (901.85 MiB, stops before root_apfs) */
#define DARWIN_TOTAL_BLKS4K (DARWIN_EXT0_BLKS4K + DARWIN_EXT1_BLKS4K) /* 589275 (>= 588294) */
/* Persistent /private/var (journaled HFSX) in unused all-zero p69..p74
 * (common_rs2_a/b, common_rs3_a/b, reserve1, reserve2): LBA 13268992..13514752 (120 MiB).
 * common_rs1_b (p68) is intentionally skipped. */
#define DARWIN_DATA_LBA     13268992u
#define DARWIN_DATA_BLKS4K  30720u                           /* 120 MiB = 245760 sectors */
#define DARWIN_SYS_BLKS4K   DARWIN_TOTAL_BLKS4K              /* 589275 (read-only system/cryptex) */
#define DARWIN_ALL_BLKS4K   (DARWIN_SYS_BLKS4K + DARWIN_DATA_BLKS4K) /* 619995 */
/* Optional DSU 64 GB persistent /private/var extent table (16 KiB right before flashboot) */
#define HDSU_TABLE_LBA      11864032u
#define HDSU_TABLE_SECTORS  32u
#define USERDATA_LBA_MIN    18032640u                        /* mmcblk0p81 (userdata) start */
#define USERDATA_LBA_MAX    244281344u                       /* mmcblk0p81 (userdata) end */

/* ---- ramoops / pstore (from /reserved-memory/ramoops@fff80000) ---- */
/*
 * reg = <0x0 0xfff80000 0x0 0x40000> (256 KiB)
 * record-size = 0x8000, console-size = 0x8000, pmsg-size = 0x8000
 * Linux fs/pstore/ram.c places dump zones first, then console, then pmsg at end:
 *   0xfff80000..0xfffaffff : dmesg dump zones (6 x 32 KiB)
 *   0xfffb0000..0xfffb7fff : console-ramoops-0 (32 KiB)
 *   0xfffb8000..0xfffbffff : pmsg-ramoops-0    (32 KiB)
 */
#define RAMOOPS_BASE         0xfff80000ULL
#define RAMOOPS_SIZE         0x40000u
#define RAMOOPS_CONSOLE      0xfffb0000ULL
#define RAMOOPS_CONSOLE_SIZE 0x8000u
#define RAMOOPS_PMSG         0xfffb8000ULL
#define RAMOOPS_PMSG_SIZE    0x8000u
#define RAMOOPS_SIG          0x43474244u   /* "DBGC" */

/* ---- Display / Framebuffer (from U-Boot cmdline & uboot_log) ---- */
/* lcd_name=Panel_C3Z_42_02_0a_vid lcd_base=9cf2a000 lcd_size=1640x720 logo_bpix=32 */
#define FB_DEFAULT_BASE      0x9cf2a000ULL
#define PANEL_W              720u
#define PANEL_H              1640u
#define PANEL_PITCH          (PANEL_W * 4u)

/* ---- GIC-v3 (from /soc/interrupt-controller@10000000) ---- */
/* reg = <0x0 0x10000000 0x0 0x20000 0x0 0x10040000 0x0 0x100000> */
#define ARMIO_BASE           0x10000000ULL
#define ARMIO_SIZE           0x20000000ULL  /* 0x10000000..0x2fffffff */
#define GIC_DIST_BASE        0x10000000ULL
#define GIC_DIST_SIZE        0x20000ULL
#define GIC_CPU_BASE         0x10040000ULL  /* GICR base (stride 0x20000 x 8 CPUs) */
#define GIC_CPU_SIZE         0x100000ULL
#define GICR_SGI             (GIC_CPU_BASE + 0x10000ULL) /* CPU 0 SGI_base */

/* ---- UART (stdout-path = serial1:921600n8 -> 0x200c0000) ---- */
#define UART1_BASE           0x200c0000ULL

/* ---- CPUs (from /cpus in serenity.dts) ---- */
/* 6x Cortex-A55 (0x000..0x500) + 2x Cortex-A75 (0x600..0x700), PSCI SMC */
#define CPU_COUNT            8
#define SMALL_CORE_COUNT     6

static const uint32_t core_mpidr[CPU_COUNT] = {
	0x000, /* CPU 0: Cortex-A55 (boot core) */
	0x600, /* CPU 6: Cortex-A75 (big) */
	0x700, /* CPU 7: Cortex-A75 (big) */
	0x100, /* CPU 1: Cortex-A55 */
	0x200, /* CPU 2: Cortex-A55 */
	0x300, /* CPU 3: Cortex-A55 */
	0x400, /* CPU 4: Cortex-A55 */
	0x500, /* CPU 5: Cortex-A55 */
};

#define CPU_CLOCK_LITTLE     1600000000ULL
#define CPU_CLOCK_BIG        1800000000ULL

#endif /* SERENITY_H */
