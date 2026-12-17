/*
 * Bare-metal Unisoc T7250 (UMS9230E) Audio Engine for Redmi A5 (serenity):
 *   AP (CPU 7 real-time loop) -> VBC v4 (0x56480000) DAC0 48 kHz L/R FIFO
 *   -> SC2730 Digital Codec (0x56750000) -> SC2730 AUDIF (ADI 0x0100)
 *   -> SC2730 Analog DACL->SPKL (ADI 0x1000) -> FourSemi FS1588 Smart PA (I2C6 0x20220000 @ 0x34 + GPIO 58)
 *
 * Register tables empirically verified from live Redmi A5 Android 15 48 kHz speaker playback
 * (/proc/asound/card0/vbc, /proc/asound/card0/sprd-codec, /sys/bus/i2c/devices/6-0034/dump)
 * and vendor modules (agdsp_pd.ko, sprd_audcp_boot.ko, snd-soc-sprd-vbc-v4.ko,
 * snd-soc-sprd-codec-sc2730.ko, snd-soc-fs15xx.ko).
 */
#ifndef SPRDAUDIO_H
#define SPRDAUDIO_H

#include <stdint.h>
#include "serenity.h"
#include "sprddbg.h"
#include "novatek.h"
#include "sprdperiph.h"

/* ---- Shared XNU <-> CPU 7 audio ring buffer at AUDIO_SHARED_PA (0x170240000, 128 KiB) ---- */
#define LOADER_AUDIO_MAGIC      0x2144554144525053ULL /* "SPRDAUD!" */
#define LOADER_AUDIO_VERSION    1u
#define AUDIO_RING_FRAMES       16384u                /* 341 ms @ 48 kHz; power of 2 */
#define AUDIO_RING_MASK         (AUDIO_RING_FRAMES - 1u)

struct loader_audio {
	/* Cacheline 0 (offset 0..63): immutable header initialized before XNU starts */
	uint64_t magic;
	uint32_t version;
	uint32_t ring_frames;
	uint32_t pad_hdr[12];
	/* Cacheline 1 (offset 64..127): producer-written ONLY (XNU via ml_io_map uncached) */
	volatile uint32_t write_idx;    /* monotonic frame counter written by XNU */
	volatile uint32_t muted;        /* 1 when Darwin mutes output */
	volatile uint32_t vol_q15;      /* 0..32768 (informational; XNU pre-scales PCM) */
	uint32_t pad_prod[13];
	/* Cacheline 2 (offset 128..191): consumer-written ONLY (CPU 7) */
	volatile uint32_t read_idx;     /* monotonic frame counter consumed by CPU 7 */
	volatile uint32_t hw_ready;
	volatile uint32_t pa_on;
	volatile uint32_t frames_played;
	volatile uint32_t underruns;
	volatile uint32_t fifo_sts_l;
	volatile uint32_t vbc_probe;
	volatile uint32_t fs15_id;
	volatile uint32_t aud_dbg;
	uint32_t pad_cons[7];
	/* Offset 192..65727: interleaved packed stereo frames (low16 = L, high16 = R) */
	volatile uint32_t pcm[AUDIO_RING_FRAMES];
};

_Static_assert(__builtin_offsetof(struct loader_audio, write_idx) == 64, "loader_audio.write_idx");
_Static_assert(__builtin_offsetof(struct loader_audio, read_idx) == 128, "loader_audio.read_idx");
_Static_assert(__builtin_offsetof(struct loader_audio, pcm) == 192, "loader_audio.pcm");

/* ---- Hardware MMIO bases (verified from live Redmi A5 DT) ---- */
#define AUD_PMU_APB_BASE        0x64020000ULL
#define AUD_AON_APB_BASE        0x64000000ULL
#define AUD_G3_PLL_BASE         0x64580000ULL /* audio_gate: offset 0x24 bit 1 (SET +0x1000) */
#define AUD_AGCP_AHB_BASE       0x56000000ULL
#define AUD_VBC_BASE            0x56480000ULL /* AP-side VBC (FIFOs +0x00/+0x04, ctrl +0x20..+0x6c) */
#define AUD_VBC_DSP_BASE        0x56700000ULL /* DSP-side VBC (0x01700000 + 0x55000000: +0xdcc..+0xf98) */
#define AUD_CODEC_DIG_BASE      0x56750000ULL

/* Stock AGDSP partition (l_agdsp_b = mmcblk0p31) & audio-mem-mgr reserved DRAM (never overlaps XNU/WCN) */
#define AGDSP_PART_LBA          555008u       /* /dev/block/by-name/l_agdsp_b */
#define AGDSP_PART_SECTORS      12288u        /* 6 MiB */
#define AGDSP_DRAM_BASE         0x88f00000ULL /* 7 MiB reserved: 0x88f00000..0x89600000 */
#define AGDSP_SHM_CMD_PA        0x94380000ULL /* cmdaddr (0x400) */
#define AGDSP_SHM_SMSG_PA       0x94380400ULL /* smsg-addr (0xa10): tx@+0, rx@+0x500, ptrs@+0xa00 */
#define AGDSP_MBOX_INBOX        0x641c0000ULL
#define AGDSP_MBOX_OUTBOX       0x641d0000ULL
#define AGDSP_MBOX_DST          5u            /* mboxes = <0xb9 0x05 0x00> */

#define AUD_I2C6_BASE           0x20220000ULL
#define AUD_AP_CLK_I2C6_CFG     0x20010048ULL /* 0x20010020 + 0x0a * 4 */
#define AUD_I2C6_APB_BIT        (1u << 27)
#define FS1588_I2C_ADDR         0x34u
#define FS1588_MOD_GPIO         58u           /* 0x3a: mod-gpios on AON GPIO 0x641b0000 */

/* SC2730 ADI windows */
#define SC2730_AUDIF_ADI_BASE   0x0100u
#define SC2730_ANA_ADI_BASE     0x1000u

/* sprd,sc9860-i2c register offsets */
#define SPRD_I2C_CTL            0x00u
#define SPRD_I2C_ADDR_CFG       0x04u
#define SPRD_I2C_COUNT          0x08u
#define SPRD_I2C_RX             0x0cu
#define SPRD_I2C_TX             0x10u
#define SPRD_I2C_STATUS         0x14u
#define SPRD_I2C_DVD0           0x20u
#define SPRD_I2C_DVD1           0x24u
#define SPRD_I2C_STA0_DVD       0x28u
#define SPRD_I2C_RST            0x2cu

#define SPRD_I2C_STP_EN         (1u << 20)
#define SPRD_I2C_DVD_OPT        (1u << 8)
#define SPRD_I2C_MODE_RD        (1u << 3)
#define SPRD_I2C_EN             (1u << 2)
#define SPRD_I2C_INT_EN         (1u << 1)
#define SPRD_I2C_START          (1u << 0)

#define SPRD_I2C_FIFO_EMPTY     (1u << 3)
#define SPRD_I2C_INT            (1u << 2)
#define SPRD_I2C_RX_ACK         (1u << 1)
#define SPRD_I2C_BUSY           (1u << 0)

static inline uint32_t aud_rd32(uint64_t addr) { return *(volatile uint32_t *)addr; }
static inline void aud_wr32(uint64_t addr, uint32_t v) { *(volatile uint32_t *)addr = v; }

static void aud_udelay(uint32_t us)
{
	uint64_t t0 = dbg_ticks();
	uint64_t wait = ((uint64_t)us * dbg_freq() + 999999ULL) / 1000000ULL;
	while ((dbg_ticks() - t0) < wait)
		__asm__ volatile("yield");
}

static inline void aud_gpio_out(uint32_t pin, int val)
{
	uint64_t bank = AP_GPIO_BASE + (uint64_t)(pin >> 4) * 0x80ULL;
	uint32_t bit = 1u << (pin & 15u);
	*(volatile uint32_t *)(bank + 0x04u) |= bit; /* DMSK = 1 */
	*(volatile uint32_t *)(bank + 0x08u) |= bit; /* DIR = output */
	uint32_t d = *(volatile uint32_t *)(bank + 0x00u);
	if (val) d |= bit;
	else     d &= ~bit;
	*(volatile uint32_t *)(bank + 0x00u) = d;
}

/* ---- Minimal polling sprd-i2c6 driver (0x20220000, 100 kHz from 26 MHz) ---- */
static void aud_i2c6_init(void)
{
	/* Enable AP_APB I2C6 clock (bit 27) and select 26 MHz clock source */
	aud_wr32(AP_APB_EB_SET, AUD_I2C6_APB_BIT);
	aud_wr32(AUD_AP_CLK_I2C6_CFG, 0u);
	aud_udelay(20);

	/* 100 kHz SCL from 26 MHz source: prescale = 26e6/(4*100e3) - 1 = 64 */
	uint32_t dvd = 64u;
	uint32_t high = ((dvd << 1) * 2u) / 5u; /* 51 */
	uint32_t low  = ((dvd << 1) * 3u) / 5u; /* 76 */

	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_CTL, SPRD_I2C_DVD_OPT | (15u << 16) | (4u << 12));
	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_DVD0, (high << 16) | low);
	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_DVD1, 0u);
	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_STA0_DVD, 104u); /* 4 us * 26 MHz */
	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_RST, 1u);
	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_STATUS, 0u);
	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_CTL,
	    aud_rd32(AUD_I2C6_BASE + SPRD_I2C_CTL) | SPRD_I2C_EN | SPRD_I2C_INT_EN);
}

static int aud_i2c6_xfer(uint8_t addr7, const uint8_t *tx, uint32_t tx_len,
    uint8_t *rx, uint32_t rx_len, int send_stop)
{
	int is_rd = (rx != 0 && rx_len > 0);
	uint32_t count = is_rd ? rx_len : tx_len;
	uint32_t ctl;

	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_RST, 1u);
	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_STATUS,
	    aud_rd32(AUD_I2C6_BASE + SPRD_I2C_STATUS) & ~SPRD_I2C_INT);
	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_ADDR_CFG, (uint32_t)addr7 << 1);
	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_COUNT, count);

	ctl = aud_rd32(AUD_I2C6_BASE + SPRD_I2C_CTL);
	ctl &= ~(SPRD_I2C_START | SPRD_I2C_MODE_RD | SPRD_I2C_STP_EN);
	if (is_rd)
		ctl |= SPRD_I2C_MODE_RD;
	if (!send_stop)
		ctl |= SPRD_I2C_STP_EN; /* STP_EN=1 suppresses STOP */
	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_CTL, ctl);

	if (!is_rd) {
		for (uint32_t i = 0; i < tx_len; i++)
			aud_wr32(AUD_I2C6_BASE + SPRD_I2C_TX, tx[i]);
	}

	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_CTL, ctl | SPRD_I2C_START);

	uint64_t t0 = dbg_ticks();
	uint64_t lim = (dbg_freq() * 10ULL) / 1000ULL; /* 10 ms timeout */
	uint32_t st = 0;
	int done = 0;
	while ((dbg_ticks() - t0) < lim) {
		st = aud_rd32(AUD_I2C6_BASE + SPRD_I2C_STATUS);
		if (st & SPRD_I2C_INT) {
			done = 1;
			break;
		}
		__asm__ volatile("yield");
	}

	if (done && is_rd) {
		for (uint32_t i = 0; i < rx_len; i++)
			rx[i] = (uint8_t)(aud_rd32(AUD_I2C6_BASE + SPRD_I2C_RX) & 0xffu);
	}

	/* Wait briefly for bus not-busy if sending STOP */
	if (done && send_stop) {
		uint64_t t1 = dbg_ticks();
		uint64_t lim2 = (dbg_freq() * 2ULL) / 1000ULL;
		while ((aud_rd32(AUD_I2C6_BASE + SPRD_I2C_STATUS) & SPRD_I2C_BUSY) &&
		       (dbg_ticks() - t1) < lim2)
			__asm__ volatile("yield");
	}

	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_CTL,
	    aud_rd32(AUD_I2C6_BASE + SPRD_I2C_CTL) & ~SPRD_I2C_START);
	aud_wr32(AUD_I2C6_BASE + SPRD_I2C_STATUS,
	    aud_rd32(AUD_I2C6_BASE + SPRD_I2C_STATUS) & ~(SPRD_I2C_INT | SPRD_I2C_RX_ACK));

	if (!done)
		return -1;
	if (st & SPRD_I2C_RX_ACK) /* 1 = NACK */
		return -2;
	return 0;
}

static int fs1588_write16(uint8_t reg, uint16_t val)
{
	uint8_t buf[3] = { reg, (uint8_t)(val >> 8), (uint8_t)(val & 0xffu) };
	return aud_i2c6_xfer(FS1588_I2C_ADDR, buf, 3, 0, 0, 1);
}

static int fs1588_read16(uint8_t reg, uint16_t *out)
{
	uint8_t rx[2] = { 0, 0 };
	int rc = aud_i2c6_xfer(FS1588_I2C_ADDR, &reg, 1, 0, 0, 0);
	if (rc != 0)
		return rc;
	rc = aud_i2c6_xfer(FS1588_I2C_ADDR, 0, 0, rx, 2, 1);
	if (rc != 0)
		return rc;
	*out = (uint16_t)(((uint16_t)rx[0] << 8) | rx[1]);
	return 0;
}

/* FourSemi FS1588 One-Wire-Control (OWC) 17-pulse wake into I2C mode (frsm_amp_owcmod_switch) */
static void fs1588_owc_wake(void)
{
	aud_gpio_out(FS1588_MOD_GPIO, 0);
	aud_udelay(350);
	aud_gpio_out(FS1588_MOD_GPIO, 1);
	aud_udelay(220);
	for (int i = 0; i < 17; i++) {
		aud_gpio_out(FS1588_MOD_GPIO, 0);
		aud_udelay(5);
		aud_gpio_out(FS1588_MOD_GPIO, 1);
		aud_udelay(5);
	}
	aud_udelay(1500);
}

/* ---- Audio engine state ---- */
static int aud_hw_online = 0;
static int aud_fs15_online = 0;
static int aud_pa_active = 0;
static int aud_agdsp_up = 0;
static uint64_t aud_last_tick = 0;
static uint64_t aud_idle_since = 0;
static uint64_t aud_frac_ticks = 0;

/* Send a 20-byte aud_smsg to AGDSP via 0x94380400 ring + mailbox@641c0000 target 5 */
static void agdsp_smsg_send(uint16_t cmd, uint16_t ch, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t p3)
{
	/* Write 20-byte entry into TX ring (64 entries @ 0x94380400, wrptr @ 0x94380e04) */
	dcache_clean_range(AGDSP_SHM_SMSG_PA + 0xa00u, 64u);
	uint32_t wr = aud_rd32(AGDSP_SHM_SMSG_PA + 0xa04u);
	uint64_t slot = AGDSP_SHM_SMSG_PA + (uint64_t)(wr & 63u) * 20ULL;
	*(volatile uint16_t *)(slot + 0u) = cmd;
	*(volatile uint16_t *)(slot + 2u) = ch;
	*(volatile uint32_t *)(slot + 4u) = p0;
	*(volatile uint32_t *)(slot + 8u) = p1;
	*(volatile uint32_t *)(slot + 12u) = p2;
	*(volatile uint32_t *)(slot + 16u) = p3;
	dcache_clean_range(slot & ~63ULL, 64u);
	aud_wr32(AGDSP_SHM_SMSG_PA + 0xa04u, wr + 1u);
	dcache_clean_range(AGDSP_SHM_SMSG_PA + 0xa00u, 64u);

	/* Kick mailbox@641c0000 target 5 with 64-bit word: lo = p0, hi = (cmd << 16) | ch
	 * Exact sprd_mbox_phy_send sequence (unisoc-mailbox.ko: NO +0x10/+0x18 writes!) */
	const uint32_t blk_bit  = 1u << AGDSP_MBOX_DST;
	const uint32_t busy_bit = 1u << (AGDSP_MBOX_DST + 16u);
	for (int i = 0; i < 2000; i++) {
		if ((aud_rd32(AGDSP_MBOX_INBOX + 0x14u) & busy_bit) == 0u &&
		    (aud_rd32(AGDSP_MBOX_INBOX + 0x24u) & blk_bit) == 0u)
			break;
		aud_udelay(5);
	}
	aud_wr32(AGDSP_MBOX_INBOX + 0x04u, p0);
	aud_wr32(AGDSP_MBOX_INBOX + 0x08u, ((uint32_t)cmd << 16) | (uint32_t)ch);
	aud_wr32(AGDSP_MBOX_INBOX + 0x00u, AGDSP_MBOX_DST);
	aud_wr32(AGDSP_MBOX_INBOX + 0x0cu, 1u);
}

static void agdsp_mbox_kick_raw(uint32_t lo, uint32_t hi)
{
	const uint32_t blk_bit  = 1u << AGDSP_MBOX_DST;
	const uint32_t busy_bit = 1u << (AGDSP_MBOX_DST + 16u);
	for (int i = 0; i < 2000; i++) {
		if ((aud_rd32(AGDSP_MBOX_INBOX + 0x14u) & busy_bit) == 0u &&
		    (aud_rd32(AGDSP_MBOX_INBOX + 0x24u) & blk_bit) == 0u)
			break;
		aud_udelay(5);
	}
	aud_wr32(AGDSP_MBOX_INBOX + 0x04u, lo);
	aud_wr32(AGDSP_MBOX_INBOX + 0x08u, hi);
	aud_wr32(AGDSP_MBOX_INBOX + 0x00u, AGDSP_MBOX_DST);
	aud_wr32(AGDSP_MBOX_INBOX + 0x0cu, 1u);
}

static void agdsp_mbox_drain_outbox(void)
{
	for (int i = 0; i < 32; i++) {
		uint32_t st = aud_rd32(AGDSP_MBOX_OUTBOX + 0x14u);
		uint32_t wr = (st >> 16) & 0xffu;
		uint32_t rd = (st >> 24) & 0xffu;
		if (wr == rd && (st & 4u) == 0u)
			break;
		(void)aud_rd32(AGDSP_MBOX_OUTBOX + 0x04u);
		(void)aud_rd32(AGDSP_MBOX_OUTBOX + 0x08u);
		(void)aud_rd32(AGDSP_MBOX_OUTBOX + 0x00u);
		aud_wr32(AGDSP_MBOX_OUTBOX + 0x0cu, 1u);
	}
	aud_wr32(AGDSP_MBOX_OUTBOX + 0x18u, 7u);
}

static int agdsp_send_cmd_wait(uint16_t cmd, uint16_t ch, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t p3)
{
	dcache_clean_range(AGDSP_SHM_SMSG_PA + 0xa00u, 64u);
	uint32_t rx_pre = aud_rd32(AGDSP_SHM_SMSG_PA + 0xa0cu);
	agdsp_smsg_send(cmd, ch, p0, p1, p2, p3);
	for (int i = 0; i < 1000; i++) {
		aud_udelay(100);
		dcache_clean_range(AGDSP_SHM_SMSG_PA + 0xa00u, 64u);
		uint32_t rx_now = aud_rd32(AGDSP_SHM_SMSG_PA + 0xa0cu);
		if (rx_now != rx_pre) {
			aud_wr32(AGDSP_SHM_SMSG_PA + 0xa08u, rx_now);
			dcache_clean_range(AGDSP_SHM_SMSG_PA + 0xa00u, 64u);
			agdsp_mbox_drain_outbox();
			return 0;
		}
	}
	return -1;
}

/* Start VBC NORMAL_AP01 48 kHz 16-bit stereo playback on DAC0 via AGDSP SIPC (cmd 4, 9, 6, 7) */
static uint32_t agdsp_vbc_start_playback(void)
{
	uint32_t ok = 0u;
	/* 1. dsp_startup (cmd=4, id=0 NORMAL_AP01, stream=0 PLAYBACK, 620 bytes at 0x94380000) */
	for (uint32_t o = 0; o < 0x280u; o += 4u)
		aud_wr32(AGDSP_SHM_CMD_PA + o, 0u);
	aud_wr32(AGDSP_SHM_CMD_PA + 0x20u, 0u);  /* id = VBC_DAI_ID_NORMAL_AP01 */
	aud_wr32(AGDSP_SHM_CMD_PA + 0x24u, 0u);  /* stream = PLAYBACK */
	aud_wr32(AGDSP_SHM_CMD_PA + 0x28u, 0u);  /* dac_id = VBC_DAC0 */
	aud_wr32(AGDSP_SHM_CMD_PA + 0x2cu, 0u);  /* adc_id = 0 */
	aud_wr32(AGDSP_SHM_CMD_PA + 0x244u, 1u); /* valid flag */
	*(volatile uint16_t *)(AGDSP_SHM_CMD_PA + 0x268u) = 1u;
	dcache_clean_range(AGDSP_SHM_CMD_PA, 0x280u);
	if (agdsp_send_cmd_wait(4u, 0u, 0u, 0u, (uint32_t)AGDSP_SHM_CMD_PA, 0u) == 0)
		ok |= 1u;

	/* 2. VBC DAC0 DG Set = 33, 33 (cmd=9, id=3, 16 bytes: {0, DAC0=0, 33, 33}) */
	aud_wr32(AGDSP_SHM_CMD_PA + 0u, 0u);
	aud_wr32(AGDSP_SHM_CMD_PA + 4u, 0u);
	aud_wr32(AGDSP_SHM_CMD_PA + 8u, 33u);
	aud_wr32(AGDSP_SHM_CMD_PA + 12u, 33u);
	dcache_clean_range(AGDSP_SHM_CMD_PA, 64u);
	if (agdsp_send_cmd_wait(9u, 0u, 3u, 0xffffffffu, (uint32_t)AGDSP_SHM_CMD_PA, 0u) == 0)
		ok |= 2u;

	/* 3. dsp_hw_params (cmd=6, id=0, stream=0, 52 bytes: ch=2, rate=48k(0), fmt=S16(0)) */
	for (uint32_t o = 0; o < 0x40u; o += 4u)
		aud_wr32(AGDSP_SHM_CMD_PA + o, 0u);
	aud_wr32(AGDSP_SHM_CMD_PA + 0x20u, 0u); /* id = 0 */
	aud_wr32(AGDSP_SHM_CMD_PA + 0x24u, 0u); /* stream = 0 */
	aud_wr32(AGDSP_SHM_CMD_PA + 0x28u, 2u); /* channels = 2 */
	aud_wr32(AGDSP_SHM_CMD_PA + 0x2cu, 0u); /* rate_idx = 0 (48000 Hz) */
	aud_wr32(AGDSP_SHM_CMD_PA + 0x30u, 0u); /* format = 0 (S16_LE) */
	dcache_clean_range(AGDSP_SHM_CMD_PA, 64u);
	if (agdsp_send_cmd_wait(6u, 0u, 0u, 0u, (uint32_t)AGDSP_SHM_CMD_PA, 0u) == 0)
		ok |= 4u;

	/* 4. dsp_trigger START (cmd=7, ch=0, id=0, stream=0, trigger=1, no-wait) */
	agdsp_smsg_send(7u, 0u, 0u, 0u, 1u, 0u);
	aud_udelay(5000);
	agdsp_mbox_drain_outbox();
	ok |= 8u;
	return ok;
}

/* Dump VBC DSP registers (0x0dcc..0x0f98) via AGDSP SIPC cmd=10 type=4 into 0x94383a10 */
static int agdsp_vbc_dump_regs(uint32_t *out_e7c, uint32_t *out_f28, uint32_t *out_f90)
{
	aud_wr32(AGDSP_SHM_CMD_PA + 0u, 0xffffffffu);
	aud_wr32(AGDSP_SHM_CMD_PA + 4u, 4u);          /* block type 4 = reg dump */
	aud_wr32(AGDSP_SHM_CMD_PA + 8u, 0x94383a10u); /* shmaddr-reg-dump */
	aud_wr32(AGDSP_SHM_CMD_PA + 12u, 0x400u);
	dcache_clean_range(AGDSP_SHM_CMD_PA, 64u);
	if (agdsp_send_cmd_wait(10u, 0u, 0xffffffffu, 0xffffffffu, (uint32_t)AGDSP_SHM_CMD_PA, 0u) != 0)
		return -1;
	dcache_clean_range(0x94383a00ULL, 0x440u);
	if (out_e7c) *out_e7c = aud_rd32(0x94383a10ULL + (0x0e7cu - 0x0dccu));
	if (out_f28) *out_f28 = aud_rd32(0x94383a10ULL + (0x0f28u - 0x0dccu));
	if (out_f90) *out_f90 = aud_rd32(0x94383a10ULL + (0x0f90u - 0x0dccu));
	return 0;
}

static int agdsp_vbc_reg_read(uint32_t off, uint32_t *out)
{
	aud_wr32(AGDSP_SHM_CMD_PA + 0u, 0x01700000u + off);
	aud_wr32(AGDSP_SHM_CMD_PA + 4u, 0xffffffffu);
	aud_wr32(AGDSP_SHM_CMD_PA + 8u, 0xffffffffu);
	dcache_clean_range(AGDSP_SHM_CMD_PA, 64u);
	if (agdsp_send_cmd_wait(8u, 0u, 0u, 0xffffffffu, (uint32_t)AGDSP_SHM_CMD_PA, 0u) != 0)
		return -1;
	dcache_clean_range(AGDSP_SHM_CMD_PA, 64u);
	if (out)
		*out = aud_rd32(AGDSP_SHM_CMD_PA + 8u);
	return 0;
}

static int agdsp_vbc_reg_write(uint32_t off, uint32_t val, uint32_t mask)
{
	aud_wr32(AGDSP_SHM_CMD_PA + 0u, 0x01700000u + off);
	aud_wr32(AGDSP_SHM_CMD_PA + 4u, mask);
	aud_wr32(AGDSP_SHM_CMD_PA + 8u, val);
	dcache_clean_range(AGDSP_SHM_CMD_PA, 64u);
	return agdsp_send_cmd_wait(9u, 0u, 0u, 0xffffffffu, (uint32_t)AGDSP_SHM_CMD_PA, 0u);
}

/* Wake U-Boot-started AGDSP NON-DESTRUCTIVELY (never reset/stop/wipe!) and verify SIPC */
static int sprd_agdsp_boot(void)
{
	/* 1. Enable mailbox + aon_iis + audcp_intc clocks + G3_PLL audio_gate + AP access to AUDCP */
	aud_wr32(AUD_AON_APB_BASE + 0x1004u, (1u << 2) | (1u << 19)); /* mbox_eb | aon_iis_eb */
	aud_wr32(AUD_AON_APB_BASE + 0x1008u, (1u << 17));             /* audcp_intc_eb */
	aud_wr32(AUD_G3_PLL_BASE  + 0x1024u, (1u << 1));              /* audio_gate */
	aud_wr32(AUD_AON_APB_BASE + 0x014cu, aud_rd32(AUD_AON_APB_BASE + 0x014cu) | 0x00000021u);

	/* 2. Exact sprd_mbox_phy_startup */
	aud_wr32(AGDSP_MBOX_OUTBOX + 0x10u, 0u);
	aud_wr32(AGDSP_MBOX_INBOX  + 0x1cu, (aud_rd32(AGDSP_MBOX_INBOX  + 0x1cu) & ~7u) | 4u);
	aud_wr32(AGDSP_MBOX_OUTBOX + 0x1cu,  aud_rd32(AGDSP_MBOX_OUTBOX + 0x1cu) & ~1u);
	agdsp_mbox_drain_outbox();

	/* 3. Exact sprd_agdsp_pw_on: clear sleep_ctrl (0x850 bit 3) + kick mailbox 0x64 to target 5 */
	aud_wr32(AUD_PMU_APB_BASE + 0x0850u, aud_rd32(AUD_PMU_APB_BASE + 0x0850u) & ~0x00000008u);
	agdsp_mbox_kick_raw(0x64u, 0u);

	uint32_t pmu544 = 0xffffffffu, slp860 = 0u;
	for (int i = 0; i < 200; i++) {
		aud_udelay(1000);
		pmu544 = aud_rd32(AUD_PMU_APB_BASE + 0x0544u);
		slp860 = aud_rd32(AUD_PMU_APB_BASE + 0x0860u);
		if ((pmu544 & 0x001f1f00u) == 0u && (slp860 & 0xf000u) == 0x6000u)
			break;
	}
	aud_udelay(5000);
	/* Consume any pending initial boot-ready msg from AGDSP */
	dcache_clean_range(AGDSP_SHM_SMSG_PA + 0xa00u, 64u);
	uint32_t rx0 = aud_rd32(AGDSP_SHM_SMSG_PA + 0xa0cu);
	aud_wr32(AGDSP_SHM_SMSG_PA + 0xa08u, rx0);
	dcache_clean_range(AGDSP_SHM_SMSG_PA + 0xa00u, 64u);
	agdsp_mbox_drain_outbox();

	/* 4. Verify live SIPC with dsp_vbc_reg_read(0x0f28) */
	uint32_t f28_pre = 0xdeadbeefu;
	int rc = agdsp_vbc_reg_read(0x0f28u, &f28_pre);
	dbg_puts("AGDSP: up="); dbg_dec(rc == 0 ? 1u : 0u);
	dbg_puts(" pmu544="); dbg_hex(pmu544, 8);
	dbg_puts(" slp860="); dbg_hex(slp860, 8);
	dbg_puts(" f28_pre="); dbg_hex(f28_pre, 8);
	dbg_puts("\n");
	aud_agdsp_up = (rc == 0) ? 1 : 0;
	return aud_agdsp_up;
}

static void sprd_agdsp_stop(void)
{
	aud_wr32(AUD_PMU_APB_BASE + 0x0b88u, aud_rd32(AUD_PMU_APB_BASE + 0x0b88u) | 0x00400000u); /* corereset=1 */
	aud_wr32(AUD_PMU_APB_BASE + 0x0b98u, aud_rd32(AUD_PMU_APB_BASE + 0x0b98u) | 0x00400000u); /* sysreset=1 */
	aud_agdsp_up = 0;
}

static void fs1588_set_active(int on)
{
	volatile struct loader_audio *la = (volatile struct loader_audio *)AUDIO_SHARED_PA;
	if (!aud_fs15_online)
		return;
	if (on && !aud_pa_active) {
		fs1588_write16(0x10u, 0x0000u); /* power up */
		aud_udelay(2000);
		fs1588_write16(0x11u, 0x00c0u); /* unmute / enable output */
		aud_pa_active = 1;
		la->pa_on = 1;
	} else if (!on && aud_pa_active) {
		fs1588_write16(0x11u, 0x0000u); /* mute */
		aud_udelay(2000);
		fs1588_write16(0x10u, 0x0001u); /* power down */
		aud_pa_active = 0;
		la->pa_on = 0;
	}
}

/* Exact VBC v4 DSP-side register table captured live during 48 kHz speaker playback */
static const struct { uint16_t off; uint32_t val; } vbc_dsp_init_tbl[] = {
	{ 0x0de4u, 0x10001000u }, { 0x0de8u, 0x10001000u },
	{ 0x0df0u, 0x00000400u }, { 0x0df8u, 0x00000004u },
	{ 0x0e60u, 0x00000036u }, { 0x0e6cu, 0x00000076u },
	{ 0x0e7cu, 0x00140402u }, { 0x0e80u, 0x00140402u },
	{ 0x0e84u, 0x00140000u }, { 0x0e88u, 0x00140000u },
	{ 0x0e8cu, 0x00140000u }, { 0x0e90u, 0x00140000u },
	{ 0x0e94u, 0x00001400u }, { 0x0e98u, 0x00001400u },
	{ 0x0e9cu, 0x00023181u }, { 0x0ea0u, 0x00023181u },
	{ 0x0ea4u, 0x00140000u }, { 0x0ea8u, 0x00000200u },
	{ 0x0eb4u, 0x00000107u },
	{ 0x0ebcu, 0x0c400000u }, { 0x0ec0u, 0x14880000u }, { 0x0ec4u, 0x00500000u },
	{ 0x0eccu, 0x00000688u }, { 0x0ed0u, 0x24002400u }, { 0x0ed4u, 0x24002400u }, { 0x0ed8u, 0x00000043u },
	{ 0x0edcu, 0x18000000u }, { 0x0ee0u, 0x18000000u }, { 0x0ee4u, 0x1fe00000u }, { 0x0ee8u, 0x00000077u },
	{ 0x0eecu, 0x00f000f0u }, { 0x0ef0u, 0x00500050u }, { 0x0ef4u, 0x00f000f0u }, { 0x0ef8u, 0x00f000f0u },
	{ 0x0efcu, 0x00f000f0u }, { 0x0f00u, 0x00f000f0u }, { 0x0f04u, 0x00f000f0u }, { 0x0f08u, 0x00f000f0u },
	{ 0x0f24u, 0x0000000fu }, { 0x0f28u, 0x010125feu },
	{ 0x0f30u, 0x00000008u }, { 0x0f38u, 0x00006c06u },
	{ 0x0f3cu, 0x00000080u }, { 0x0f40u, 0x00000200u },
	{ 0x0f44u, 0x00140201u }, { 0x0f48u, 0x00140201u },
	{ 0x0f78u, 0x10001000u }, { 0x0f7cu, 0x10001000u },
	{ 0x0f80u, 0x000000fcu }, { 0x0f84u, 0x4a4a4a4au }, { 0x0f88u, 0x00860086u },
	{ 0x0f90u, 0xbca00000u }, { 0x0f94u, 0x00000010u }, { 0x0f98u, 0x00000002u },
};

/* Exact FS1588 MUSIC preset register init (verified from /sys/bus/i2c/devices/6-0034/dump) */
static const struct { uint8_t reg; uint16_t val; } fs1588_init_tbl[] = {
	{ 0x1fu, 0x5a5au }, /* unlock */
	{ 0x18u, 0x000eu },
	{ 0x22u, 0x0200u },
	{ 0x23u, 0x0032u },
	{ 0x27u, 0x0080u },
	{ 0x28u, 0x0011u },
	{ 0x3eu, 0x8580u },
	{ 0x3fu, 0x1200u },
	{ 0x58u, 0x8250u },
	{ 0x59u, 0x884fu },
	{ 0x5au, 0x80cdu },
	{ 0x5bu, 0x2108u },
	{ 0x21u, 0x8513u },
	{ 0x11u, 0x0000u }, /* stay muted until audio starts */
	{ 0x10u, 0x0001u }, /* stay powered down until audio starts */
};

/* Quarter-wave 16-entry sine table for gentle 523 Hz startup self-test chime (0..4096) */
static const int16_t aud_sin_q[16] = {
	0, 401, 799, 1189, 1567, 1931, 2276, 2598,
	2896, 3166, 3406, 3612, 3784, 3920, 4017, 4076
};

static int16_t aud_sin64(uint32_t ph)
{
	uint32_t idx = ph & 63u;
	int16_t v;
	if (idx < 16u)      v = aud_sin_q[idx];
	else if (idx < 32u) v = (idx == 16u) ? 4096 : aud_sin_q[32u - idx];
	else if (idx < 48u) v = -aud_sin_q[idx - 32u];
	else                v = (idx == 48u) ? -4096 : -aud_sin_q[64u - idx];
	return v;
}

static void sprd_audio_init(void)
{
	volatile struct loader_audio *la = (volatile struct loader_audio *)AUDIO_SHARED_PA;
	/* Zero header + producer + consumer cachelines (192 bytes) and publish magic */
	for (uint32_t i = 0; i < 48u; i++)
		((volatile uint32_t *)AUDIO_SHARED_PA)[i] = 0u;
	la->version = LOADER_AUDIO_VERSION;
	la->ring_frames = AUDIO_RING_FRAMES;
	la->vol_q15 = 32768u;
	__asm__ volatile("dmb ishst" ::: "memory");
	la->magic = LOADER_AUDIO_MAGIC;
	dcache_clean_range(AUDIO_SHARED_PA, 192);

	/* 1. Wake U-Boot's already-running AGDSP non-destructively (gives us full VBC DSP register access!) */
	sprd_agdsp_boot();
	if (!aud_agdsp_up) {
		aud_wr32(AUD_PMU_APB_BASE + 0x0818u, aud_rd32(AUD_PMU_APB_BASE + 0x0818u) & ~0x00000008u);
		aud_wr32(AUD_PMU_APB_BASE + 0x0850u, aud_rd32(AUD_PMU_APB_BASE + 0x0850u) & ~0x00000008u);
		aud_wr32(AUD_PMU_APB_BASE + 0x03d0u, aud_rd32(AUD_PMU_APB_BASE + 0x03d0u) & ~0x03000000u);
		aud_wr32(AUD_PMU_APB_BASE + 0x0b98u, aud_rd32(AUD_PMU_APB_BASE + 0x0b98u) & ~0x00400000u);
	}

	uint32_t pmu544 = 0xffffffffu;
	for (int i = 0; i < 500; i++) {
		pmu544 = aud_rd32(AUD_PMU_APB_BASE + 0x0544u);
		if ((pmu544 & 0x00001f00u) == 0u)
			break;
		aud_udelay(100);
	}

	/* Enable G3_PLL audio_gate (0x64580024 bit 1) + AP access to AUDCP bus (AON_APB + 0x014c bits 0 & 5) + aon_iis_eb */
	uint32_t g3_pre = aud_rd32(AUD_G3_PLL_BASE + 0x0024u);
	aud_wr32(AUD_G3_PLL_BASE + 0x1024u, (1u << 1));
	uint32_t g3_post = aud_rd32(AUD_G3_PLL_BASE + 0x0024u);
	aud_wr32(AUD_AON_APB_BASE + 0x014cu, aud_rd32(AUD_AON_APB_BASE + 0x014cu) | 0x00000021u);
	aud_wr32(AUD_AON_APB_BASE + 0x1004u, (1u << 19)); /* aon_iis_eb */
	aud_udelay(200);

	dbg_puts("AUDIO: pmu544=");
	dbg_hex(pmu544, 8);
	dbg_puts(" g3=");
	dbg_hex(g3_pre, 4);
	dbg_puts("->");
	dbg_hex(g3_post, 4);
	if ((pmu544 & 0x00001f00u) != 0u) {
		dbg_puts(" AUDCP_PWR_FAIL\n");
		return;
	}

	/* 2. Enable AGCP_AHB clocks: IIS0(0), SRC48K(10), VBCIFD(13), VBC(14), AUD(19), AUDIF(20), VBC_24M(21)
	 *    and audcpapb-gate (0x5600d000) + clear any stuck AUDCP_AHB soft-reset bits */
	uint32_t ahb_rst_pre = aud_rd32(AUD_AGCP_AHB_BASE + 0x0008u);
	if (ahb_rst_pre != 0u) {
		aud_wr32(AUD_AGCP_AHB_BASE + 0x2008u, ahb_rst_pre);
		aud_udelay(50);
	}
	uint32_t ahb_eb = (1u << 0) | (1u << 10) | (1u << 13) | (1u << 14) |
	                  (1u << 19) | (1u << 20) | (1u << 21);
	aud_wr32(AUD_AGCP_AHB_BASE + 0x1000u, ahb_eb);
	uint32_t apb_pre = aud_rd32(0x5600d000ULL);
	aud_wr32(0x5600d000ULL, apb_pre | 0x0000003fu);
	aud_udelay(100);
	uint32_t ahb0 = aud_rd32(AUD_AGCP_AHB_BASE + 0x0000u);
	uint32_t apb_post = aud_rd32(0x5600d000ULL);
	dbg_puts(" ahb0=");
	dbg_hex(ahb0, 8);
	dbg_puts(" apb=");
	dbg_hex(apb_pre, 4);
	dbg_puts("->");
	dbg_hex(apb_post, 4);
	dbg_puts(" rst=");
	dbg_hex(ahb_rst_pre, 8);

	/* 3. Power & clock SC2730 PMIC audio subsystem FIRST (exact analog_power_event sequence from sc2730.ko):
	 *    ADI 0x1808 bit 4  = AUD_EN (MODULE_EN0)
	 *    ADI 0x180c 0x0083 = CLK_AUD_IF_6P5M_EN | CLK_AUD_SCLK_EN | CLK_AUD_IF_EN (ARM_CLK_EN0)
	 *    ADI 0x1b94 0x0002 = XTL/26M audio clock gate
	 *    ADI 0x1b78 0x0100 = 26M audio clock enable
	 *    Without these PMIC clocks, SC2730 produces 0 Hz IIS BCLK/LRCLK and VBC FIFO stalls! */
	uint16_t pmic_en0 = 0, pmic_clk0 = 0, pmic_1b94 = 0, pmic_1b78 = 0, ana0_pre = 0;
	if (adi_online) {
		adi_read16(0x1808u, &pmic_en0);
		adi_write16(0x1808u, (uint16_t)(pmic_en0 | 0x0010u));
		adi_read16(0x180cu, &pmic_clk0);
		adi_write16(0x180cu, (uint16_t)(pmic_clk0 | 0x0083u));
		adi_read16(0x1b94u, &pmic_1b94);
		adi_write16(0x1b94u, (uint16_t)(pmic_1b94 | 0x0002u));
		adi_read16(0x1b78u, &pmic_1b78);
		adi_write16(0x1b78u, (uint16_t)(pmic_1b78 | 0x0100u));
		aud_udelay(300);
		adi_read16(0x180cu, &pmic_clk0);
		adi_read16(SC2730_ANA_ADI_BASE + 0x0000u, &ana0_pre);

		/* AUDIF reset pulse + enable (exact analog_power_event sequence: 0x2100/0x2104/0x2140/0x2110) */
		adi_write16(SC2730_AUDIF_ADI_BASE + 0x0000u, 0x0002u);
		adi_write16(SC2730_AUDIF_ADI_BASE + 0x0004u, 0x0006u);
		aud_udelay(30);
		adi_write16(SC2730_AUDIF_ADI_BASE + 0x0004u, 0x0000u);
		uint16_t audif40 = 0;
		adi_read16(SC2730_AUDIF_ADI_BASE + 0x0040u, &audif40);
		adi_write16(SC2730_AUDIF_ADI_BASE + 0x0040u, (uint16_t)(audif40 & ~0x0010u));
		adi_write16(SC2730_AUDIF_ADI_BASE + 0x0008u, 0x0016u);
		adi_write16(SC2730_AUDIF_ADI_BASE + 0x000cu, 0x0306u);
		adi_write16(SC2730_AUDIF_ADI_BASE + 0x0010u, 0x0100u);
		adi_write16(SC2730_AUDIF_ADI_BASE + 0x0014u, 0x1388u);
		adi_write16(SC2730_AUDIF_ADI_BASE + 0x0018u, 0x900fu);

		/* Analog power, bias, DAC/SPK gain & clock sequence (exact live audible Android values) */
		adi_write16(SC2730_ANA_ADI_BASE + 0x0000u, 0x2230u); /* BG/VB/CLK */
		adi_write16(SC2730_ANA_ADI_BASE + 0x0008u, 0x180eu);
		adi_write16(SC2730_ANA_ADI_BASE + 0x000cu, 0x0010u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0010u, 0x0410u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0014u, 0x2490u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0018u, 0x005au);
		adi_write16(SC2730_ANA_ADI_BASE + 0x001cu, 0x0701u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0020u, 0x0010u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0024u, 0x0002u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0028u, 0x1236u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x002cu, 0x0488u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0060u, 0x0004u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x006cu, 0x0011u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0070u, 0x0008u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0100u, 0x0707u);
		aud_udelay(500);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0068u, 0xb904u); /* DCL */
		adi_write16(SC2730_ANA_ADI_BASE + 0x0194u, 0x0040u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x01acu, 0xa322u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x01b0u, 0x019fu);
		aud_udelay(500);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0080u, 0x050fu);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0088u, 0x01e0u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0090u, 0x0fffu);
		adi_write16(SC2730_ANA_ADI_BASE + 0x0094u, 0x005cu); /* SPKL Gain = 12 (audible!) */
		adi_write16(SC2730_ANA_ADI_BASE + 0x00a0u, 0x5650u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x00a4u, 0x0521u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x00a8u, 0x003cu);
		adi_write16(SC2730_ANA_ADI_BASE + 0x00b0u, 0x0025u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x00b4u, 0x8e01u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x00bcu, 0x1383u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x00c0u, 0x002au);
		adi_write16(SC2730_ANA_ADI_BASE + 0x00c4u, 0x8010u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x00c8u, 0x0001u);
		adi_write16(SC2730_ANA_ADI_BASE + 0x008cu, 0x000du); /* DACL + DACR on */
		adi_write16(SC2730_ANA_ADI_BASE + 0x0098u, 0x0010u); /* SPKL Mixer DACLSPKL Switch */
		adi_write16(SC2730_ANA_ADI_BASE + 0x00acu, 0x0040u); /* SPKL PA enable */
		adi_write16(SC2730_ANA_ADI_BASE + 0x00b8u, 0x4200u); /* SPKL driver */
	}

	/* 4. Configure SC2730 Digital Codec (0x56750000) for 48 kHz DAC (exact live audible snapshot) */
	aud_wr32(AUD_CODEC_DIG_BASE + 0x0084u, 0x00003303u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x0088u, 0x00000000u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x008cu, 0x00000001u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x0014u, 0x00000008u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x001cu, 0x00000120u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x002cu, 0x00000003u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x0034u, 0x00000018u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x0000u, 0x00000005u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x0008u, 0x00000782u); /* DAC LRCLK invert */
	aud_wr32(AUD_CODEC_DIG_BASE + 0x000cu, 0x000003f1u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x0010u, 0x00000000u); /* unmute SDM */
	aud_wr32(AUD_CODEC_DIG_BASE + 0x0038u, 0x00009999u); /* 48 kHz DASYNC */
	aud_wr32(AUD_CODEC_DIG_BASE + 0x003cu, 0x00000001u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x0040u, 0x00000001u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x0044u, 0x00000200u);
	aud_wr32(AUD_CODEC_DIG_BASE + 0x0048u, 0x00000089u);

	/* 5. Route AGCP IIS0 to audio top (0x5600003c = 0) & start VBC v4 via AGDSP SIPC (cmd 4/9/6/7) */
	aud_wr32(AUD_AGCP_AHB_BASE + 0x003cu, 0x00000000u);
	aud_wr32(AUD_VBC_BASE + 0x002cu, 0x00000000u); /* disable FIFOs while configuring */
	aud_wr32(AUD_VBC_BASE + 0x0050u, 0x00000000u); /* DMA off (CPU 7 feeds FIFO) */
	uint32_t sipc_ok = 0u;
	if (aud_agdsp_up) {
		sipc_ok = agdsp_vbc_start_playback();
	} else {
		for (uint32_t i = 0; i < (uint32_t)(sizeof(vbc_dsp_init_tbl) / sizeof(vbc_dsp_init_tbl[0])); i++)
			aud_wr32(AUD_VBC_DSP_BASE + vbc_dsp_init_tbl[i].off, vbc_dsp_init_tbl[i].val);
	}

	aud_wr32(AUD_VBC_BASE + 0x0020u, 0x00f00650u); /* VBC_DAT_L16 + watermarks */
	aud_wr32(AUD_VBC_BASE + 0x0024u, 0x00f000f0u);
	aud_wr32(AUD_VBC_BASE + 0x0028u, 0x00000000u); /* SRC48K rate = 48 kHz (ap_hw_params) */
	aud_wr32(AUD_VBC_BASE + 0x0044u, 0x00000004u);
	aud_wr32(AUD_VBC_BASE + 0x0048u, 0x00000010u);
	aud_wr32(AUD_VBC_BASE + 0x0054u, 0x00400040u);
	aud_wr32(AUD_VBC_BASE + 0x0058u, 0x00400040u);

	/* Clear DAC0 FIFO, pre-fill 64 silent frames, enable DAC0 L+R FIFO (0x0300 = exact live Android 48 kHz!) */
	aud_wr32(AUD_VBC_BASE + 0x0030u, 0x00000003u);
	aud_udelay(20);
	aud_wr32(AUD_VBC_BASE + 0x0030u, 0x00000000u);
	for (int i = 0; i < 64; i++) {
		aud_wr32(AUD_VBC_BASE + 0x0000u, 0u);
		aud_wr32(AUD_VBC_BASE + 0x0004u, 0u);
	}
	aud_wr32(AUD_VBC_BASE + 0x002cu, 0x00000300u); /* enable DAC0 L+R FIFO */

	uint32_t sts0 = aud_rd32(AUD_VBC_BASE + 0x0034u);
	uint32_t d48_0 = aud_rd32(AUD_CODEC_DIG_BASE + 0x0048u);
	uint32_t vbc_e7c = 0, vbc_f28 = 0, vbc_f90 = 0;
	if (aud_agdsp_up)
		agdsp_vbc_dump_regs(&vbc_e7c, &vbc_f28, &vbc_f90);
	else
		vbc_f28 = aud_rd32(AUD_VBC_DSP_BASE + 0x0f28u);
	aud_udelay(2000);
	uint32_t sts1 = aud_rd32(AUD_VBC_BASE + 0x0034u);
	uint32_t d48_1 = aud_rd32(AUD_CODEC_DIG_BASE + 0x0048u);

	la->vbc_probe = vbc_f28;
	la->fifo_sts_l = sts1;
	la->aud_dbg = ((d48_1 & 0xffffu) << 16) | (sipc_ok & 0xffffu);

	dbg_puts(" sipc=");
	dbg_hex(sipc_ok, 2);
	dbg_puts(" dsp=");
	dbg_hex(vbc_e7c, 8); dbg_puts("/"); dbg_hex(vbc_f28, 8); dbg_puts("/"); dbg_hex(vbc_f90, 8);
	dbg_puts(" clk0=");
	dbg_hex(pmic_clk0, 4);
	dbg_puts(" f28=");
	dbg_hex(vbc_f28, 8);
	dbg_puts(" d48=");
	dbg_hex(d48_0, 4);
	dbg_puts("->");
	dbg_hex(d48_1, 4);
	dbg_puts(" sts=");
	dbg_hex(sts0, 4);
	dbg_puts("->");
	dbg_hex(sts1, 4);
	dbg_puts(" ana0=");
	dbg_hex(ana0_pre, 4);

	/* 6. Init I2C6 + wake FS1588 Smart PA @ 0x34 */
	aud_i2c6_init();
	fs1588_owc_wake();
	uint16_t id02 = 0, id0f = 0;
	int r0 = fs1588_read16(0x02u, &id02);
	int r1 = fs1588_read16(0x0fu, &id0f);
	dbg_puts(" fs15=");
	if (r0 == 0 && r1 == 0) {
		dbg_hex(id02, 4);
		dbg_puts("/");
		dbg_hex(id0f, 4);
		la->fs15_id = ((uint32_t)id02 << 16) | id0f;
		for (uint32_t i = 0; i < (uint32_t)(sizeof(fs1588_init_tbl) / sizeof(fs1588_init_tbl[0])); i++)
			fs1588_write16(fs1588_init_tbl[i].reg, fs1588_init_tbl[i].val);
		aud_fs15_online = 1;
	} else {
		dbg_puts("ERR(");
		dbg_dec((uint64_t)(uint32_t)(-r0));
		dbg_puts(")");
	}

	aud_hw_online = 1;
	la->hw_ready = 1;
	dcache_clean_range(AUDIO_SHARED_PA, 192);
	aud_last_tick = dbg_ticks();
	aud_idle_since = aud_last_tick;
	aud_frac_ticks = 0;

	/* Audible 180 ms 523 Hz self-test chime if FS1588 responded (verifies full path on boot!) */
	if (aud_fs15_online) {
		fs1588_set_active(1);
		uint64_t t_prev = dbg_ticks();
		uint64_t freq = dbg_freq();
		uint64_t acc = 0;
		uint32_t ph = 0;
		for (uint32_t sent = 0; sent < 8640u; ) { /* 180 ms @ 48 kHz */
			uint64_t now = dbg_ticks();
			uint64_t dt = now - t_prev;
			t_prev = now;
			acc += dt * 48000ULL;
			uint32_t n = (uint32_t)(acc / freq);
			acc %= freq;
			if (n > 64u) n = 64u;
			for (uint32_t k = 0; k < n && sent < 8640u; k++, sent++) {
				int16_t s = (int16_t)((int32_t)aud_sin64(ph >> 16) * 3);
				ph += 45753u; /* ~523 Hz (64 * 523 / 48000 * 65536) */
				uint32_t u = (uint32_t)(uint16_t)s;
				aud_wr32(AUD_VBC_BASE + 0x0000u, u);
				aud_wr32(AUD_VBC_BASE + 0x0004u, u);
			}
			__asm__ volatile("yield");
		}
		uint32_t e7c_mid = aud_rd32(AUD_VBC_DSP_BASE + 0x0e7cu);
		uint32_t f90_mid = aud_rd32(AUD_VBC_DSP_BASE + 0x0f90u);
		la->aud_dbg = ((aud_rd32(AUD_CODEC_DIG_BASE + 0x0000u) & 0xffffu) << 16) | (e7c_mid & 0xffffu);
		dbg_puts(" mid=");
		dbg_hex(e7c_mid, 8);
		dbg_puts("/");
		dbg_hex(f90_mid, 8);
		for (int i = 0; i < 64; i++) {
			aud_wr32(AUD_VBC_BASE + 0x0000u, 0u);
			aud_wr32(AUD_VBC_BASE + 0x0004u, 0u);
		}
		aud_udelay(3000);
		fs1588_set_active(0);
		dbg_puts(" CHIME_OK");
	}
	dcache_clean_range(AUDIO_SHARED_PA, 192);
	dbg_puts("\n");
}

/* Verbose bare-metal audio hardware register dump (used by HAKIOS_BOOT_ONCE:audtest) */
static void sprd_audio_diag_dump(void)
{
	dbg_puts("=== AUDIO_DIAG ===\n");
	dbg_puts("AON14C="); dbg_hex(aud_rd32(AUD_AON_APB_BASE + 0x014cu), 8);
	dbg_puts(" AHB0=");  dbg_hex(aud_rd32(AUD_AGCP_AHB_BASE + 0x0000u), 8);
	dbg_puts(" AHB10="); dbg_hex(aud_rd32(AUD_AGCP_AHB_BASE + 0x0010u), 8);
	dbg_puts(" AHB14="); dbg_hex(aud_rd32(AUD_AGCP_AHB_BASE + 0x0014u), 8);
	dbg_puts(" AHB20="); dbg_hex(aud_rd32(AUD_AGCP_AHB_BASE + 0x0020u), 8);
	dbg_puts(" AHB30="); dbg_hex(aud_rd32(AUD_AGCP_AHB_BASE + 0x0030u), 8);
	dbg_puts(" AHB3C="); dbg_hex(aud_rd32(AUD_AGCP_AHB_BASE + 0x003cu), 8);
	dbg_puts(" AHB40="); dbg_hex(aud_rd32(AUD_AGCP_AHB_BASE + 0x0040u), 8);
	dbg_puts("\n");

	if (adi_online) {
		uint16_t v = 0;
		static const uint16_t adi_regs[] = {
			0x1808u, 0x180cu, 0x1810u, 0x1b78u, 0x1b94u,
			0x0100u, 0x0104u, 0x0108u, 0x010cu, 0x0110u, 0x0118u, 0x0140u,
			0x1000u, 0x1068u, 0x108cu, 0x1094u, 0x1098u, 0x10acu, 0x10b8u
		};
		dbg_puts("ADI:");
		for (uint32_t i = 0; i < (uint32_t)(sizeof(adi_regs) / sizeof(adi_regs[0])); i++) {
			adi_read16(adi_regs[i], &v);
			dbg_puts(" "); dbg_hex(adi_regs[i], 4); dbg_puts("="); dbg_hex(v, 4);
		}
		dbg_puts("\n");
	}

	dbg_puts("DIG:");
	static const uint16_t dig_regs[] = { 0x0000u, 0x0008u, 0x000cu, 0x0010u, 0x0014u, 0x0038u, 0x0044u, 0x0048u, 0x0084u, 0x008cu };
	for (uint32_t i = 0; i < (uint32_t)(sizeof(dig_regs) / sizeof(dig_regs[0])); i++) {
		dbg_puts(" "); dbg_hex(dig_regs[i], 2); dbg_puts("="); dbg_hex(aud_rd32(AUD_CODEC_DIG_BASE + dig_regs[i]), 4);
	}
	aud_udelay(5000);
	dbg_puts(" d48_5ms="); dbg_hex(aud_rd32(AUD_CODEC_DIG_BASE + 0x0048u), 4);
	dbg_puts("\n");

	dbg_puts("VBC_AP: 20="); dbg_hex(aud_rd32(AUD_VBC_BASE + 0x0020u), 8);
	dbg_puts(" 28="); dbg_hex(aud_rd32(AUD_VBC_BASE + 0x0028u), 8);
	dbg_puts(" 2c="); dbg_hex(aud_rd32(AUD_VBC_BASE + 0x002cu), 8);
	dbg_puts(" 34="); dbg_hex(aud_rd32(AUD_VBC_BASE + 0x0034u), 8);
	dbg_puts(" 38="); dbg_hex(aud_rd32(AUD_VBC_BASE + 0x0038u), 8);
	dbg_puts(" 50="); dbg_hex(aud_rd32(AUD_VBC_BASE + 0x0050u), 8);
	dbg_puts("\n");

	/* Compare EVERY vbc_dsp_init_tbl entry against hardware readback */
	dbg_puts("VBC_DSP_DIFF:");
	int diffs = 0, matches = 0;
	for (uint32_t i = 0; i < (uint32_t)(sizeof(vbc_dsp_init_tbl) / sizeof(vbc_dsp_init_tbl[0])); i++) {
		uint32_t got = aud_rd32(AUD_VBC_DSP_BASE + vbc_dsp_init_tbl[i].off);
		if (got == vbc_dsp_init_tbl[i].val) {
			matches++;
		} else {
			if (diffs < 18) {
				dbg_puts(" "); dbg_hex(vbc_dsp_init_tbl[i].off, 3);
				dbg_puts(":"); dbg_hex(got, 8);
			}
			diffs++;
		}
	}
	dbg_puts(" (ok="); dbg_dec((uint64_t)matches);
	dbg_puts(" diff="); dbg_dec((uint64_t)diffs);
	dbg_puts(")\n");

	if (aud_fs15_online) {
		fs1588_set_active(1);
		aud_udelay(5000);
		dbg_puts("FS15_ON:");
		static const uint8_t fregs[] = { 0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x0fu, 0x10u, 0x11u };
		for (uint32_t i = 0; i < (uint32_t)(sizeof(fregs) / sizeof(fregs[0])); i++) {
			uint16_t fv = 0;
			fs1588_read16(fregs[i], &fv);
			dbg_puts(" "); dbg_hex(fregs[i], 2); dbg_puts("="); dbg_hex(fv, 4);
		}
		dbg_puts("\n");
		fs1588_set_active(0);
	}
	dbg_puts("=== END_AUDIO_DIAG ===\n");
}

/* Called frequently from CPU 7's bare-metal watcher loop */
static void sprd_audio_poll(void)
{
	if (!aud_hw_online)
		return;

	uint64_t now = dbg_ticks();
	uint64_t freq = dbg_freq();
	uint64_t dt = now - aud_last_tick;
	if (dt < (freq / 4000ULL)) /* run at most ~4 kHz (~12 frames/batch) */
		return;
	aud_last_tick = now;

	volatile struct loader_audio *la = (volatile struct loader_audio *)AUDIO_SHARED_PA;
	dcache_clean_range(AUDIO_SHARED_PA + 64ULL, 64); /* invalidate producer cacheline */
	uint32_t widx = la->write_idx;
	uint32_t muted = la->muted;
	uint32_t ridx = la->read_idx;
	uint32_t avail = widx - ridx;
	if (avail > AUDIO_RING_FRAMES) {
		/* Producer lapped us: jump to latest 1024 frames */
		ridx = widx - 1024u;
		avail = 1024u;
		la->underruns++;
	}

	/* Compute exact number of 48 kHz frames elapsed since last poll */
	if (dt > (freq / 50ULL)) {
		/* >20 ms gap (e.g. heavy eMMC burst): cap catch-up to FIFO half-size (128 frames) */
		dt = freq / 375ULL;
		aud_frac_ticks = 0;
	}
	aud_frac_ticks += dt * 48000ULL;
	uint32_t want = (uint32_t)(aud_frac_ticks / freq);
	aud_frac_ticks %= freq;
	if (want == 0u)
		return;
	if (want > 128u)
		want = 128u;

	if (avail > 0u && !muted) {
		if (!aud_pa_active)
			fs1588_set_active(1);
		aud_idle_since = now;

		uint32_t n = (want < avail) ? want : avail;
		uint32_t pos = ridx & AUDIO_RING_MASK;
		/* Invalidate only the exact ring slice we're about to consume */
		if (pos + n <= AUDIO_RING_FRAMES) {
			dcache_clean_range((uint64_t)&la->pcm[pos], (uint64_t)n * 4ULL);
		} else {
			uint32_t first = AUDIO_RING_FRAMES - pos;
			dcache_clean_range((uint64_t)&la->pcm[pos], (uint64_t)first * 4ULL);
			dcache_clean_range((uint64_t)&la->pcm[0], (uint64_t)(n - first) * 4ULL);
		}
		for (uint32_t i = 0; i < n; i++) {
			uint32_t lr = la->pcm[(ridx + i) & AUDIO_RING_MASK];
			int16_t l = (int16_t)(lr & 0xffffu);
			int16_t r = (int16_t)(lr >> 16);
			/* Mono speaker on SPKL uses DACL: downmix (L+R)/2 so stereo channels are both heard! */
			int16_t m = (int16_t)(((int32_t)l + (int32_t)r) >> 1);
			aud_wr32(AUD_VBC_BASE + 0x0000u, (uint32_t)(uint16_t)m);
			aud_wr32(AUD_VBC_BASE + 0x0004u, (uint32_t)(uint16_t)r);
		}
		ridx += n;
		la->read_idx = ridx;
		la->frames_played += n;
		if (n < want) {
			/* Pad remaining ticks with silence to avoid stale FIFO buzz */
			for (uint32_t i = n; i < want; i++) {
				aud_wr32(AUD_VBC_BASE + 0x0000u, 0u);
				aud_wr32(AUD_VBC_BASE + 0x0004u, 0u);
			}
			la->underruns++;
		}
		la->fifo_sts_l = aud_rd32(AUD_VBC_BASE + 0x0034u);
		dcache_clean_range(AUDIO_SHARED_PA + 128ULL, 64); /* publish consumer cacheline */
	} else {
		if (avail > 0u && muted) {
			/* Drain ring while muted so we don't play stale buffered audio on unmute */
			uint32_t drop = (want < avail) ? want : avail;
			la->read_idx = ridx + drop;
			dcache_clean_range(AUDIO_SHARED_PA + 128ULL, 64);
		}
		if (aud_pa_active) {
			for (uint32_t i = 0; i < want; i++) {
				aud_wr32(AUD_VBC_BASE + 0x0000u, 0u);
				aud_wr32(AUD_VBC_BASE + 0x0004u, 0u);
			}
			/* Auto-mute FS1588 after 250 ms idle (zero hiss + saves battery) */
			if ((now - aud_idle_since) > (freq / 4ULL)) {
				fs1588_set_active(0);
				dcache_clean_range(AUDIO_SHARED_PA + 128ULL, 64);
			}
		}
	}
}

static void sprd_audio_quiesce(void)
{
	if (!aud_hw_online)
		return;
	fs1588_set_active(0);
	aud_wr32(AUD_VBC_BASE + 0x002cu, 0u); /* stop VBC DAC0 FIFO */
	if (adi_online) {
		adi_write16(SC2730_ANA_ADI_BASE + 0x00acu, 0x0000u); /* SPKL PA off */
		adi_write16(SC2730_ANA_ADI_BASE + 0x0098u, 0x0000u); /* SPKL mixer off */
		adi_write16(SC2730_ANA_ADI_BASE + 0x008cu, 0x0001u); /* DAC off */
	}
	aud_hw_online = 0;
}

#endif /* SPRDAUDIO_H */
