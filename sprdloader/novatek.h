/*
 * Bare-metal Unisoc T7250 (UMS9230E) SPI2 (0x20150000) + Novatek NT36528A touchscreen
 * and AP GPIO (0x641b0000) button driver for Redmi A5 (serenity).
 *
 * Runs on spare core 0x500 alongside the RDWBLOCK eMMC server and pushes 125 Hz multitouch
 * and hardware button samples into TOUCH_SHARED_PA (0x170210000), drained by XNU's
 * patched _hakios_goodix_init thread_call into _hakios_touch_post (/dev/hakios-touch).
 */
#ifndef NOVATEK_H
#define NOVATEK_H

#include <stdint.h>
#include "serenity.h"
#include "sprddbg.h"
#include "sdhci.h"

extern void dcache_clean_range(uint64_t va, uint64_t len);

/* ---- Shared touch ring (XNU <-> core 0x500) ---- */
#define TOUCH_RING_MAGIC        0x4843554f54524e53ULL /* "SNRTOUCH" */
#define TOUCH_RING_SIZE         128u
#define TOUCH_RING_MASK         (TOUCH_RING_SIZE - 1u)

#define HAKIOS_TOUCH_DOWN       1u
#define HAKIOS_TOUCH_MOVE       2u
#define HAKIOS_TOUCH_UP         3u
#define HAKIOS_BUTTON_DOWN      4u
#define HAKIOS_BUTTON_UP        5u

#define HAKIOS_BUTTON_LOCK      1u
#define HAKIOS_BUTTON_VOL_UP    2u
#define HAKIOS_BUTTON_VOL_DOWN  3u
#define HAKIOS_BUTTON_HOME      4u

struct touch_event {
	uint32_t type;
	uint32_t finger;
	uint32_t x;
	uint32_t y;
};

struct touch_ring {
	uint64_t magic;
	uint64_t kcall;                 /* thread_call_t stored by XNU stub */
	uint32_t pad_hdr[28];
	volatile uint32_t head;         /* cacheline 1 (offset 128): consumer (XNU) */
	uint32_t pad0[31];
	volatile uint32_t tail;         /* cacheline 2 (offset 256): producer (core 0x500) */
	uint32_t pad1[31];
	struct touch_event ev[TOUCH_RING_SIZE]; /* offset 384 */
};

_Static_assert(__builtin_offsetof(struct touch_ring, head) == 128, "touch_ring.head");
_Static_assert(__builtin_offsetof(struct touch_ring, tail) == 256, "touch_ring.tail");
_Static_assert(__builtin_offsetof(struct touch_ring, ev) == 384, "touch_ring.ev");

/* ---- Unisoc UMS9230 AP_APB / AP_CLK / SPI2 / AP_GPIO ---- */
#define AP_APB_EB               0x20000000ULL
#define AP_APB_EB_SET           0x20001000ULL
#define AP_CLK_SPI2_CFG         0x20010058ULL /* 0x20010020 + 0x0e * 4 */

#define SPI2_BASE               0x20150000ULL
#define SPI_TXD                 0x00u
#define SPI_CLKD                0x04u
#define SPI_CTL0                0x08u
#define SPI_CTL1                0x0Cu
#define SPI_CTL2                0x10u
#define SPI_CTL3                0x14u
#define SPI_CTL4                0x18u
#define SPI_CTL5                0x1Cu
#define SPI_INT_CLR             0x24u
#define SPI_INT_RAW_STS         0x28u
#define SPI_STS2                0x34u
#define SPI_CTL6                0x40u
#define SPI_FIFO_RST            0x48u
#define SPI_CTL8                0x4Cu
#define SPI_CTL10               0x54u
#define SPI_CTL11               0x58u
#define SPI_CTL12               0x5Cu
#define SPI_CTL13               0x60u

#define AP_GPIO_BASE            0x641b0000ULL
#define AP_PINCTRL_BASE         0x64710000ULL
/* QOGIRL6_KEYIN0 (num=175, ctrl_pin=74 -> idx=101; reg_off=0x40, misc_off=0x440 from pinctrl-sprd-qogirl6.ko) */
#define PIN_KEYIN0_REG          (AP_PINCTRL_BASE + 0x40u + 101u * 4u)  /* 0x647101d4: bits[5:4]=0x30 -> func4 (GPIO 124) */
#define PIN_KEYIN0_MISC         (AP_PINCTRL_BASE + 0x440u + 101u * 4u) /* 0x647105d4: bit 7=wpu, bit 6=wpd */
#define NVT_IRQ_GPIO            144u /* 0x90: active-low IRQ */
#define NVT_RST_GPIO            145u /* 0x91 */
#define KEY_VOLDOWN_GPIO        124u /* 0x7c: active-low Volume Down */

/* ---- NT36528A memory map (from novatek_nt36528a_spi_ts.ko) ---- */
#define NVT_EVENT_BUF_ADDR      0x022d00u
#define NVT_CHIP_VER_TRIM_ADDR  0x03f004u
#define NVT_SWRST_SIF_ADDR      0x03f0feu
#define NVT_BLD_SPE_PUPS_ADDR   0x03f135u
#define NVT_BLD_CRC_EN_ADDR     0x03f10du /* mmap[0x8c] */
#define NVT_ILM_DES_ADDR        0x03f128u /* mmap[0xb0] */
#define NVT_DLM_DES_ADDR        0x03f12cu /* mmap[0xb4] */
#define NVT_ILM_LENGTH_ADDR     0x03f118u /* mmap[0xa4] */
#define NVT_DLM_LENGTH_ADDR     0x03f130u /* mmap[0xa8] */
#define NVT_G_ILM_CRC_ADDR      0x03f100u /* mmap[0xb8] */
#define NVT_G_DLM_CRC_ADDR      0x03f104u /* mmap[0xbc] */

static inline uint32_t spi_rd32(uint32_t off) { return *(volatile uint32_t *)(SPI2_BASE + off); }
static inline void spi_wr32(uint32_t off, uint32_t v) { *(volatile uint32_t *)(SPI2_BASE + off) = v; }
static inline uint8_t spi_rd8(uint32_t off) { return *(volatile uint8_t *)(SPI2_BASE + off); }
static inline void spi_wr8(uint32_t off, uint8_t v) { *(volatile uint8_t *)(SPI2_BASE + off) = v; }

static inline int gpio_read(uint32_t pin)
{
	uint64_t bank = AP_GPIO_BASE + (uint64_t)(pin >> 4) * 0x80ULL;
	uint32_t bit = 1u << (pin & 15u);
	return (*(volatile uint32_t *)(bank + 0x00) & bit) ? 1 : 0;
}

static inline void gpio_config_in(uint32_t pin)
{
	uint64_t bank = AP_GPIO_BASE + (uint64_t)(pin >> 4) * 0x80ULL;
	uint32_t bit = 1u << (pin & 15u);
	*(volatile uint32_t *)(bank + 0x04) |= bit;  /* SPRD_GPIO_DMSK */
	*(volatile uint32_t *)(bank + 0x08) &= ~bit; /* SPRD_GPIO_DIR = input */
	*(volatile uint32_t *)(bank + 0x28) |= bit;  /* SPRD_GPIO_INEN = 1 (offset 0x28!) */
}

static inline void gpio_config_rising_latch(uint32_t pin)
{
	uint64_t bank = AP_GPIO_BASE + (uint64_t)(pin >> 4) * 0x80ULL;
	uint32_t bit = 1u << (pin & 15u);
	gpio_config_in(pin);
	*(volatile uint32_t *)(bank + 0x18) &= ~bit; /* SPRD_GPIO_IE = 0 (keep masked from GIC) */
	*(volatile uint32_t *)(bank + 0x0C) &= ~bit; /* SPRD_GPIO_IS = 0 (edge triggered) */
	*(volatile uint32_t *)(bank + 0x10) &= ~bit; /* SPRD_GPIO_IBE = 0 (single edge) */
	*(volatile uint32_t *)(bank + 0x14) |= bit;  /* SPRD_GPIO_IEV = 1 (rising edge) */
	*(volatile uint32_t *)(bank + 0x24) = bit;   /* SPRD_GPIO_IC = clear stale latch */
}

static inline int gpio_take_rising_edge(uint32_t pin)
{
	uint64_t bank = AP_GPIO_BASE + (uint64_t)(pin >> 4) * 0x80ULL;
	uint32_t bit = 1u << (pin & 15u);
	if ((*(volatile uint32_t *)(bank + 0x1C) & bit) == 0) /* SPRD_GPIO_RIS */
		return 0;
	*(volatile uint32_t *)(bank + 0x24) = bit;            /* SPRD_GPIO_IC */
	return 1;
}

static void spi2_init(void)
{
	/* Enable APB clock gates for SPI0..SPI3 (bits 5..8) and select 26 MHz source for SPI2 */
	*(volatile uint32_t *)AP_APB_EB_SET = 0x1e0u;
	*(volatile uint32_t *)AP_CLK_SPI2_CFG = 0u; /* sel=0 -> ext-26m */
	__asm__ volatile("dsb sy; isb");

	/* Reset FIFO and configure Mode 0 (CPOL=0, CPHA=0 -> bits[1:0]=2), 8-bit, CS0 high */
	spi_wr32(SPI_FIFO_RST, 1u);
	spi_wr32(SPI_FIFO_RST, 0u);
	spi_wr32(SPI_CTL0, 0x00000f22u);
	spi_wr32(SPI_CTL2, 0u);
	spi_wr32(SPI_CTL4, 0u);
	spi_wr32(SPI_CTL5, 9u);
	spi_wr32(SPI_CTL3, 0x208u);
	spi_wr32(SPI_CTL6, 0x208u);
	spi_wr32(SPI_CTL8, spi_rd32(SPI_CTL8) & ~0x8038u);
	spi_wr32(SPI_CLKD, 1u); /* 26 MHz / (2 * (1 + 1)) = 6.5 MHz */
	spi_wr32(SPI_INT_CLR, 0x33fu);
}

static inline void spi2_cs(int active)
{
	uint32_t v = spi_rd32(SPI_CTL0);
	if (active)
		v = (v & ~0x100u); /* CS0 low */
	else
		v |= 0xf00u;       /* all CS high */
	spi_wr32(SPI_CTL0, v);
}

static int spi2_xfer(const uint8_t *tx, uint8_t *rx, uint32_t len)
{
	spi_wr32(SPI_FIFO_RST, 1u);
	spi_wr32(SPI_FIFO_RST, 0u);
	spi_wr32(SPI_INT_CLR, 0x33fu);

	uint32_t ctl1 = 0x4000u | 0x2000u | (rx ? 0x1000u : 0u); /* 8-bit | TX | optional RX */
	spi_wr32(SPI_CTL1, ctl1);

	spi2_cs(1);
	uint32_t pos = 0;
	while (pos < len) {
		uint32_t chunk = len - pos;
		if (chunk > 32u)
			chunk = 32u;

		spi_wr32(SPI_CTL10, spi_rd32(SPI_CTL10) & ~0xfu);
		spi_wr32(SPI_CTL11, chunk);
		if (rx) {
			spi_wr32(SPI_CTL12, spi_rd32(SPI_CTL12) & ~0xfu);
			spi_wr32(SPI_CTL13, chunk);
		}

		for (uint32_t i = 0; i < chunk; i++)
			spi_wr8(SPI_TXD, tx ? tx[pos + i] : 0u);

		uint64_t end = dbg_ticks() + dbg_freq() / 20; /* 50 ms timeout */
		if (rx) {
			while (!(spi_rd32(SPI_INT_RAW_STS) & 0x200u)) {
				if (dbg_ticks() >= end) {
					spi2_cs(0);
					return 0;
				}
			}
			for (uint32_t i = 0; i < chunk; i++)
				rx[pos + i] = spi_rd8(SPI_TXD);
		} else {
			while (!(spi_rd32(SPI_INT_RAW_STS) & 0x100u)) {
				if (dbg_ticks() >= end) {
					spi2_cs(0);
					return 0;
				}
			}
			while (spi_rd32(SPI_STS2) & 0x100u) {
				if (dbg_ticks() >= end) {
					spi2_cs(0);
					return 0;
				}
			}
		}
		spi_wr32(SPI_INT_CLR, 0x300u);
		pos += chunk;
	}
	spi2_cs(0);
	return 1;
}

/* ---- Novatek NT36528A SPI protocol ---- */

static int nvt_spi_write(uint8_t off, const uint8_t *data, uint32_t len)
{
	static uint8_t tx[260];
	if (len > 256u)
		return 0;
	tx[0] = (uint8_t)(off | 0x80u);
	for (uint32_t i = 0; i < len; i++)
		tx[1 + i] = data[i];
	return spi2_xfer(tx, (uint8_t *)0, len + 1u);
}

static int nvt_spi_read(uint8_t off, uint8_t *dst, uint32_t len)
{
	static uint8_t tx[128], rx[128];
	if (len + 2u > sizeof(tx))
		return 0;
	tx[0] = (uint8_t)(off & 0x7fu);
	for (uint32_t i = 1; i < len + 2u; i++)
		tx[i] = 0;
	if (!spi2_xfer(tx, rx, len + 2u))
		return 0;
	for (uint32_t i = 0; i < len; i++)
		dst[i] = rx[2 + i];
	return 1;
}

static int nvt_set_page(uint32_t addr)
{
	uint8_t b[2] = { (uint8_t)((addr >> 15) & 0xffu), (uint8_t)((addr >> 7) & 0xffu) };
	return nvt_spi_write(0x7fu, b, 2); /* 0x7f | 0x80 = 0xFF */
}

static int nvt_write_addr(uint32_t addr, uint8_t val)
{
	if (!nvt_set_page(addr))
		return 0;
	return nvt_spi_write((uint8_t)(addr & 0x7fu), &val, 1);
}

static int nvt_write_sram(uint32_t sram_addr, const uint8_t *src, uint32_t size)
{
	uint32_t off = 0;
	while (off < size) {
		uint32_t cur = sram_addr + off;
		uint32_t page_rem = 128u - (cur & 0x7fu);
		uint32_t chunk = size - off;
		if (chunk > page_rem)
			chunk = page_rem;
		if (!nvt_set_page(cur))
			return 0;
		if (!nvt_spi_write((uint8_t)(cur & 0x7fu), src + off, chunk))
			return 0;
		off += chunk;
	}
	return 1;
}

static int nvt_bootloader_reset(void)
{
	if (!nvt_write_addr(NVT_SWRST_SIF_ADDR, 0x69u))
		return 0;
	dbg_delay_ms(5);
	return 1;
}

static void nvt_set_bld_crc_bank(uint32_t des_reg, uint32_t sram_addr,
    uint32_t len_reg, uint32_t len_minus1, uint32_t crc_reg, uint32_t golden_crc)
{
	uint8_t b3[3], b4[4];
	nvt_set_page(des_reg);
	b3[0] = (uint8_t)(sram_addr & 0xffu);
	b3[1] = (uint8_t)((sram_addr >> 8) & 0xffu);
	b3[2] = (uint8_t)((sram_addr >> 16) & 0xffu);
	nvt_spi_write((uint8_t)(des_reg & 0x7fu), b3, 3);

	b3[0] = (uint8_t)(len_minus1 & 0xffu);
	b3[1] = (uint8_t)((len_minus1 >> 8) & 0xffu);
	b3[2] = (uint8_t)((len_minus1 >> 16) & 0xffu);
	nvt_spi_write((uint8_t)(len_reg & 0x7fu), b3, 3);

	b4[0] = (uint8_t)(golden_crc & 0xffu);
	b4[1] = (uint8_t)((golden_crc >> 8) & 0xffu);
	b4[2] = (uint8_t)((golden_crc >> 16) & 0xffu);
	b4[3] = (uint8_t)((golden_crc >> 24) & 0xffu);
	nvt_spi_write((uint8_t)(crc_reg & 0x7fu), b4, 4);
}

static int nvt_touch_online;

static void touch_ring_push(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	volatile struct touch_ring *r = (volatile struct touch_ring *)TOUCH_SHARED_PA;
	dcache_clean_range((uint64_t)&r->head, 128);
	uint32_t head = r->head;
	uint32_t tail = r->tail;
	if ((tail - head) >= TOUCH_RING_SIZE)
		return;
	uint32_t idx = tail & TOUCH_RING_MASK;
	r->ev[idx].type = type;
	r->ev[idx].finger = finger;
	r->ev[idx].x = x;
	r->ev[idx].y = y;
	dcache_clean_range((uint64_t)&r->ev[idx], 64);
	r->tail = tail + 1u;
	dcache_clean_range((uint64_t)&r->tail, 128);
}

static void touch_ring_init(void)
{
	struct touch_ring *r = (struct touch_ring *)TOUCH_SHARED_PA;
	for (uint32_t i = 0; i < sizeof(*r) / 4u; i++)
		((volatile uint32_t *)r)[i] = 0;
	r->magic = TOUCH_RING_MAGIC;
	dcache_clean_range(TOUCH_SHARED_PA, sizeof(*r));
}

static uint32_t voldown_cnt, gpio_b7_xor, gpio_b7_idle;

static int nvt_touch_init(void)
{
	nvt_touch_online = 0;
	touch_ring_init();
	gpio_config_rising_latch(NVT_IRQ_GPIO);
	/* Switch QOGIRL6_KEYIN0 (GPIO 124, Volume Down) from U-Boot keypad func1 to GPIO func4 + pull-up */
	{
		uint32_t pm_before = *(volatile uint32_t *)PIN_KEYIN0_REG;
		uint32_t pm_after = (pm_before & ~0x30u) | 0x30u; /* PIN_FUNC_SEL_4 */
		*(volatile uint32_t *)PIN_KEYIN0_REG = pm_after;
		uint32_t ms = *(volatile uint32_t *)PIN_KEYIN0_MISC;
		ms = (ms & ~(1u << 6)) | (1u << 7); /* clear WPD, enable WPU */
		*(volatile uint32_t *)PIN_KEYIN0_MISC = ms;
		__asm__ volatile("dsb sy" ::: "memory");
		gpio_config_in(KEY_VOLDOWN_GPIO);
		gpio_b7_idle = *(volatile uint32_t *)(AP_GPIO_BASE + 7ULL * 0x80ULL);
		dbg_puts("KEYIN0(GPIO124): mux ");
		dbg_hex(pm_before, 8);
		dbg_puts("->");
		dbg_hex(pm_after, 8);
		dbg_puts(" misc=");
		dbg_hex(ms, 8);
		dbg_puts(" val=");
		dbg_dec((uint64_t)gpio_read(KEY_VOLDOWN_GPIO));
		dbg_puts("\n");
	}
	spi2_init();

	/* Check NT36528A chip ID trim (expected: 0a 00 00 28 65 03) */
	uint8_t id[6] = { 0 };
	int found = 0;
	for (int retry = 0; retry < 3; retry++) {
		nvt_bootloader_reset();
		if (nvt_set_page(NVT_CHIP_VER_TRIM_ADDR) &&
		    nvt_spi_read((uint8_t)(NVT_CHIP_VER_TRIM_ADDR & 0x7fu), id, 6)) {
			if (id[4] == 0x65 && id[3] == 0x28) {
				found = 1;
				break;
			}
		}
		dbg_delay_ms(5);
	}
	dbg_puts("NVT NT36528A chip_id: ");
	for (int i = 0; i < 6; i++) {
		static const char hx[] = "0123456789abcdef";
		dbg_putc(hx[id[i] >> 4]);
		dbg_putc(hx[id[i] & 0xf]);
		dbg_putc(' ');
	}
	dbg_puts(found ? "(MATCH!)\n" : "(not found)\n");
	if (!found)
		return 0;

	/* Load novatek_ts_csot_fw.bin (128 KiB) from eMMC cust+643M */
	uint8_t *fw = (uint8_t *)NVT_FW_BUF_PA;
	if (!sdhci_read_blocks(NVT_FW_LBA, NVT_FW_SIZE / 512u, fw)) {
		dbg_puts("NVT fw eMMC read failed\n");
		return 0;
	}
	/* Verify NVT end flag at 0x20000 - 3 == "NVT" */
	if (fw[NVT_FW_SIZE - 3] != 'N' || fw[NVT_FW_SIZE - 2] != 'V' || fw[NVT_FW_SIZE - 1] != 'T') {
		dbg_puts("NVT fw not staged at cust+643M\n");
		return 0;
	}

	/* Parse ILM (0x000), DLM (0x00C), CRCs (0x018/0x01C), Info Header (0x0F0),
	 * and Overlay sections OVLY0/OVLY1 (at fw + dlm_bin + 0x00 / +0x10) */
	uint32_t ilm_bin  = *(const uint32_t *)(fw + 0x00);
	uint32_t ilm_sram = *(const uint32_t *)(fw + 0x04);
	uint32_t ilm_size = *(const uint32_t *)(fw + 0x08) + 1u;
	uint32_t dlm_bin  = *(const uint32_t *)(fw + 0x0C);
	uint32_t dlm_sram = *(const uint32_t *)(fw + 0x10);
	uint32_t dlm_size = *(const uint32_t *)(fw + 0x14) + 1u;
	uint32_t ilm_crc  = *(const uint32_t *)(fw + 0x18);
	uint32_t dlm_crc  = *(const uint32_t *)(fw + 0x1C);
	uint32_t hdr_sram = *(const uint32_t *)(fw + 0xF0);
	uint32_t hdr_size = *(const uint32_t *)(fw + 0xF4) + 1u;

	if (ilm_bin + ilm_size > NVT_FW_SIZE || dlm_bin + dlm_size > NVT_FW_SIZE || hdr_size > 0x200u) {
		dbg_puts("NVT fw header invalid\n");
		return 0;
	}

	uint32_t ov0_sram = *(const uint32_t *)(fw + dlm_bin + 0x00);
	uint32_t ov0_size = *(const uint32_t *)(fw + dlm_bin + 0x04) + 1u;
	uint32_t ov0_bin  = *(const uint32_t *)(fw + dlm_bin + 0x08);
	uint32_t ov1_sram = *(const uint32_t *)(fw + dlm_bin + 0x10);
	uint32_t ov1_size = *(const uint32_t *)(fw + dlm_bin + 0x14) + 1u;
	uint32_t ov1_bin  = *(const uint32_t *)(fw + dlm_bin + 0x18);

	dbg_puts("NVT uploading ILM+DLM+OVLY0+OVLY1+HDR...");
	nvt_bootloader_reset();
	nvt_write_addr(NVT_BLD_SPE_PUPS_ADDR, 0x00u);
	/* Configure NT36528A hardware CRC banks for ILM & DLM */
	nvt_set_bld_crc_bank(NVT_ILM_DES_ADDR, ilm_sram, NVT_ILM_LENGTH_ADDR, ilm_size - 1u, NVT_G_ILM_CRC_ADDR, ilm_crc);
	nvt_set_bld_crc_bank(NVT_DLM_DES_ADDR, dlm_sram, NVT_DLM_LENGTH_ADDR, dlm_size - 1u, NVT_G_DLM_CRC_ADDR, dlm_crc);
	/* Write ILM, DLM, OVLY0, OVLY1, and 256-byte header to NT36528A SRAM */
	if (!nvt_write_sram(ilm_sram, fw + ilm_bin, ilm_size) ||
	    !nvt_write_sram(dlm_sram, fw + dlm_bin, dlm_size) ||
	    !nvt_write_sram(hdr_sram, fw, hdr_size) ||
	    (ov0_bin + ov0_size <= NVT_FW_SIZE && !nvt_write_sram(ov0_sram, fw + ov0_bin, ov0_size)) ||
	    (ov1_bin + ov1_size <= NVT_FW_SIZE && !nvt_write_sram(ov1_sram, fw + ov1_bin, ov1_size))) {
		dbg_puts(" SPI FAIL\n");
		return 0;
	}
	/* Readback first 4 bytes of ILM SRAM to confirm SPI write integrity */
	uint8_t rb[4] = { 0 };
	if (nvt_set_page(ilm_sram))
		nvt_spi_read((uint8_t)(ilm_sram & 0x7fu), rb, 4);
	dbg_puts(" rb=");
	dbg_hex((uint32_t)rb[0] | ((uint32_t)rb[1] << 8) | ((uint32_t)rb[2] << 16) | ((uint32_t)rb[3] << 24), 8);

	/* Clear reset state & enable FW CRC (from nvt_fw_crc_enable) */
	if (nvt_set_page(NVT_EVENT_BUF_ADDR)) {
		uint8_t z6[6] = { 0, 0, 0, 0, 0, 0 };
		uint8_t crc_cmd[2] = { 0xaeu, 0x00u };
		nvt_spi_write(0x60u, z6, 6);
		nvt_spi_write(0x50u, crc_cmd, 2);
	}
	/* Trigger NT36528A HW-CRC boot (hw_info[0]==2: set BLD_CRC_EN=1 and DO NOT clear it) */
	nvt_write_addr(NVT_BLD_CRC_EN_ADDR, 1u);
	dbg_delay_ms(5);

	/* Poll EVENT_BUF_ADDR + 0x60 for FW init state 0xA0..0xAF */
	uint8_t st[6] = { 0 };
	int ready = 0;
	for (int i = 0; i < 40; i++) {
		dbg_delay_ms(10);
		if (nvt_set_page(NVT_EVENT_BUF_ADDR) && nvt_spi_read(0x60u, st, 6)) {
			if (st[0] >= 0xa0u && st[0] <= 0xafu) {
				ready = 1;
				break;
			}
		}
	}
	dbg_puts(" state=");
	dbg_hex(st[0], 2);
	if (ready) {
		/* Read FW version & PID from EVENT_BUF_ADDR + 0x78 */
		uint8_t info[16] = { 0 };
		nvt_spi_read(0x78u, info, 16);
		dbg_puts(" fw_ver=");
		dbg_hex(info[0], 2);
		dbg_puts(" READY!\n");
		nvt_set_page(NVT_EVENT_BUF_ADDR);
		nvt_touch_online = 1;
		return 1;
	}
	/* Check HW-CRC status flag at 0x03f138 if not ready */
	uint8_t crc_st[2] = { 0 };
	if (nvt_set_page(0x03f138u))
		nvt_spi_read(0x38u, crc_st, 2);
	dbg_puts(" crc_flag=");
	dbg_hex(crc_st[0], 2);
	dbg_puts(" NOT READY\n");
	return 0;
}

static struct {
	uint8_t down;
	uint32_t x, y;
} nvt_slot[10];
static uint8_t voldown_prev;
static uint32_t nvt_events_pushed, nvt_dn_cnt, nvt_up_cnt;
static uint32_t nvt_irq_cnt, nvt_csum_ok, nvt_csum_bad;
static uint8_t nvt_bad_raw[8];
static volatile uint32_t nvt_exit_requested;

struct nvt_dbg_sample {
	uint8_t type, id;
	uint16_t nx, ny;
};
static struct nvt_dbg_sample nvt_dbg_ring[8];
static uint32_t nvt_dbg_idx;

static void nvt_record_dbg(uint32_t type, uint32_t id, uint32_t nx, uint32_t ny)
{
	struct nvt_dbg_sample *s = &nvt_dbg_ring[nvt_dbg_idx++ & 7u];
	s->type = (uint8_t)type;
	s->id = (uint8_t)id;
	s->nx = (uint16_t)nx;
	s->ny = (uint16_t)ny;
}

static void nvt_poll_input(void)
{
	/* 1. Hardware Volume Down key (GPIO 124, active-low):
	 *    Dedicated to iOS Volume Down (5-finger 1.5s hold is the exit gesture). */
	{
		uint32_t b7 = *(volatile uint32_t *)(AP_GPIO_BASE + 7ULL * 0x80ULL);
		gpio_b7_xor |= (b7 ^ gpio_b7_idle);
		uint8_t vd = (b7 & (1u << (KEY_VOLDOWN_GPIO & 15u))) == 0 ? 1u : 0u;
		if (vd != voldown_prev) {
			voldown_prev = vd;
			if (vd) voldown_cnt++;
			touch_ring_push(vd ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, HAKIOS_BUTTON_VOL_DOWN, 0, 0);
		}
	}

	if (!nvt_touch_online)
		return;

	/* 2. Wait for NT36528A hardware rising-edge interrupt latched in SPRD_GPIO_RIS (GPIO 144).
	 *    Reading SPI ONLY after the chip finishes updating EVENT_BUF_ADDR prevents torn frames! */
	if (!gpio_take_rising_edge(NVT_IRQ_GPIO))
		return;
	nvt_irq_cnt++;

	uint8_t buf[65];
	if (!nvt_spi_read(0x00u, buf, 65))
		return;

	/* Ignore ESD / reset / palm frames (6x 0xFD/0xFE, or 6x 0x77).
	 * NEVER drop 0xFF: NT36528A uses 0xFF in empty slots to signal finger lift (TOUCH_UP)! */
	if ((((uint8_t)(buf[0] + 3u) <= 1u) && ((uint8_t)(buf[1] + 3u) <= 1u) &&
	     ((uint8_t)(buf[2] + 3u) <= 1u) && ((uint8_t)(buf[3] + 3u) <= 1u) &&
	     ((uint8_t)(buf[4] + 3u) <= 1u) && ((uint8_t)(buf[5] + 3u) <= 1u)) ||
	    (buf[0] == 0x77u && buf[1] == 0x77u && buf[2] == 0x77u &&
	     buf[3] == 0x77u && buf[4] == 0x77u && buf[5] == 0x77u))
		return;

	/* Verify exact NT36528A 64-byte checksum (matches nvt_ts_work_func 0x3e80..0x3eb8) */
	uint32_t sum = 0;
	for (int i = 0; i < 64; i++)
		sum += buf[i];
	if (((uint8_t)(0u - sum)) != buf[64]) {
		nvt_csum_bad++;
		for (int i = 0; i < 6; i++)
			nvt_bad_raw[i] = buf[i];
		nvt_bad_raw[6] = buf[64];
		nvt_bad_raw[7] = (uint8_t)(0u - sum);
		return;
	}
	nvt_csum_ok++;

	uint8_t seen[10] = { 0 };
	for (int i = 0; i < 10; i++) {
		const uint8_t *p = &buf[i * 6];
		uint8_t raw_id = p[0] >> 3;
		uint8_t st = p[0] & 0x07u;
		if (raw_id == 0 || raw_id > 10)
			continue;
		uint32_t id = (uint32_t)(raw_id - 1u);
		if (st == 1u || st == 2u) {
			uint32_t nx = ((uint32_t)p[1] << 4) | ((uint32_t)p[3] >> 4);
			uint32_t ny = ((uint32_t)p[2] << 4) | ((uint32_t)p[3] & 0x0fu);
			/* Reject out-of-range points rather than clamping garbage to screen edge! */
			if (nx >= PANEL_W || ny >= PANEL_H)
				continue;
			uint32_t sx = (nx * 65535u) / (PANEL_W - 1u);
			uint32_t sy = (ny * 65535u) / (PANEL_H - 1u);
			seen[id] = 1;
			if (!nvt_slot[id].down) {
				nvt_slot[id].down = 1;
				nvt_slot[id].x = sx;
				nvt_slot[id].y = sy;
				touch_ring_push(HAKIOS_TOUCH_DOWN, id, sx, sy);
				nvt_record_dbg(HAKIOS_TOUCH_DOWN, id, nx, ny);
				nvt_dn_cnt++;
				nvt_events_pushed++;
			} else if (nvt_slot[id].x != sx || nvt_slot[id].y != sy) {
				nvt_slot[id].x = sx;
				nvt_slot[id].y = sy;
				touch_ring_push(HAKIOS_TOUCH_MOVE, id, sx, sy);
				nvt_record_dbg(HAKIOS_TOUCH_MOVE, id, nx, ny);
				nvt_events_pushed++;
			}
		}
	}
	for (uint32_t id = 0; id < 10; id++) {
		if (nvt_slot[id].down && !seen[id]) {
			nvt_slot[id].down = 0;
			touch_ring_push(HAKIOS_TOUCH_UP, id, nvt_slot[id].x, nvt_slot[id].y);
			nvt_record_dbg(HAKIOS_TOUCH_UP, id, (nvt_slot[id].x * (PANEL_W - 1u)) / 65535u,
			    (nvt_slot[id].y * (PANEL_H - 1u)) / 65535u);
			nvt_up_cnt++;
			nvt_events_pushed++;
		}
	}
}

#endif /* NOVATEK_H */
