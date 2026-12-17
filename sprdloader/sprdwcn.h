/*
 * Bare-metal Unisoc SC2355 (umw2631_qogirL6 integrated WCN) Cortex-M4 firmware loader
 * & power-on bringup for Redmi A5 (serenity / UMS9230E).
 *
 * Every single register, mask, voltage, GPIO, and polling condition was verified
 * directly from Redmi A5's serenity.dts, sc2730-regulator.ko, unisoc_wcn_bsp.ko,
 * and live Android 15 kernel boot trace.
 */
#ifndef SPRDWCN_H
#define SPRDWCN_H

#include <stdint.h>
#include "serenity.h"
#include "sprddbg.h"
#include "sdhci.h"
#include "novatek.h"
#include "sprdperiph.h"

/* Syscon physical bases (from serenity.dts phandles 0x11, 0x12, 0x5e, 0x15a..0x15c) */
#define WCN_AP_APB_BASE       0x64000000ULL
#define WCN_AP_PMU_BASE       0x64020000ULL
#define WCN_AP_PUB_APB_BASE   0x60000000ULL
#define WCN_BTWF_AHB_BASE     0x51130000ULL
#define WCN_AON_APB_BASE      0x5180c000ULL
#define WCN_AON_AHB_BASE      0x51880000ULL

/* SC2730 ADI regulator registers (from sc2730-regulator.ko) */
#define SC2730_PWR_WR_PROT_VALUE  0x1bd0u /* write 0x6e7f to unlock all LDO/DCDC registers! */
#define SC2730_PWR_WR_PROT_MAGIC  0x6e7fu
#define SC2730_LDO_VDDWCN_PD      0x191cu /* bit 0 = 0 enable, 1 powerdown */
#define SC2730_LDO_VDDWCN_VSEL    0x1920u /* [5:0], 900mV + 15mV*sel -> 0x14 = 1.20V */
#define SC2730_LDO_VDDSIM2_PD     0x1994u /* dcxo1v8-supply (<0x13c>): bit 0 = 0 enable */
#define SC2730_LDO_VDDSIM2_VSEL   0x1998u /* [7:0], 1200mV + 10mV*sel -> 0x3c = 1.80V */
#define SC2730_LDO_VDDWIFIPA_PD   0x19d0u /* bit 0 = 0 enable, 1 powerdown */
#define SC2730_LDO_VDDWIFIPA_VSEL 0x19d4u /* [7:0], 1200mV + 10mV*sel -> 0xd2 = 3.30V */

/* AP GPIOs (from serenity.dts cpwcn-btwf) */
#define WCN_MERLION_RST_GPIO      117u /* 0x75 */
#define WCN_MERLION_CHIP_EN_GPIO  118u /* 0x76 */

/* Sync magic values (qogirl6 / UMS9230E) */
#define WCN_BOOT_INIT_MAGIC       0x5a5a5a5au
#define WCN_BOOT_CP2_OK_QOGIRL6   0xf0f0f0ffu

static int wcn_powered_on = 0;
static int wcn_cp2_ready = 0;

static inline uint32_t wcn_rd32(uint64_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void wcn_wr32(uint64_t addr, uint32_t val)
{
	*(volatile uint32_t *)addr = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline void wcn_udelay(uint32_t us)
{
	uint64_t freq = 0, t0 = 0, t1 = 0;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	if (!freq)
		freq = 26000000ULL;
	uint64_t ticks = (freq * (uint64_t)us) / 1000000ULL;
	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
	do {
		__asm__ volatile("mrs %0, cntpct_el0" : "=r"(t1));
	} while ((t1 - t0) < ticks);
}

static inline void wcn_gpio_out(uint32_t pin, int val)
{
	uint64_t bank = AP_GPIO_BASE + (uint64_t)(pin >> 4) * 0x80ULL;
	uint32_t bit = 1u << (pin & 15u);
	*(volatile uint32_t *)(bank + 0x04) |= bit;  /* DMSK */
	*(volatile uint32_t *)(bank + 0x08) |= bit;  /* DIR = output */
	if (val)
		*(volatile uint32_t *)(bank + 0x00) |= bit;
	else
		*(volatile uint32_t *)(bank + 0x00) &= ~bit;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void wcn_dcache_inval_range(uint64_t addr, uint64_t len)
{
	uint64_t p = addr & ~63ULL;
	uint64_t end = addr + len;
	__asm__ volatile("dsb sy" ::: "memory");
	for (; p < end; p += 64ULL)
		__asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

static int sprd_wcn_boot(void)
{
	dbg_puts("WCN: loading wcnmodem.bin from eMMC...\n");

	/* 1. Load wcnmodem.bin (1,319,880 B = 2578 sectors) to WCN_DRAM_BASE (0x87000000) */
	uint32_t sectors = (WCN_FW_SIZE + 511u) / 512u;
	if (!sdhci_read_blocks(WCN_FW_LBA, sectors, (void *)WCN_DRAM_BASE)) {
		dbg_puts("WCN: eMMC read FAILED!\n");
		return 0;
	}
	/* 1b. Load optional merl_wifi_conf_t (5044 B) from cust+646 MiB into 0x87378000 for CMD_DOWNLOAD_INI */
	if (sdhci_read_blocks(WCN_FW_LBA + 4096ULL, 16u, (void *)0x87378000ULL)) {
		dcache_clean_range(0x87378000ULL, 8192u);
	}
	uint32_t img_magic = wcn_rd32(WCN_DRAM_BASE);
	if (img_magic != 0x001e5a58u) {
		dbg_puts("WCN: bad firmware magic=");
		dbg_hex(img_magic, 8);
		dbg_puts(" (expected 0x001e5a58)\n");
		return 0;
	}

	/* Zero tail of 2 MiB firmware slot and full 12 KiB sync/cali/first-init/dfs region (0x877fd000..0x87800000).
	 * CRITICAL: 0x877ffb10 MUST be 0 (matches wcn_poweron_device 0x30f1c) so M4 runs First Init, not Reinit! */
	uint64_t tail_start = WCN_DRAM_BASE + ((uint64_t)sectors * 512ULL);
	for (uint64_t p = tail_start; p < WCN_DRAM_BASE + 0x200000ULL; p += 8ULL)
		*(volatile uint64_t *)p = 0;
	for (uint64_t p = WCN_DRAM_BASE + 0x7fd000ULL; p < WCN_DRAM_BASE + 0x800000ULL; p += 8ULL)
		*(volatile uint64_t *)p = 0;

	/* Initialize sync magic word + efuse block (matches wcn_marlin_write_efuse on qogirl6) */
	wcn_wr32(WCN_SYNC_PA + 0x00u, WCN_BOOT_INIT_MAGIC);
	wcn_wr32(WCN_SYNC_PA + 0x10u, 0u);
	wcn_wr32(WCN_SYNC_PA + 0x14u, 0u);
	wcn_wr32(WCN_SYNC_PA + 0x18u, 0x432ff679u);
	wcn_wr32(WCN_SYNC_PA + 0x20u, 0x7967650fu);
	wcn_wr32(WCN_SYNC_PA + 0x24u, 0x22222222u);
	wcn_wr32(WCN_SYNC_PA + 0x28u, 0x33333333u);
	/* Calibration/config valid flag (wcn_proc_native_start 0x32624: 0xefeffefe at +0xf7c) */
	wcn_wr32(WCN_SYNC_PA + 0xf7cu, 0xefeffefeu);
	/* Platform chip ID (wcn_proc_native_start 0x3246c: AP_APB +0xe0/+0xe4 -> WCN_DRAM + 0x150000) */
	wcn_wr32(WCN_DRAM_BASE + 0x150000ULL, wcn_rd32(WCN_AP_APB_BASE + 0xe0u));
	wcn_wr32(WCN_DRAM_BASE + 0x150004ULL, wcn_rd32(WCN_AP_APB_BASE + 0xe4u));
	wcn_wr32(WCN_DRAM_BASE + 0x235130ULL, 0u); /* M4 Reset_Handler writes 0xaa/0xbc here */

	/* Flush firmware + sync/init page to DRAM PoC so WCN Cortex-M4 sees clean bytes */
	dcache_clean_range(WCN_DRAM_BASE, 0x240000ULL);
	dcache_clean_range(WCN_DRAM_BASE + 0x7fd000ULL, 0x3000ULL);

	/* 2. Enable WCN DDR base remap in PUB APB (0x60009018 = SET alias of 0x60008018 -> 0x70 = 0x87000000)
	 *    AND enable Unisoc hardware mailbox clock (0x64001004 = 0x04) BEFORE releasing WCN M4 reset!
	 *    (Otherwise M4 HardFaults at PC=0x11132c when its mailbox driver writes MBOX+0x1c!) */
	wcn_wr32(WCN_AP_PUB_APB_BASE + 0x9018u, 0x70u);
	wcn_wr32(WCN_AP_APB_BASE + 0x1004u, 0x04u);

	/* 2b. Release top-level WCN subsystem soft reset (wcn_sys_soft_release: ap-pmu 0x2b98 CLR bit 20).
	 *     NOTE: Do NOT call wcn_set_tcxo_init on qogirl6 (marlin.clktype=1 uses DCXO, TCXO broke 0x64020860!). */
	wcn_wr32(WCN_AP_PMU_BASE + 0x2b98u, 0x00100000u);
	wcn_udelay(500);

	/* 3. Hold GNSS sleep/shutdown (0x64000350 SET 0x00c00080) */
	wcn_wr32(WCN_AP_APB_BASE + 0x1350u, 0x00c00080u);

	/* 4. Power on SC2730 regulators (unlock PWR_WR_PROT 0x1bd0=0x6e7f first!) + Merlion GPIOs */
	if (adi_online) {
		uint16_t v = 0, wcn_pd = 0, wcn_vs = 0, pa_pd = 0, pa_vs = 0;
		adi_write16(SC2730_PWR_WR_PROT_VALUE, SC2730_PWR_WR_PROT_MAGIC);
		wcn_udelay(50);

		/* DCXO1V8 (LDO_VDDSIM2, phandle 0x13c) = 1.80V (sel=0x3c) & enable (clear bit 0) */
		if (adi_read16(SC2730_LDO_VDDSIM2_VSEL, &v))
			adi_write16(SC2730_LDO_VDDSIM2_VSEL, (uint16_t)((v & ~0xffu) | 0x3cu));
		if (adi_read16(SC2730_LDO_VDDSIM2_PD, &v))
			adi_write16(SC2730_LDO_VDDSIM2_PD, (uint16_t)(v & ~1u));
		wcn_udelay(100);

		/* VDDWCN = 1.20V (sel=0x14) & enable (clear bit 0) */
		if (adi_read16(SC2730_LDO_VDDWCN_VSEL, &v))
			adi_write16(SC2730_LDO_VDDWCN_VSEL, (uint16_t)((v & ~0x3fu) | 0x14u));
		if (adi_read16(SC2730_LDO_VDDWCN_PD, &v))
			adi_write16(SC2730_LDO_VDDWCN_PD, (uint16_t)(v & ~1u));
		wcn_udelay(100);

		/* Merlion chip-en=1, rst pulse 0->1 */
		wcn_gpio_out(WCN_MERLION_CHIP_EN_GPIO, 1);
		wcn_udelay(1000);
		wcn_gpio_out(WCN_MERLION_RST_GPIO, 0);
		wcn_udelay(1000);
		wcn_gpio_out(WCN_MERLION_RST_GPIO, 1);
		wcn_udelay(15000);

		/* VDDWIFIPA = 3.30V (sel=0xd2) & enable (clear bit 0) */
		if (adi_read16(SC2730_LDO_VDDWIFIPA_VSEL, &v))
			adi_write16(SC2730_LDO_VDDWIFIPA_VSEL, (uint16_t)((v & ~0xffu) | 0xd2u));
		if (adi_read16(SC2730_LDO_VDDWIFIPA_PD, &v))
			adi_write16(SC2730_LDO_VDDWIFIPA_PD, (uint16_t)(v & ~1u));
		wcn_udelay(2000);

		uint16_t s2_pd = 0, s2_vs = 0;
		adi_read16(SC2730_LDO_VDDSIM2_PD, &s2_pd);
		adi_read16(SC2730_LDO_VDDSIM2_VSEL, &s2_vs);
		adi_read16(SC2730_LDO_VDDWCN_PD, &wcn_pd);
		adi_read16(SC2730_LDO_VDDWCN_VSEL, &wcn_vs);
		adi_read16(SC2730_LDO_VDDWIFIPA_PD, &pa_pd);
		adi_read16(SC2730_LDO_VDDWIFIPA_VSEL, &pa_vs);
		dbg_puts("WCN LDO: s2_pd=");
		dbg_hex(s2_pd, 4);
		dbg_puts(" vs=");
		dbg_hex(s2_vs, 4);
		dbg_puts(" wcn_pd=");
		dbg_hex(wcn_pd, 4);
		dbg_puts(" vs=");
		dbg_hex(wcn_vs, 4);
		dbg_puts(" pa_pd=");
		dbg_hex(pa_pd, 4);
		dbg_puts(" vs=");
		dbg_hex(pa_vs, 4);
		dbg_puts("\n");
	}

	/* 5. wcn_sys_power_up (exact sequence from unisoc_wcn_bsp.ko + live dmesg) */
	wcn_powered_on = 1;
	wcn_wr32(WCN_AP_APB_BASE + 0x1358u, 0x04000000u); /* AON IP Force on SET */
	wcn_wr32(WCN_AP_PMU_BASE + 0x23a8u, 0x00ffff00u); /* CLR delay cnt bits */
	wcn_wr32(WCN_AP_PMU_BASE + 0x13a8u, 0x00020400u); /* SET delay cnt */
	wcn_wr32(WCN_AP_PMU_BASE + 0x23a8u, 0x01000000u); /* CLR auto shutdown */
	wcn_wr32(WCN_AP_PMU_BASE + 0x23a8u, 0x02000000u); /* CLR force shutdown */

	int pwr_ok = 0;
	for (int i = 0; i < 500; i++) {
		if ((wcn_rd32(WCN_AP_PMU_BASE + 0x0538u) & 0x1f000000u) == 0u) {
			pwr_ok = 1;
			break;
		}
		wcn_udelay(100);
	}

	wcn_wr32(WCN_AP_PMU_BASE + 0x2818u, 0x80u); /* CLR force deep */
	int wake_ok = 0;
	uint32_t wake_val = 0;
	for (int i = 0; i < 500; i++) {
		wake_val = wcn_rd32(WCN_AP_PMU_BASE + 0x0860u);
		if (((wake_val >> 28) & 0xfu) == 6u || (wake_val & 0xfu) == 6u) {
			wake_ok = 1;
			break;
		}
		wcn_udelay(100);
	}

	wcn_udelay(10000);
	wcn_wr32(WCN_AP_APB_BASE + 0x2358u, 0x04000000u); /* AON IP Force on CLR */

	int btwf_ok = 0;
	for (int i = 0; i < 500; i++) {
		uint32_t w = wcn_rd32(WCN_AP_APB_BASE + 0x0364u);
		uint32_t p = wcn_rd32(WCN_AP_APB_BASE + 0x0360u);
		if ((w & 0x301u) == 0x301u && p != 0u) {
			btwf_ok = 1;
			break;
		}
		wcn_udelay(100);
	}

	dbg_puts("WCN pwr=");
	dbg_dec((uint64_t)pwr_ok);
	dbg_puts(" wake=");
	dbg_dec((uint64_t)wake_ok);
	dbg_puts(" 860=");
	dbg_hex(wake_val, 8);
	dbg_puts(" btwf=");
	dbg_dec((uint64_t)btwf_ok);
	dbg_puts(" 360=");
	dbg_hex(wcn_rd32(WCN_AP_APB_BASE + 0x0360u), 8);
	dbg_puts(" 364=");
	dbg_hex(wcn_rd32(WCN_AP_APB_BASE + 0x0364u), 8);
	dbg_puts("\n");

	if (!pwr_ok || !wake_ok || !btwf_ok) {
		dbg_puts("WCN: sys power-up FAILED!\n");
		return 0;
	}

	/* 6. pll1_pll2_stable_time (0x5180c000); keep deep sleep disabled during bring-up */
	wcn_wr32(WCN_AON_APB_BASE + 0x3c8u, 0x015df072u);
	wcn_wr32(WCN_AON_APB_BASE + 0x3c4u, 0x015df072u);
	wcn_wr32(WCN_AON_APB_BASE + 0x3ccu, 0x01edb072u);
	wcn_wr32(WCN_AON_APB_BASE + 0x19cu, 0x20370228u);
	wcn_wr32(WCN_AON_APB_BASE + 0x168u, 0x00270000u);
	wcn_wr32(WCN_AON_APB_BASE + 0x090u, wcn_rd32(WCN_AON_APB_BASE + 0x090u) | 0x40000000u);
	/* Forbid deep sleep while we talk to WCN from AP */
	wcn_wr32(WCN_AON_AHB_BASE + 0x0c4u, 0u);

	/* 7. btwf_sys_poweron: BPLL1/2 power-on (0x5180c040 |= 3), RST PAD, hold reset, clear shutdown, DDR Boot, Sync addr, RELEASE! */
	wcn_wr32(WCN_AON_APB_BASE + 0x040u, wcn_rd32(WCN_AON_APB_BASE + 0x040u) | 0x3u);
	uint32_t apb354_pre = wcn_rd32(WCN_AP_APB_BASE + 0x0354u);
	wcn_wr32(WCN_AON_AHB_BASE + 0x054u, 0xffff0010u);
	wcn_wr32(WCN_AON_AHB_BASE + 0x00cu, wcn_rd32(WCN_AON_AHB_BASE + 0x00cu) | 0x55u);
	wcn_wr32(WCN_AON_APB_BASE + 0x098u, wcn_rd32(WCN_AON_APB_BASE + 0x098u) & ~0x100cu);
	if (apb354_pre != 0u)
		wcn_wr32(WCN_AP_APB_BASE + 0x2354u, 0xffffffffu);
	wcn_udelay(1000);

	wcn_wr32(WCN_BTWF_AHB_BASE + 0x410u, wcn_rd32(WCN_BTWF_AHB_BASE + 0x410u) | 0x03000000u);
	wcn_wr32(WCN_AON_AHB_BASE  + 0x04cu, 0x007fdc00u);
	wcn_wr32(WCN_AON_AHB_BASE  + 0x00cu, wcn_rd32(WCN_AON_AHB_BASE + 0x00cu) & ~0x55u);
	dbg_puts("WCN boot: pub=");
	dbg_hex(wcn_rd32(WCN_AP_PUB_APB_BASE + 0x8018u), 8);
	dbg_puts(" 354=");
	dbg_hex(apb354_pre, 8);
	dbg_puts(" b98=");
	dbg_hex(wcn_rd32(WCN_AP_PMU_BASE + 0x0b98u), 8);
	dbg_puts(" 410=");
	dbg_hex(wcn_rd32(WCN_BTWF_AHB_BASE + 0x410u), 8);
	dbg_puts(" 4c=");
	dbg_hex(wcn_rd32(WCN_AON_AHB_BASE + 0x04cu), 8);
	dbg_puts(" 0c=");
	dbg_hex(wcn_rd32(WCN_AON_AHB_BASE + 0x00cu), 8);
	dbg_puts(" pll40=");
	dbg_hex(wcn_rd32(WCN_AON_APB_BASE + 0x040u), 8);
	dbg_puts("\n");

	/* 8. Poll 0x877fdc00 for Cortex-M4 boot progress -> 0xf0f0f0ff (READY!) */
	uint32_t last_magic = 0;
	dbg_puts("WCN sync:");
	for (int i = 0; i < 300; i++) { /* up to 3000 ms */
		wcn_dcache_inval_range(WCN_SYNC_PA, 64);
		uint32_t m = wcn_rd32(WCN_SYNC_PA);
		if (m != last_magic) {
			dbg_puts(" ");
			dbg_hex(m, 8);
			last_magic = m;
		}
		if (m == WCN_BOOT_CP2_OK_QOGIRL6) {
			wcn_cp2_ready = 1;
			dbg_puts(" -> READY (");
			dbg_dec((uint64_t)(i * 10));
			dbg_puts("ms)!\n");

			/* Keep mailbox IRQs masked and drain stale RX FIFO before handing off to XNU hakios.sc2355 */
			const uint64_t MBOX_IN  = 0x641c0000ULL;
			const uint64_t MBOX_OUT = 0x641d0000ULL;
			wcn_wr32(MBOX_OUT + 0x10u, 0u);
			wcn_wr32(MBOX_IN  + 0x1cu, wcn_rd32(MBOX_IN  + 0x1cu) | 7u);
			wcn_wr32(MBOX_OUT + 0x1cu, wcn_rd32(MBOX_OUT + 0x1cu) | 7u);
			for (int d = 0; d < 64; d++) {
				uint32_t sts = wcn_rd32(MBOX_OUT + 0x14u);
				if ((((sts >> 16) & 0xffu) == ((sts >> 24) & 0xffu)) && !(sts & 4u))
					break;
				(void)wcn_rd32(MBOX_OUT + 0x04u);
				(void)wcn_rd32(MBOX_OUT + 0x08u);
				(void)wcn_rd32(MBOX_OUT + 0x00u);
				wcn_wr32(MBOX_OUT + 0x0cu, 1u);
			}
			return 1;
		}
		wcn_udelay(10000);
	}
	wcn_dcache_inval_range(WCN_DRAM_BASE, 256);
	wcn_dcache_inval_range(WCN_DRAM_BASE + 0x235130ULL, 64);
	dbg_puts(" -> TIMEOUT (last=");
	dbg_hex(last_magic, 8);
	dbg_puts(" m4dbg=");
	dbg_hex(wcn_rd32(WCN_DRAM_BASE + 0x235130ULL), 8);
	dbg_puts(" img0=");
	dbg_hex(wcn_rd32(WCN_DRAM_BASE), 8);
	dbg_puts(")\nWCN @87000000: ");
	{
		const volatile char *p = (const volatile char *)WCN_DRAM_BASE;
		for (int k = 0; k < 240; k++) {
			char c = p[k];
			if (c == '\0')
				break;
			dbg_putc((c >= 0x20 && c < 0x7f) ? c : '.');
		}
	}
	dbg_puts("\n");
	return 0;
}

static void sprd_wcn_quiesce(void)
{
	if (!wcn_powered_on)
		return;
	/* Only touch WCN AON AHB if BTWF is currently awake (never hang AHB bus in deep sleep!) */
	if ((wcn_rd32(WCN_AP_APB_BASE + 0x0364u) & 0x301u) == 0x301u) {
		wcn_wr32(WCN_AON_AHB_BASE + 0x00cu, wcn_rd32(WCN_AON_AHB_BASE + 0x00cu) | 0x55u);
		wcn_udelay(500);
	}
	/* Mask mailbox IRQs if mailbox clock was enabled */
	if (wcn_cp2_ready) {
		wcn_wr32(0x641c001cu, wcn_rd32(0x641c001cu) | 7u);
		wcn_wr32(0x641d001cu, wcn_rd32(0x641d001cu) | 7u);
	}
	/* Power down WCN domain back to cold state (AP-side PMU regs, always safe) */
	wcn_wr32(WCN_AP_PMU_BASE + 0x1b98u, 0x00100000u); /* assert top-level WCN soft reset */
	wcn_wr32(WCN_AP_PMU_BASE + 0x1818u, 0x80u);       /* force deep SET */
	wcn_wr32(WCN_AP_PMU_BASE + 0x13a8u, 0x03000000u); /* auto + force shutdown SET */
	wcn_wr32(WCN_AP_APB_BASE + 0x2350u, 0x00c00080u); /* clear GNSS hold */
	wcn_udelay(1000);
	/* Clear WCN sync/init DRAM region (0x877fd000..0x87800000) so Android WCN cold-boots cleanly */
	for (uint32_t off = 0; off < 0x3000u; off += 4u)
		*(volatile uint32_t *)(WCN_DRAM_BASE + 0x7fd000ULL + (uint64_t)off) = 0u;
	dcache_clean_range(WCN_DRAM_BASE + 0x7fd000ULL, 0x3000u);
	/* Disable SC2730 VDDWIFIPA, VDDWCN, & VDDSIM2 (dcxo1v8) regulators (set powerdown bit 0) */
	if (adi_online) {
		uint16_t v = 0;
		adi_write16(SC2730_PWR_WR_PROT_VALUE, SC2730_PWR_WR_PROT_MAGIC);
		if (adi_read16(SC2730_LDO_VDDWIFIPA_PD, &v))
			adi_write16(SC2730_LDO_VDDWIFIPA_PD, (uint16_t)(v | 1u));
		if (adi_read16(SC2730_LDO_VDDWCN_PD, &v))
			adi_write16(SC2730_LDO_VDDWCN_PD, (uint16_t)(v | 1u));
		if (adi_read16(SC2730_LDO_VDDSIM2_PD, &v))
			adi_write16(SC2730_LDO_VDDSIM2_PD, (uint16_t)(v | 1u));
	}
	wcn_powered_on = 0;
	wcn_cp2_ready = 0;
}

#endif /* SPRDWCN_H */
