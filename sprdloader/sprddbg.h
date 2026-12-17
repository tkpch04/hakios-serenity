/*
 * Debug output (ramoops console + framebuffer text console) for Redmi A5 (serenity).
 * Runs with MMU off (device memory): 32-bit/aligned accesses only, no SIMD.
 */
#ifndef SPRDDBG_H
#define SPRDDBG_H

#include <stdint.h>
#include "serenity.h"
#include "font8x16.h"

static inline uint32_t rd32(uint64_t a) { return *(volatile uint32_t *)a; }
static inline void wr32(uint64_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

/* ---- ARM Generic Timer ---- */

static inline uint64_t dbg_ticks(void)
{
	uint64_t v;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static inline uint64_t dbg_freq(void)
{
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return f ? f : 26000000u;
}

static inline void dbg_delay_us(uint32_t us)
{
	uint64_t end = dbg_ticks() + (dbg_freq() / 1000000u) * us + 1;
	while (dbg_ticks() < end) { }
}

static inline void dbg_delay_ms(uint32_t ms)
{
	uint64_t end = dbg_ticks() + (dbg_freq() / 1000u) * ms;
	while (dbg_ticks() < end) { }
}

/* ---- ramoops console (0xfffb0000, 32 KiB) ---- */

struct ramoops_hdr {
	uint32_t sig;
	uint32_t start;
	uint32_t size;
};

#define PLOG_HDR  ((volatile struct ramoops_hdr *)RAMOOPS_CONSOLE)
#define PLOG_DATA ((volatile char *)(RAMOOPS_CONSOLE + sizeof(struct ramoops_hdr)))
#define PLOG_CAP  (RAMOOPS_CONSOLE_SIZE - sizeof(struct ramoops_hdr))

static inline void plog_reset(void)
{
	PLOG_HDR->sig = RAMOOPS_SIG;
	PLOG_HDR->start = 0;
	PLOG_HDR->size = 0;
	__asm__ volatile("dmb sy" ::: "memory");
}

static inline void plog_putc(char c)
{
	uint32_t at = PLOG_HDR->start, size = PLOG_HDR->size;
	if (PLOG_HDR->sig != RAMOOPS_SIG || at >= PLOG_CAP || size > PLOG_CAP) {
		plog_reset();
		at = size = 0;
	}
	PLOG_DATA[at] = c;
	if (++at == PLOG_CAP)
		at = 0;
	if (size < PLOG_CAP)
		size++;
	PLOG_HDR->start = at;
	PLOG_HDR->size = size;
}

/* ---- Framebuffer console (0x9cf2a000, 720x1640, 32bpp) ---- */

struct fbcon {
	uint64_t base;
	uint32_t pitch, w, h;
	uint32_t x, y, top, scale;
	uint32_t fg, bg;
};

static struct fbcon fbc;

static inline void fb_px(uint32_t x, uint32_t y, uint32_t c)
{
	*(volatile uint32_t *)(fbc.base + (uint64_t)y * fbc.pitch + (uint64_t)x * 4) = c;
}

static inline void fb_rect(uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t c)
{
	if (!fbc.base)
		return;
	for (uint32_t y = y0; y < y0 + h && y < fbc.h; y++) {
		for (uint32_t x = x0; x < x0 + w && x < fbc.w; x++) {
			fb_px(x, y, c);
		}
	}
}

static inline void fbcon_init(uint64_t base, uint32_t pitch, uint32_t top, uint32_t scale)
{
	fbc.base = base;
	fbc.pitch = pitch;
	fbc.w = PANEL_W;
	fbc.h = PANEL_H;
	fbc.x = 0;
	fbc.y = fbc.top = top;
	fbc.scale = scale;
	fbc.fg = 0xffffffffu;
	fbc.bg = 0xff000000u;
}

static inline void fbcon_newline(void)
{
	uint32_t lh = 16 * fbc.scale;
	fbc.x = 0;
	fbc.y += lh;
	if (fbc.y + lh > fbc.h)
		fbc.y = fbc.top;
	fb_rect(0, fbc.y, fbc.w, lh, fbc.bg);
}

static inline void fbcon_putc(char c)
{
	uint32_t cw = 8 * fbc.scale;
	if (!fbc.base)
		return;
	if (c == '\n') {
		fbcon_newline();
		return;
	}
	if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e)
		c = '?';
	if (fbc.x + cw > fbc.w)
		fbcon_newline();
	const unsigned char *g = font8x16[(unsigned char)c - 0x20];
	for (uint32_t row = 0; row < 16 * fbc.scale; row++) {
		unsigned char bits = g[row / fbc.scale];
		for (uint32_t col = 0; col < cw; col++) {
			uint32_t bit = (bits >> (7 - (col / fbc.scale))) & 1u;
			fb_px(fbc.x + col, fbc.y + row, bit ? fbc.fg : fbc.bg);
		}
	}
	fbc.x += cw;
}

static inline void dbg_putc(char c)
{
	plog_putc(c);
	fbcon_putc(c);
}

static inline void dbg_puts(const char *s)
{
	while (*s)
		dbg_putc(*s++);
}

static inline void dbg_hex(uint64_t v, int nibs)
{
	static const char hex[] = "0123456789abcdef";
	dbg_puts("0x");
	for (int i = nibs - 1; i >= 0; i--)
		dbg_putc(hex[(v >> (i * 4)) & 0xf]);
}

static inline void dbg_dec(uint64_t v)
{
	char buf[24];
	int n = 0;
	if (v == 0) {
		dbg_putc('0');
		return;
	}
	while (v) {
		buf[n++] = (char)('0' + (v % 10));
		v /= 10;
	}
	while (n--)
		dbg_putc(buf[n]);
}

#endif /* SPRDDBG_H */
