/*
 * Bare-metal Unisoc (Spreadtrum) SDHCI-r11 eMMC reader (sdio@201d0000) for Redmi A5 (serenity).
 *
 * U-Boot leaves sdio@201d0000 in SDHCI v4 + 64-bit addressing + HS200 + 8-bit SDMA mode:
 *   HCTL=0x20 (8-bit, SDMA), HCTL2=0x3005 (v4 + 64-bit + HS200).
 * In SDHCI v4 64-bit SDMA mode:
 *   - 0x00 (ARGUMENT2)  = 32-bit block count
 *   - 0x04 (BLOCK_SIZE) = (7 << 12) | 512 (512 KiB SDMA boundary, 512 B sector)
 *   - 0x58/0x5C         = 64-bit SDMA system address (dst PA)
 *   - 0x2F BIT(3)       = SDHCI_HW_RESET_CARD (MUST stay 1!)
 *   - 0x34              = masked with 0x1B7F410B (CMD_DONE=0x1, XFER_DONE=0x2, DMA_INT=0x8)
 * Read-only by construction (CMD17 / CMD18 only).
 */
#ifndef SDHCI_H
#define SDHCI_H

#include <stdint.h>
#include "serenity.h"
#include "sprddbg.h"

extern void dcache_clean_range(uint64_t va, uint64_t len);

#define SDHCI_BASE                 0x201d0000ULL

#define SDHCI_ARGUMENT2            0x00
#define SDHCI_BLOCK_SIZE           0x04
#define SDHCI_ARGUMENT             0x08
#define SDHCI_TRANSFER_MODE        0x0C
#define SDHCI_COMMAND              0x0E
#define SDHCI_RESPONSE0            0x10
#define SDHCI_PRESENT_STATE        0x24
#define SDHCI_HOST_CONTROL         0x28
#define SDHCI_CLOCK_CONTROL        0x2C
#define SDHCI_TIMEOUT_CONTROL      0x2E
#define SDHCI_SOFTWARE_RESET       0x2F
#define SDHCI_INT_STATUS           0x30
#define SDHCI_INT_ENABLE           0x34
#define SDHCI_SIGNAL_ENABLE        0x38
#define SDHCI_HOST_CONTROL2        0x3E
#define SDHCI_ADMA_ADDR_LO         0x58
#define SDHCI_ADMA_ADDR_HI         0x5C

#define SDHCI_SPRD_INT_MASK        0x1B7F410Bu
#define SDHCI_HW_RESET_CARD        0x08u

#define SDHCI_INT_CMD_DONE         (1u << 0)
#define SDHCI_INT_XFER_DONE        (1u << 1)
#define SDHCI_INT_DMA_END          (1u << 3)
#define SDHCI_INT_ERROR            (1u << 15)

#define SDHCI_STATE_CMD_INHIBIT    (1u << 0)
#define SDHCI_STATE_DAT_INHIBIT    (1u << 1)

static inline uint8_t  sd_rd8(uint32_t off)  { return *(volatile uint8_t  *)(SDHCI_BASE + off); }
static inline uint16_t sd_rd16(uint32_t off) { return *(volatile uint16_t *)(SDHCI_BASE + off); }
static inline uint32_t sd_rd32(uint32_t off) { return *(volatile uint32_t *)(SDHCI_BASE + off); }
static inline void sd_wr8(uint32_t off, uint8_t v)   { *(volatile uint8_t  *)(SDHCI_BASE + off) = v; }
static inline void sd_wr16(uint32_t off, uint16_t v) { *(volatile uint16_t *)(SDHCI_BASE + off) = v; }
static inline void sd_wr32(uint32_t off, uint32_t v) { *(volatile uint32_t *)(SDHCI_BASE + off) = v; }

static uint32_t sdhci_last_err;
static const char *sdhci_last_stage;

static void sdhci_reset_cmd_dat(void)
{
	uint8_t cur = sd_rd8(SDHCI_SOFTWARE_RESET) & SDHCI_HW_RESET_CARD;
	sd_wr8(SDHCI_SOFTWARE_RESET, cur | 0x06u);
	uint64_t end = dbg_ticks() + dbg_freq() / 20;
	while ((sd_rd8(SDHCI_SOFTWARE_RESET) & 0x06u) && dbg_ticks() < end) { }
	sd_wr32(SDHCI_INT_STATUS, 0xffffffffu);
}

static int sdhci_wait_inhibit(uint32_t mask)
{
	uint64_t end = dbg_ticks() + dbg_freq() / 2;
	while (sd_rd32(SDHCI_PRESENT_STATE) & mask) {
		if (dbg_ticks() >= end) {
			sdhci_last_stage = "inhibit";
			sdhci_last_err = sd_rd32(SDHCI_PRESENT_STATE);
			return 0;
		}
	}
	return 1;
}

static int sdhci_read_blocks(uint32_t lba, uint32_t count, void *dst)
{
	uint64_t pa = (uint64_t)dst;
	if (count == 0)
		return 1;

	sd_wr32(SDHCI_INT_ENABLE, SDHCI_SPRD_INT_MASK);
	sd_wr32(SDHCI_SIGNAL_ENABLE, 0);
	sd_wr8(SDHCI_TIMEOUT_CONTROL, 0x0e);

	while (count > 0) {
		/* Keep chunk <= 512 sectors (256 KiB) so it stays within 512 KiB SDMA boundary */
		uint32_t chunk = count > 512 ? 512 : count;
		uint32_t bytes = chunk * 512u;

		if (!sdhci_wait_inhibit(SDHCI_STATE_CMD_INHIBIT | SDHCI_STATE_DAT_INHIBIT))
			return 0;

		/* Clean/invalidate destination cache lines before DMA */
		dcache_clean_range(pa, bytes);

		sd_wr32(SDHCI_INT_STATUS, 0xffffffffu);
		/* Ensure SDMA mode (bits 4:3 = 00) while preserving 8-bit bus width (0x20) */
		sd_wr8(SDHCI_HOST_CONTROL, sd_rd8(SDHCI_HOST_CONTROL) & ~0x18u);
		/* 512 KiB SDMA boundary (7 << 12) | 512 B block size */
		sd_wr16(SDHCI_BLOCK_SIZE, (7u << 12) | 512u);
		/* 64-bit SDMA destination address in ADMA_SA_LO/HI (SDHCI v4) */
		sd_wr32(SDHCI_ADMA_ADDR_LO, (uint32_t)(pa & 0xffffffffu));
		sd_wr32(SDHCI_ADMA_ADDR_HI, (uint32_t)(pa >> 32));
		/* 32-bit block count in ARGUMENT2 (SDHCI v4 on Spreadtrum) */
		sd_wr32(SDHCI_ARGUMENT2, chunk);
		sd_wr32(SDHCI_ARGUMENT, lba);

		if (chunk == 1) {
			/* Read | DMA */
			sd_wr16(SDHCI_TRANSFER_MODE, 0x0011u);
			sd_wr16(SDHCI_COMMAND, (17u << 8) | 0x3au);
		} else {
			/* Multi-block | Read | Auto-CMD12 | BlkCntEn | DMA */
			sd_wr16(SDHCI_TRANSFER_MODE, 0x0037u);
			sd_wr16(SDHCI_COMMAND, (18u << 8) | 0x3au);
		}

		/* Poll until XFER_DONE (re-arming SDMA address if DMA boundary hits) */
		uint64_t end = dbg_ticks() + dbg_freq() * 2;
		uint64_t cur_pa = pa;
		int done = 0;
		while (dbg_ticks() < end) {
			uint32_t st = sd_rd32(SDHCI_INT_STATUS);
			if (st & SDHCI_INT_ERROR) {
				sdhci_last_stage = (chunk == 1) ? "cmd17-sdma" : "cmd18-sdma";
				sdhci_last_err = st;
				sd_wr32(SDHCI_INT_STATUS, st);
				sdhci_reset_cmd_dat();
				return 0;
			}
			if (st & SDHCI_INT_XFER_DONE) {
				sd_wr32(SDHCI_INT_STATUS, st);
				done = 1;
				break;
			}
			if (st & SDHCI_INT_DMA_END) {
				sd_wr32(SDHCI_INT_STATUS, SDHCI_INT_DMA_END);
				cur_pa = (cur_pa + 0x80000ULL) & ~0x7ffffULL;
				sd_wr32(SDHCI_ADMA_ADDR_LO, (uint32_t)(cur_pa & 0xffffffffu));
				sd_wr32(SDHCI_ADMA_ADDR_HI, (uint32_t)(cur_pa >> 32));
			}
		}
		if (!done) {
			sdhci_last_stage = "sdma-tmo";
			sdhci_last_err = sd_rd32(SDHCI_INT_STATUS);
			sdhci_reset_cmd_dat();
			return 0;
		}
		/* Invalidate again so CPU sees DMA-written bytes */
		dcache_clean_range(pa, bytes);

		pa += bytes;
		lba += chunk;
		count -= chunk;
	}
	return 1;
}

/* Internal SDMA write helper; ONLY call from strictly bounds-checked wrappers below. */
static int sdhci_write_blocks_inner(uint32_t lba, uint32_t count, const void *src)
{
	uint64_t pa = (uint64_t)src;
	if (count == 0)
		return 1;

	sd_wr32(SDHCI_INT_ENABLE, SDHCI_SPRD_INT_MASK);
	sd_wr32(SDHCI_SIGNAL_ENABLE, 0);
	sd_wr8(SDHCI_TIMEOUT_CONTROL, 0x0e);

	while (count > 0) {
		uint32_t chunk = count > 256 ? 256 : count;
		uint32_t bytes = chunk * 512u;

		if (!sdhci_wait_inhibit(SDHCI_STATE_CMD_INHIBIT | SDHCI_STATE_DAT_INHIBIT))
			return 0;

		dcache_clean_range(pa, bytes);
		sd_wr32(SDHCI_INT_STATUS, 0xffffffffu);
		sd_wr8(SDHCI_HOST_CONTROL, sd_rd8(SDHCI_HOST_CONTROL) & ~0x18u);
		sd_wr16(SDHCI_BLOCK_SIZE, (7u << 12) | 512u);
		sd_wr32(SDHCI_ADMA_ADDR_LO, (uint32_t)(pa & 0xffffffffu));
		sd_wr32(SDHCI_ADMA_ADDR_HI, (uint32_t)(pa >> 32));
		sd_wr32(SDHCI_ARGUMENT2, chunk);
		sd_wr32(SDHCI_ARGUMENT, lba);

		if (chunk == 1) {
			/* Write | DMA */
			sd_wr16(SDHCI_TRANSFER_MODE, 0x0001u);
			sd_wr16(SDHCI_COMMAND, (24u << 8) | 0x3au);
		} else {
			/* Multi-block | Write | Auto-CMD12 | BlkCntEn | DMA */
			sd_wr16(SDHCI_TRANSFER_MODE, 0x0027u);
			sd_wr16(SDHCI_COMMAND, (25u << 8) | 0x3au);
		}

		uint64_t end = dbg_ticks() + dbg_freq() * 2;
		uint64_t cur_pa = pa;
		int done = 0;
		while (dbg_ticks() < end) {
			uint32_t st = sd_rd32(SDHCI_INT_STATUS);
			if (st & SDHCI_INT_ERROR) {
				sdhci_last_stage = "cmd25-sdma";
				sdhci_last_err = st;
				sd_wr32(SDHCI_INT_STATUS, st);
				sdhci_reset_cmd_dat();
				return 0;
			}
			if (st & SDHCI_INT_XFER_DONE) {
				sd_wr32(SDHCI_INT_STATUS, st);
				done = 1;
				break;
			}
			if (st & SDHCI_INT_DMA_END) {
				sd_wr32(SDHCI_INT_STATUS, SDHCI_INT_DMA_END);
				cur_pa = (cur_pa + 0x80000ULL) & ~0x7ffffULL;
				sd_wr32(SDHCI_ADMA_ADDR_LO, (uint32_t)(cur_pa & 0xffffffffu));
				sd_wr32(SDHCI_ADMA_ADDR_HI, (uint32_t)(cur_pa >> 32));
			}
		}
		if (!done) {
			sdhci_last_stage = "wr-tmo";
			sdhci_last_err = sd_rd32(SDHCI_INT_STATUS);
			sdhci_reset_cmd_dat();
			return 0;
		}
		pa += bytes;
		lba += chunk;
		count -= chunk;
	}
	return 1;
}

/* Strictly bounds-checked write ONLY into the 5 MiB FBSHOT_LBA scratch slot in unused super -cow tail */
static int sdhci_write_fbshot(uint32_t lba, uint32_t count, const void *src)
{
	if (lba < FBSHOT_LBA || (uint64_t)lba + count > (uint64_t)FBSHOT_LBA + FBSHOT_SECTORS + 8u)
		return 0;
	return sdhci_write_blocks_inner(lba, count, src);
}

/* Strictly bounds-checked write ONLY into the 120 MiB DARWIN_DATA_LBA slot (p69..p74: LBA 13268992..13514752) */
static int sdhci_write_data(uint32_t lba, uint32_t count, const void *src)
{
	uint64_t end_lba = (uint64_t)DARWIN_DATA_LBA + (uint64_t)DARWIN_DATA_BLKS4K * 8ULL;
	if (lba < DARWIN_DATA_LBA || (uint64_t)lba + count > end_lba)
		return 0;
	return sdhci_write_blocks_inner(lba, count, src);
}

/* Strictly bounds-checked write ONLY inside a verified DSU extent within userdata (mmcblk0p81) */
static int sdhci_write_dsu_extent(uint32_t lba, uint32_t count, const void *src,
    uint32_t ext_lba, uint32_t ext_sectors)
{
	if (lba < USERDATA_LBA_MIN || (uint64_t)lba + count > USERDATA_LBA_MAX)
		return 0;
	if (lba < ext_lba || (uint64_t)lba + count > (uint64_t)ext_lba + ext_sectors)
		return 0;
	return sdhci_write_blocks_inner(lba, count, src);
}

#endif /* SDHCI_H */
