/*
 * Bare-metal Unisoc T7250 (UMS9230E) ADI (0x64200000) -> SC2730 PMIC driver
 * for Redmi A5 (serenity):
 *   - SC2730 Fuel Gauge (fgu@c00: VBAT 0x0c20, CURT 0x0c2c) -> RDWBATT! shared page
 *     consumed by XNU drivers/power/hakios.battery.c & hakios.battery.cpp
 *   - SC2730 EIC (gpio@280: bit 1 = Power Key, bit 4 = Volume Up) -> touch_ring_push()
 *   - PWM Backlight probe (0x643f0000 ch 2) for real display brightness verification
 */
#ifndef SPRDPERIPH_H
#define SPRDPERIPH_H

#include <stdint.h>
#include "serenity.h"
#include "sprddbg.h"
#include "novatek.h"

/* ---- Unisoc UMS9230 ADI controller (sprd,ums9230-adi / sprd,ums512-adi @ 0x64200000) ---- */
#define ADI_BASE                0x64200000ULL
#define ADI_RD_CMD              0x28u
#define ADI_RD_DATA             0x2cu
#define ADI_FIFO_STS            0x30u
#define ADI_15BIT_SLAVE_OFFSET  0x20000u /* ums512_data / ums9230-adi write window */
#define ADI_FIFO_EMPTY          (1u << 10)
#define ADI_FIFO_FULL           (1u << 11)
#define ADI_RD_BUSY             (1u << 31)
#define ADI_RD_VAL_MASK         0xffffu

/* SC2730 PMIC register offsets (from Redmi A5 live Device Tree & sc27xx-vibra.ko) */
#define SC2730_RTC_BASE         0x0200u /* pmic@0/rtc@200 (sprd,sc2730-rtc) */
#define SC2730_RTC_SEC_VAL      (SC2730_RTC_BASE + 0x00u)
#define SC2730_RTC_MIN_VAL      (SC2730_RTC_BASE + 0x04u)
#define SC2730_RTC_HOUR_VAL     (SC2730_RTC_BASE + 0x08u)
#define SC2730_RTC_DAY_VAL      (SC2730_RTC_BASE + 0x0cu)

#define SC2730_EIC_BASE         0x0280u /* pmic@0/gpio@280 (sprd,sc2730-eic) */
#define SC2730_EIC_DATA         (SC2730_EIC_BASE + 0x00u)
#define SC2730_EIC_PBINT_BIT    (1u << 1) /* Power Key */
#define SC2730_EIC_VOLUP_BIT    (1u << 4) /* Volume Up */

#define SC2730_FGU_BASE         0x0c00u /* pmic@0/fgu@c00 (sprd,sc2730-fgu) */
#define SC2730_FGU_VBAT_VAL     (SC2730_FGU_BASE + 0x20u)
#define SC2730_FGU_CURT_VAL     (SC2730_FGU_BASE + 0x2cu)
#define SC2730_FGU_CLBCNT_VALH  (SC2730_FGU_BASE + 0x68u)
#define SC2730_FGU_CLBCNT_VALL  (SC2730_FGU_BASE + 0x6cu)
#define SC2730_FGU_USER_STATUS  (SC2730_FGU_BASE + 0xa8u)

#define SC2730_VIBR_CTRL        0x1b90u /* pmic@0/vibrator@1b90 (sprd,sc2730-vibrator) */
#define SC2730_VIBR_CAL_SEL     0x0000u /* sc2730: cur_drv_cal_sel = 0 (verified in sc27xx-vibra.ko .rodata+0x3fc) */
#define SC2730_VIBR_SLP_PD      0x4000u /* bit 14: 0 = on, 1 = off (idle 0x70b4 has 0x6000 set) */
#define SC2730_VIBR_LDO_PD      0x2000u /* bit 13: 0 = on, 1 = off */
#define SC2730_VIBR_PD_MASK     (SC2730_VIBR_SLP_PD | SC2730_VIBR_LDO_PD)

#define SC2730_CHGR_STATUS      0x1ba0u /* SC2730 ANA_REG_GLB_CHGR_STATUS (bit 5 = CHGR_INT/VBUS) */
#define SC2730_RST_STATUS       0x1bacu /* SC2730_RST_STATUS: low byte is HWRST status */
#define HWRST_STATUS_NORMAL     0x40u   /* normal reboot so U-Boot does not enter charger mode */

/* Shared SC2730 haptic mailbox at BATTERY_SHARED_PA + 0x100 (single-owner ADI on watcher core) */
#define HAPTIC_SHARED_PA        (BATTERY_SHARED_PA + 0x100ULL)
#define LOADER_HAPTIC_MAGIC     0x2150414844525053ULL /* "SPRDHAP!" */

struct loader_haptic {
	uint64_t magic;
	volatile uint32_t want_on;
	volatile uint32_t req_seq;
	volatile uint32_t ack_on;
	volatile uint32_t pulses;
	volatile uint32_t reg_idle;
	volatile uint32_t reg_last;
};

/* Unisoc PWM controller (pwm@643f0000, sprd_backlight uses channel 2) */
#define SPRD_PWM_BASE           0x643f0000ULL

/* Shared battery mailbox (matches drivers/power/hakios.battery.c verbatim) */
#define LOADER_BATTERY_MAGIC            0x2154544142574452ULL /* "RDWBATT!" */
#define LOADER_BATTERY_VERSION          1u
#define LOADER_BATTERY_VALID            (1u << 0)
#define LOADER_BATTERY_PRESENT          (1u << 1)
#define LOADER_BATTERY_CHARGER_PRESENT  (1u << 2)
#define LOADER_BATTERY_VOLTAGE_VALID    (1u << 3)
#define LOADER_BATTERY_CHARGING         (1u << 4)
#define LOADER_BATTERY_SOC_ESTIMATED    (1u << 5)

struct loader_battery {
	uint64_t magic;
	uint32_t version, size;
	volatile uint32_t sequence;
	uint32_t flags;
	int32_t soc_percent, voltage_mv, current_ma, temperature_c;
	uint32_t charger_action, polls, failures, reserved;
};

static uint32_t adi_addr_or = 0;       /* auto-detected: 0 vs 0x8000 if needed */
static int adi_online = 0;
static uint16_t eic_idle_val = 0;
static uint16_t vib_idle_val = 0;
static int vib_is_on = 0;
static uint32_t vib_on_ticks = 0;
static uint32_t vib_cool_ticks = 0;
static uint64_t sprd_rtc_epoch = 0;
static uint8_t pwr_prev = 0, volup_prev = 0;
static uint32_t batt_poll_cnt = 0;
static int32_t batt_ocv_ema_mv = 0;
static int32_t batt_soc_filt = -1;
static uint16_t fgu_user_status = 0;

static inline uint32_t adi_rd32(uint32_t off) { return *(volatile uint32_t *)(ADI_BASE + off); }
static inline void adi_wr32(uint32_t off, uint32_t v) { *(volatile uint32_t *)(ADI_BASE + off) = v; }

static int adi_write16(uint16_t reg, uint16_t val)
{
	/* Wait until ADI write FIFO is empty, then not full (spi-sprd-adi.c) */
	for (uint32_t t = 0; t < 20000u; t++) {
		if (adi_rd32(ADI_FIFO_STS) & ADI_FIFO_EMPTY)
			break;
	}
	for (uint32_t t = 0; t < 20000u; t++) {
		if (!(adi_rd32(ADI_FIFO_STS) & ADI_FIFO_FULL))
			break;
	}
	*(volatile uint32_t *)(ADI_BASE + ADI_15BIT_SLAVE_OFFSET + ((uint32_t)reg | adi_addr_or)) = (uint32_t)val;
	__asm__ volatile("dsb sy" ::: "memory");
	for (uint32_t t = 0; t < 20000u; t++) {
		if (adi_rd32(ADI_FIFO_STS) & ADI_FIFO_EMPTY)
			return 1;
	}
	return 0;
}

static void sprd_vib_set(int on)
{
	if (!adi_online)
		return;
	uint16_t v = on
	    ? (uint16_t)(vib_idle_val & ~(SC2730_VIBR_CAL_SEL | SC2730_VIBR_PD_MASK))
	    : (uint16_t)((vib_idle_val & ~SC2730_VIBR_CAL_SEL) | SC2730_VIBR_PD_MASK);
	adi_write16(SC2730_VIBR_CTRL, v);
	vib_is_on = on ? 1 : 0;
	volatile struct loader_haptic *lh = (volatile struct loader_haptic *)HAPTIC_SHARED_PA;
	lh->ack_on = (uint32_t)vib_is_on;
	lh->reg_last = v;
	if (on)
		lh->pulses++;
	dcache_clean_range(HAPTIC_SHARED_PA, 64);
}

static void sprd_periph_quiesce(void)
{
	if (adi_online && vib_is_on) {
		sprd_vib_set(0);
	}
}

static int adi_read_raw(uint32_t addr, uint32_t *out_full)
{
	/* Wait for any previous read to finish */
	for (uint32_t t = 0; t < 20000u; t++) {
		if (!(adi_rd32(ADI_RD_DATA) & ADI_RD_BUSY))
			break;
	}
	adi_wr32(ADI_RD_CMD, addr);
	__asm__ volatile("dsb sy" ::: "memory");
	for (uint32_t t = 0; t < 50000u; t++) {
		uint32_t v = adi_rd32(ADI_RD_DATA);
		if (!(v & ADI_RD_BUSY)) {
			if (out_full)
				*out_full = v;
			return 1;
		}
	}
	return 0;
}

static int adi_read16(uint16_t reg, uint16_t *val)
{
	uint32_t full = 0;
	if (!adi_read_raw((uint32_t)reg | adi_addr_or, &full))
		return 0;
	*val = (uint16_t)(full & ADI_RD_VAL_MASK);
	return 1;
}

/* Smooth Li-Po OCV -> SOC% (0..100) for Redmi A5 5200 mAh high-voltage 4.45V cell */
static int32_t vbat_to_soc(int32_t mv)
{
	static const int32_t mv_tbl[]  = { 3400, 3620, 3700, 3760, 3810, 3870, 3950, 4050, 4160, 4280, 4380 };
	static const int32_t soc_tbl[] = {    0,    5,   15,   25,   40,   55,   70,   80,   90,   97,  100 };
	const int n = (int)(sizeof(mv_tbl) / sizeof(mv_tbl[0]));
	if (mv <= mv_tbl[0]) return 0;
	if (mv >= mv_tbl[n - 1]) return 100;
	for (int i = 0; i < n - 1; i++) {
		if (mv <= mv_tbl[i + 1]) {
			int32_t num = (mv - mv_tbl[i]) * (soc_tbl[i + 1] - soc_tbl[i]);
			int32_t den = mv_tbl[i + 1] - mv_tbl[i];
			return soc_tbl[i] + num / den;
		}
	}
	return 100;
}

static void sprd_battery_update(void)
{
	if (!adi_online)
		return;
	uint16_t raw_v = 0, raw_c = 0;
	if (!adi_read16(SC2730_FGU_VBAT_VAL, &raw_v) || !adi_read16(SC2730_FGU_CURT_VAL, &raw_c))
		return;

	/* SC2730 FGU nominal calibration: ~696 ADC counts / 1000 mV, offset 0x2000 = 0 mA (~572 counts / A) */
	int32_t mv = ((int32_t)(raw_v & 0x1fffu) * 1000) / 696;
	int32_t cur_raw = (int32_t)(raw_c & 0x3fffu) - 0x2000;
	int32_t ma = (cur_raw * 1000) / 572;
	if (mv < 2500 || mv > 5000)
		return;

	/* Compensate battery internal resistance (~120 mOhm) to obtain true OCV, then EMA-smooth
	 * so brief GPU/CPU current spikes don't make the percentage bounce 98->99->97! */
	int32_t ocv_mv = mv - (ma * 120) / 1000;
	if (ocv_mv < 3000) ocv_mv = 3000;
	if (ocv_mv > 4500) ocv_mv = 4500;
	if (batt_ocv_ema_mv == 0) {
		batt_ocv_ema_mv = ocv_mv;
	} else {
		batt_ocv_ema_mv = (batt_ocv_ema_mv * 7 + ocv_mv) / 8;
	}

	int charging = (ma > 20) || (mv >= 4320 && ma >= -80);
	int32_t raw_soc = vbat_to_soc(batt_ocv_ema_mv);
	if (charging && mv >= 4330)
		raw_soc = 100;
	if (batt_soc_filt < 0) {
		/* Seed from SC2730 FGU saved Android capacity (fgu_user_status: 0x5000 | cap) if valid */
		if ((fgu_user_status & 0xf000u) == 0x5000u && (fgu_user_status & 0x0fffu) <= 100u) {
			batt_soc_filt = (int32_t)(fgu_user_status & 0x0fffu);
		} else {
			batt_soc_filt = raw_soc;
		}
	} else if (charging) {
		/* While plugged in, allow rising smoothly, never randomly drop on transient load */
		if (raw_soc > batt_soc_filt)
			batt_soc_filt++;
		else if (raw_soc + 4 < batt_soc_filt)
			batt_soc_filt--;
	} else {
		/* While discharging, step down smoothly by at most 1% per poll, never bounce up */
		if (raw_soc < batt_soc_filt)
			batt_soc_filt--;
		else if (raw_soc > batt_soc_filt + 4)
			batt_soc_filt++;
	}
	int32_t soc = batt_soc_filt;

	volatile struct loader_battery *lb = (volatile struct loader_battery *)BATTERY_SHARED_PA;
	uint32_t seq = lb->sequence;
	lb->sequence = seq + 1u; /* odd = writing */
	__asm__ volatile("dmb ishst" ::: "memory");
	lb->magic = LOADER_BATTERY_MAGIC;
	lb->version = LOADER_BATTERY_VERSION;
	lb->size = (uint32_t)sizeof(struct loader_battery);
	lb->flags = LOADER_BATTERY_VALID | LOADER_BATTERY_PRESENT | LOADER_BATTERY_VOLTAGE_VALID |
	    LOADER_BATTERY_SOC_ESTIMATED |
	    (charging ? (LOADER_BATTERY_CHARGER_PRESENT | LOADER_BATTERY_CHARGING) : 0u);
	lb->soc_percent = soc;
	lb->voltage_mv = mv;
	lb->current_ma = ma;
	lb->temperature_c = 34;
	lb->charger_action = charging ? 1u : 2u;
	lb->polls = ++batt_poll_cnt;
	lb->failures = 0;
	lb->reserved = ((uint32_t)raw_v << 16) | raw_c;
	__asm__ volatile("dmb ishst" ::: "memory");
	lb->sequence = seq + 2u; /* even = stable */
	dcache_clean_range(BATTERY_SHARED_PA, 256);
}

static void sprd_periph_init(void)
{
	/* Clear shared battery + haptic page */
	volatile uint8_t *bp = (volatile uint8_t *)BATTERY_SHARED_PA;
	for (uint32_t i = 0; i < 512; i++)
		bp[i] = 0;
	dcache_clean_range(BATTERY_SHARED_PA, 512);

	/* Probe ADI read with raw offset 0x0c20 first, then 0x8c20 if needed */
	uint32_t f0 = 0, f1 = 0, feic = 0;
	int ok0 = adi_read_raw(SC2730_FGU_VBAT_VAL, &f0);
	uint16_t v0 = (uint16_t)(f0 & 0x1fffu);
	if (ok0 && v0 >= 1500 && v0 <= 4000) {
		adi_addr_or = 0;
		adi_online = 1;
	} else {
		int ok1 = adi_read_raw(SC2730_FGU_VBAT_VAL | 0x8000u, &f1);
		uint16_t v1 = (uint16_t)(f1 & 0x1fffu);
		if (ok1 && v1 >= 1500 && v1 <= 4000) {
			adi_addr_or = 0x8000u;
			adi_online = 1;
		}
	}

	uint16_t raw_v = 0, raw_c = 0;
	if (adi_online) {
		adi_read16(SC2730_FGU_VBAT_VAL, &raw_v);
		adi_read16(SC2730_FGU_CURT_VAL, &raw_c);
		adi_read16(SC2730_FGU_USER_STATUS, &fgu_user_status);
		adi_read_raw((uint32_t)SC2730_EIC_DATA | adi_addr_or, &feic);
		eic_idle_val = (uint16_t)(feic & 0xffffu);
		sprd_battery_update();

		/* Read SC2730 RTC (exact Unix epoch seconds since 1970-01-01) */
		uint16_t s1 = 0, s2 = 0, mn = 0, hr = 0, dy = 0;
		for (int tries = 0; tries < 4; tries++) {
			adi_read16(SC2730_RTC_SEC_VAL, &s1);
			adi_read16(SC2730_RTC_MIN_VAL, &mn);
			adi_read16(SC2730_RTC_HOUR_VAL, &hr);
			adi_read16(SC2730_RTC_DAY_VAL, &dy);
			adi_read16(SC2730_RTC_SEC_VAL, &s2);
			if ((s1 & 0x3fu) == (s2 & 0x3fu))
				break;
		}
		uint64_t ep = (uint64_t)dy * 86400ULL + (uint64_t)(hr & 0x1fu) * 3600ULL +
		    (uint64_t)(mn & 0x3fu) * 60ULL + (uint64_t)(s1 & 0x3fu);
		if (ep >= 1700000000ULL && ep <= 2500000000ULL)
			sprd_rtc_epoch = ep;

		/* Probe SC2730 vibrator control register (0x1b90) and publish SPRDHAP! mailbox */
		adi_read16(SC2730_VIBR_CTRL, &vib_idle_val);
		volatile struct loader_haptic *lh = (volatile struct loader_haptic *)HAPTIC_SHARED_PA;
		lh->want_on = 0;
		lh->req_seq = 0;
		lh->ack_on = 0;
		lh->pulses = 0;
		lh->reg_idle = vib_idle_val;
		lh->reg_last = vib_idle_val;
		__asm__ volatile("dmb ishst" ::: "memory");
		lh->magic = LOADER_HAPTIC_MAGIC;
		dcache_clean_range(HAPTIC_SHARED_PA, 64);

		/* Disable SC2730 PMIC hardware watchdog (ADI 0x0040) started by U-Boot (sprdboot.wdten=e551),
		 * which otherwise fires a 300s sysdump reset while XNU is running! */
		uint16_t wdg_pre = 0, wdg_post = 0;
		adi_read16(0x0048u, &wdg_pre);
		adi_write16(0x0060u, 0xe551u); /* WDG_LOCK unlock */
		adi_write16(0x0048u, 0x0000u); /* WDG_CTRL = 0 (stop INT/CNT/RST) */
		adi_write16(0x0054u, 0x0001u); /* WDG_INT_CLR */
		adi_write16(0x0060u, 0x0000u); /* WDG_LOCK lock */
		adi_read16(0x0048u, &wdg_post);
		dbg_puts("PMIC WDT: 0x0048 ");
		dbg_hex(wdg_pre, 4);
		dbg_puts("->");
		dbg_hex(wdg_post, 4);
		dbg_puts("\n");
	}

	dbg_puts("PERIPH ADI: online=");
	dbg_dec((uint64_t)adi_online);
	dbg_puts(" or=");
	dbg_hex(adi_addr_or, 4);
	dbg_puts(" f0=");
	dbg_hex(f0, 8);
	dbg_puts(" vbat=");
	dbg_hex(raw_v, 4);
	dbg_puts(" curt=");
	dbg_hex(raw_c, 4);
	dbg_puts(" eic280=");
	dbg_hex(eic_idle_val, 4);
	dbg_puts(" vib1b90=");
	dbg_hex(vib_idle_val, 4);
	dbg_puts(" fgu_u=");
	dbg_hex(fgu_user_status, 4);
	dbg_puts(" rtc=");
	dbg_dec(sprd_rtc_epoch);
	if (adi_online) {
		volatile struct loader_battery *lb = (volatile struct loader_battery *)BATTERY_SHARED_PA;
		dbg_puts(" -> ");
		dbg_dec((uint64_t)lb->voltage_mv);
		dbg_puts("mV ");
		dbg_dec((uint64_t)lb->soc_percent);
		dbg_puts("%");
	}
	dbg_puts("\n");

	/* Check AON_APB_EB2 (0x64000008) safely: bit 27 = pwm2_eb */
	uint32_t aon_eb2 = *(volatile uint32_t *)(0x64000008ULL);
	dbg_puts("PERIPH AON_EB2=");
	dbg_hex(aon_eb2, 8);
	if (aon_eb2 & (1u << 27)) {
		uint32_t p_mod = *(volatile uint32_t *)(SPRD_PWM_BASE + 0x44u);
		uint32_t p_duty = *(volatile uint32_t *)(SPRD_PWM_BASE + 0x48u);
		uint32_t p_en = *(volatile uint32_t *)(SPRD_PWM_BASE + 0x58u);
		dbg_puts(" PWM2 mod=");
		dbg_hex(p_mod, 4);
		dbg_puts(" duty=");
		dbg_hex(p_duty, 4);
		dbg_puts(" en=");
		dbg_hex(p_en, 4);
	}
	dbg_puts("\n");
}

/* Called at ~250 Hz on watcher core 0x500; polls PMIC keys at ~50 Hz and battery every 2s */
static uint32_t periph_tick = 0;

static void sprd_periph_poll(void)
{
	if (!adi_online)
		return;
	periph_tick++;

	/* Service SC2730 vibrator requests at 250 Hz (4 ms latency, 1.5s hard safety cap) */
	{
		volatile struct loader_haptic *lh = (volatile struct loader_haptic *)HAPTIC_SHARED_PA;
		dcache_clean_range(HAPTIC_SHARED_PA, 64);
		uint32_t want = lh->want_on;
		if (vib_cool_ticks > 0) {
			vib_cool_ticks--;
			want = 0;
		}
		if (want) {
			if (!vib_is_on) {
				sprd_vib_set(1);
				vib_on_ticks = 1;
			} else if (++vib_on_ticks >= 375u) { /* 1.5s max continuous buzz */
				sprd_vib_set(0);
				vib_on_ticks = 0;
				vib_cool_ticks = 125u; /* 0.5s motor cooldown */
			}
		} else if (vib_is_on) {
			sprd_vib_set(0);
			vib_on_ticks = 0;
		}
	}

	/* Poll Power + Volume Up via SC2730 EIC every 5 ticks (~20 ms = 50 Hz, naturally debounced) */
	if ((periph_tick % 5u) == 0) {
		uint16_t eic = 0;
		if (adi_read16(SC2730_EIC_DATA, &eic)) {
			uint8_t pwr = ((eic ^ eic_idle_val) & SC2730_EIC_PBINT_BIT) ? 1u : 0u;
			uint8_t vu  = ((eic ^ eic_idle_val) & SC2730_EIC_VOLUP_BIT) ? 1u : 0u;
			if (pwr != pwr_prev) {
				pwr_prev = pwr;
				touch_ring_push(pwr ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP,
				    HAKIOS_BUTTON_LOCK, 0, 0);
			}
			if (vu != volup_prev) {
				volup_prev = vu;
				touch_ring_push(vu ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP,
				    HAKIOS_BUTTON_VOL_UP, 0, 0);
			}
		}
	}
	/* Poll SC2730 FGU battery every 500 ticks (~2 seconds) */
	if ((periph_tick % 500u) == 0) {
		sprd_battery_update();
	}
}

#endif /* SPRDPERIPH_H */
