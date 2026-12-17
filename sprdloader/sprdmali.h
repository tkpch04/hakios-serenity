/*
 * Bare-metal Unisoc T7250 (UMS9230E / qogirl6) ARM Mali-G57 MC1 (Valhall v9,
 * "Natt", 0x23100000) power-on, clock ungate, and hardware feature probe.
 *
 * Register offsets verified directly from Redmi A5's serenity.dts, mali_kbase.ko
 * (mali_power_on / mali_clock_on), and ums9230-clk.ko (gpu_eb / gpu_*_gate).
 */
#ifndef SPRDMALI_H
#define SPRDMALI_H

#include <stdint.h>
#include "sprddbg.h"

#define AON_APB_BASE          0x64000000ULL
#define AON_APB_EB0_SET       (AON_APB_BASE + 0x1000ULL)
#define AON_APB_GPU_EB        (1u << 11) /* 0x800 */

#define PMU_APB_BASE          0x64020000ULL
#define PMU_GPU_TOP_CFG       (PMU_APB_BASE + 0x02c4ULL)
#define PMU_GPU_TOP_CFG_CLR   (PMU_APB_BASE + 0x22c4ULL)
#define PMU_GPU_FORCE_SHUT    (1u << 25) /* 0x02000000 */
#define PMU_PWR_STATUS_GPU    (PMU_APB_BASE + 0x0500ULL)
#define PMU_GPU_TOP_MASK      0x001f0000u
#define PMU_GPU_CORE0_MASK    0x1f000000u

#define GPU_APB_BASE          0x23000000ULL
#define GPU_APB_CORE_CLK      (GPU_APB_BASE + 0x0004ULL)
#define GPU_APB_MEM_CLK       (GPU_APB_BASE + 0x0008ULL)
#define GPU_APB_SYS_CLK       (GPU_APB_BASE + 0x000cULL)

#define MALI_BASE             0x23100000ULL
#define MALI_GPU_ID           0x0000u
#define MALI_L2_FEATURES      0x0004u
#define MALI_TILER_FEATURES   0x000cu
#define MALI_MEM_FEATURES     0x0010u
#define MALI_MMU_FEATURES     0x0014u
#define MALI_AS_PRESENT       0x0018u
#define MALI_JS_PRESENT       0x001cu
#define MALI_GPU_IRQ_RAWSTAT  0x0020u
#define MALI_GPU_IRQ_CLEAR    0x0024u
#define MALI_GPU_COMMAND      0x0030u
#define MALI_SHADER_PRESENT   0x0100u
#define MALI_TILER_PRESENT    0x0110u
#define MALI_L2_PRESENT       0x0120u
#define MALI_SHADER_READY     0x0140u
#define MALI_TILER_READY      0x0150u
#define MALI_L2_READY         0x0160u
#define MALI_SHADER_PWRON     0x0180u
#define MALI_TILER_PWRON      0x0190u
#define MALI_L2_PWRON         0x01a0u

static inline uint32_t mali_rd(uint64_t addr) { return *(volatile uint32_t *)addr; }
static inline void mali_wr(uint64_t addr, uint32_t v) { *(volatile uint32_t *)addr = v; }

static int sprd_mali_probe(void)
{
	uint32_t pmu_cfg = mali_rd(PMU_GPU_TOP_CFG);
	uint32_t pmu_st = mali_rd(PMU_PWR_STATUS_GPU);
	uint32_t aon_eb = mali_rd(AON_APB_BASE);

	dbg_puts("MALI pre: PMU2C4=");
	dbg_hex(pmu_cfg, 8);
	dbg_puts(" PMU500=");
	dbg_hex(pmu_st, 8);
	dbg_puts(" AON_EB0=");
	dbg_hex(aon_eb, 8);
	dbg_puts("\n");

	/* 1. Power on GPU top domain (mali_power_on: clear top-force-shutdown bit 25) */
	mali_wr(PMU_GPU_TOP_CFG_CLR, PMU_GPU_FORCE_SHUT);
	__asm__ volatile("dsb sy");
	dbg_delay_ms(1);

	int top_ok = 0;
	for (int i = 0; i < 200; i++) {
		if ((mali_rd(PMU_PWR_STATUS_GPU) & PMU_GPU_TOP_MASK) == 0) {
			top_ok++;
			if (top_ok >= 5)
				break;
		} else {
			top_ok = 0;
		}
		dbg_delay_ms(1);
	}
	pmu_st = mali_rd(PMU_PWR_STATUS_GPU);
	dbg_puts("MALI pwr: PMU500=");
	dbg_hex(pmu_st, 8);
	dbg_puts(top_ok >= 5 ? " TOP_ON!\n" : " TOP_OFF (skipping MMIO)\n");
	if (top_ok < 5)
		return 0;

	/* 2. Enable AON gpu_eb (bit 11) and GPU APB core/mem/sys clock gates */
	mali_wr(AON_APB_EB0_SET, AON_APB_GPU_EB);
	__asm__ volatile("dsb sy");
	dbg_delay_ms(1);

	uint32_t c_core = mali_rd(GPU_APB_CORE_CLK);
	uint32_t c_mem  = mali_rd(GPU_APB_MEM_CLK);
	uint32_t c_sys  = mali_rd(GPU_APB_SYS_CLK);
	mali_wr(GPU_APB_CORE_CLK, c_core | 1u);
	mali_wr(GPU_APB_MEM_CLK,  c_mem  | 1u);
	mali_wr(GPU_APB_SYS_CLK,  c_sys  | 1u);
	__asm__ volatile("dsb sy");
	dbg_delay_ms(1);

	dbg_puts("MALI clk: core=");
	dbg_hex(mali_rd(GPU_APB_CORE_CLK), 8);
	dbg_puts(" mem=");
	dbg_hex(mali_rd(GPU_APB_MEM_CLK), 8);
	dbg_puts(" sys=");
	dbg_hex(mali_rd(GPU_APB_SYS_CLK), 8);
	dbg_puts("\n");

	/* 3. Read Mali-G57 identification & feature registers at 0x23100000 */
	uint32_t gid   = mali_rd(MALI_BASE + MALI_GPU_ID);
	uint32_t l2f   = mali_rd(MALI_BASE + MALI_L2_FEATURES);
	uint32_t tilf  = mali_rd(MALI_BASE + MALI_TILER_FEATURES);
	uint32_t memf  = mali_rd(MALI_BASE + MALI_MEM_FEATURES);
	uint32_t mmuf  = mali_rd(MALI_BASE + MALI_MMU_FEATURES);
	uint32_t asp   = mali_rd(MALI_BASE + MALI_AS_PRESENT);
	uint32_t jsp   = mali_rd(MALI_BASE + MALI_JS_PRESENT);
	uint32_t sh_p  = mali_rd(MALI_BASE + MALI_SHADER_PRESENT);
	uint32_t ti_p  = mali_rd(MALI_BASE + MALI_TILER_PRESENT);
	uint32_t l2_p  = mali_rd(MALI_BASE + MALI_L2_PRESENT);

	dbg_puts("MALI GPU_ID=");
	dbg_hex(gid, 8);
	dbg_puts(" SH=");
	dbg_hex(sh_p, 2);
	dbg_puts(" TI=");
	dbg_hex(ti_p, 2);
	dbg_puts(" L2=");
	dbg_hex(l2_p, 2);
	dbg_puts(" AS=");
	dbg_hex(asp, 2);
	dbg_puts(" JS=");
	dbg_hex(jsp, 2);
	dbg_puts("\nMALI FEAT: L2=");
	dbg_hex(l2f, 8);
	dbg_puts(" TILER=");
	dbg_hex(tilf, 8);
	dbg_puts(" MEM=");
	dbg_hex(memf, 8);
	dbg_puts(" MMU=");
	dbg_hex(mmuf, 8);
	dbg_puts("\n");

	/* 4. Soft reset & power on L2 + Tiler + Shader 0 to prove full hardware bringup */
	mali_wr(MALI_BASE + MALI_GPU_IRQ_CLEAR, 0xffffffffu);
	mali_wr(MALI_BASE + MALI_GPU_COMMAND, 0x01u); /* SOFT_RESET */
	for (int i = 0; i < 50; i++) {
		if (mali_rd(MALI_BASE + MALI_GPU_IRQ_RAWSTAT) & (1u << 8)) /* RESET_COMPLETED */
			break;
		dbg_delay_ms(1);
	}
	mali_wr(MALI_BASE + MALI_GPU_IRQ_CLEAR, 0xffffffffu);
	mali_wr(MALI_BASE + MALI_L2_PWRON, l2_p);
	mali_wr(MALI_BASE + MALI_TILER_PWRON, ti_p);
	mali_wr(MALI_BASE + MALI_SHADER_PWRON, sh_p);
	for (int i = 0; i < 50; i++) {
		if ((mali_rd(MALI_BASE + MALI_L2_READY) & l2_p) == l2_p &&
		    (mali_rd(MALI_BASE + MALI_TILER_READY) & ti_p) == ti_p &&
		    (mali_rd(MALI_BASE + MALI_SHADER_READY) & sh_p) == sh_p)
			break;
		dbg_delay_ms(1);
	}
	dbg_puts("MALI READY: L2=");
	dbg_hex(mali_rd(MALI_BASE + MALI_L2_READY), 2);
	dbg_puts(" TI=");
	dbg_hex(mali_rd(MALI_BASE + MALI_TILER_READY), 2);
	dbg_puts(" SH=");
	dbg_hex(mali_rd(MALI_BASE + MALI_SHADER_READY), 2);
	dbg_puts(" PMU500=");
	dbg_hex(mali_rd(PMU_PWR_STATUS_GPU), 8);
	dbg_puts("\n");
	return (gid >> 16) == 0x9091u;
}

#endif /* SPRDMALI_H */
