/*
 * sprdloader: bare-metal ARM64 HakiOS / XNU boot loader for Redmi A5 (serenity, Unisoc T7250 / UMS9230E).
 *
 * Chained in front of stock Android's kernel Image inside boot_b:
 *   - Normal boot (or MARK_DONE): immediately chain-boots stock Android Linux kernel.
 *   - Armed via /dev/pmsg0 ("HAKIOS_BOOT_ONCE[:cpus=N:secs=N:extra=...]"):
 *       clears the one-shot flag, initializes framebuffer & GIC-v3, probes timer PPI 27,
 *       loads Apple's XNU kernel + ramdisk into high DRAM (0x100000000), builds the
 *       Apple DeviceTree and boot_args, starts a safety watcher core, and enters XNU at EL1.
 *   - On XNU return / panic / watcher timeout: saves XNU's log into ramoops console
 *       (0xfffb0000 -> /sys/fs/pstore/console-ramoops-0) and resets cleanly back to Android.
 */
#include <stdint.h>
#include <stddef.h>
#include "serenity.h"
#include "sprddbg.h"
#include "sdhci.h"
#include "novatek.h"
#include "sprdmali.h"
#include "sprdperiph.h"
#include "sprdaudio.h"
#include "sprdwcn.h"
#include "identity.h"

#define KERNEL_VIRT_BASE    0xfffffff004000000ULL
#define XNU_SLIDE           (XNU_PHYS_BASE - KERNEL_VIRT_BASE)
#define PAGE_SIZE_MAX       0x4000ULL

#ifndef XNU_CORES
#define XNU_CORES           7
#endif
#ifndef XNU_VERBOSE
#define XNU_VERBOSE         0
#endif
#ifndef XNU_RETURN_AFTER
#define XNU_RETURN_AFTER    "90"
#endif
#ifndef XNU_WATCH_SECONDS
#define XNU_WATCH_SECONDS   120
#endif
#ifndef XNU_EXTRA_ARGS
#define XNU_EXTRA_ARGS      "cpus=7"
#endif
#ifndef XNU_SERIAL
#define XNU_SERIAL          "HAKIOS00SERENITY"
#endif

/* ---- RDWBLOCK shared-memory storage protocol (matches hakios.ufs.c) ---- */
#define BLOCK_MAGIC         0x4b434f4c42574452ULL /* "RDWBLOCK" */
#define BLOCK_VERSION       3u
#define BLOCK_MAX_PARTS     160
#define BLOCK_OP_READ       0u
#define BLOCK_OP_WRITE      1u
#define BLOCK_OP_WRITE_FAST 2u
#define BLOCK_OP_FLUSH      3u
#define BLOCK_CAN_FAST      1u

struct loader_block_part {
	char name[36];
	uint32_t block_size;
	uint64_t blocks;
	uint64_t start_lba;
	uint16_t unit;
	uint8_t lun;
	uint8_t flags;
	uint32_t reserved;
};

struct loader_block {
	uint64_t magic;
	uint32_t version, size;
	uint32_t parts, buffer_size;
	uint64_t buffer_pa;
	uint32_t write_part_plus_one;
	uint32_t write_caps;
	uint64_t write_first;
	struct {
		volatile uint32_t request;
		uint32_t part;
		uint64_t lba, count;
		uint32_t op;
		uint32_t reserved;
	} ask __attribute__((aligned(128)));
	struct {
		volatile uint32_t answered;
		uint32_t reserved;
		int64_t status;
		uint64_t served, failed, bytes, ticks;
	} answer __attribute__((aligned(128)));
	struct loader_block_part part[BLOCK_MAX_PARTS] __attribute__((aligned(128)));
	struct {
		uint64_t hc_pa;
		uint64_t area_pa;
		uint32_t area_size, ucd_offset, ucd_size, slots;
		uint32_t uefi_utrlba, uefi_utrlbau;
	} native __attribute__((aligned(128)));
	struct {
		volatile uint32_t take_back;
	} loader_native __attribute__((aligned(128)));
	struct {
		volatile uint32_t list_in;
		uint32_t switched_in, switched_out;
		volatile uint32_t cnr_at_switch;
	} kernel_native __attribute__((aligned(128)));
};

_Static_assert(__builtin_offsetof(struct loader_block, ask) == 128, "loader_block.ask");
_Static_assert(sizeof(struct loader_block) <= 0x4000, "loader_block fits UFS_PAGE");

static volatile uint32_t ufs_server_enabled __attribute__((aligned(64)));

#if XNU_VERBOSE
#define XNU_BOOT_ARGS       "debug=0x8 serial=3 rd=md0 -v " XNU_EXTRA_ARGS " loader_return_after=" XNU_RETURN_AFTER
#else
#define XNU_BOOT_ARGS       "debug=0x8 serial=3 rd=md0 " XNU_EXTRA_ARGS " loader_return_after=" XNU_RETURN_AFTER
#endif

#define MARK_RUNNING        0x4e52584eu /* "NXRN" */
#define MARK_DONE           0x4e44584eu /* "NXDN" */

#define MH_MAGIC_64         0xfeedfacfu
#define LC_SEGMENT_64       0x19
#define LC_SYMTAB           0x2
#define LC_UNIXTHREAD       0x5
#define PAYLOAD_MAGIC       0x50554e58u /* "XNUP" */

struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

#define BOOT_LINE_LENGTH 608

struct boot_args {
	uint16_t revision;
	uint16_t version;
	uint64_t virtBase;
	uint64_t physBase;
	uint64_t memSize;
	uint64_t topOfKernelData;
	struct boot_video video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char commandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags;
	uint64_t memSizeActual;
};

_Static_assert(__builtin_offsetof(struct boot_args, virtBase) == 8, "boot_args.virtBase");
_Static_assert(__builtin_offsetof(struct boot_args, physBase) == 16, "boot_args.physBase");
_Static_assert(__builtin_offsetof(struct boot_args, video) == 40, "boot_args.video");
_Static_assert(__builtin_offsetof(struct boot_args, deviceTreeP) == 96, "boot_args.deviceTreeP");
_Static_assert(__builtin_offsetof(struct boot_args, commandLine) == 108, "boot_args.commandLine");
_Static_assert(__builtin_offsetof(struct boot_args, bootFlags) == 720, "boot_args.bootFlags");

struct mach_header_64 {
	uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};

struct load_command {
	uint32_t cmd, cmdsize;
};

struct segment_command_64 {
	uint32_t cmd, cmdsize;
	char segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};

struct symtab_command {
	uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize;
};

struct nlist_64 {
	uint32_t n_strx;
	uint8_t n_type, n_sect;
	uint16_t n_desc;
	uint64_t n_value;
};

struct payload_header {
	uint32_t magic;
	uint32_t size;
};

struct payload_entry {
	char name[16];
	uint32_t size;
	uint32_t reserved;
};

struct payload_info {
	const uint8_t *kernel;
	uint32_t kernel_size;
	const uint8_t *ramdisk;
	uint32_t ramdisk_size;
	const char *cmdline;
	uint32_t cmdline_size;
};

struct xnu_syms {
	uint64_t stub_slot, vc_colors, log, log_len, log_ring_at, log_wrapped,
	    panic_str, panic_args, msgbufp, cpu_ttep, live,
	    uart_init, uart_tx_ready, uart_tx_data, uart_rx_ready, uart_putc, uart_putc_options, log_putc,
	    nprocs, tasks_count, initproc, gic_cpu_init, low_reset_vec, psci_start_cpu,
	    goodix_init, ml_io_map_unmappable, thread_call_allocate, thread_call_enter_delayed,
	    clock_interval_to_deadline, hakios_touch_post;
};

struct dt_writer {
	uint8_t *base, *cur;
	uint32_t *counts[16];
	int depth;
};

extern char _start[];
extern char chain_stub[], chain_stub_end[];
extern char el2_to_el1_secondary_stub[], el2_to_el1_secondary_stub_end[];
extern char xnu_touch_stub[], xnu_touch_ptrs[], xnu_touch_stub_end[];
extern char xnu_return_stub[];
extern void drop_to_el1(void);
extern void jump_to_kernel(uint64_t entry_pa, uint64_t boot_args_pa);
extern void psci_system_reset(void);
extern int64_t psci_cpu_on(uint64_t mpidr, uint64_t entry, uint64_t context);
extern void __attribute__((noreturn)) psci_cpu_off(void);
extern void watcher_entry(void);
extern void mmu_on(uint64_t l1_table);
extern void dcache_clean_range(uint64_t va, uint64_t len);
extern uint64_t irq_wait(uint64_t until_ticks);

static struct xnu_syms xsyms;
uint64_t xnu_fp[4];
static volatile uint64_t xnu_back __attribute__((aligned(64)));
uint64_t irq_count, irq_intid;
static uint64_t uboot_dtb;

static uint32_t runtime_cpus = 0;
static uint32_t runtime_secs = 0;
static int runtime_secs_set = 0;
static int runtime_audtest = 0;
static char runtime_extra_args[256];
static char runtime_cmdline[BOOT_LINE_LENGTH];

/* ---- Freestanding string/mem helpers ---- */

void *memset(void *dst, int c, size_t n)
{
	uint8_t *p = (uint8_t *)dst;
	while (n--)
		*p++ = (uint8_t)c;
	return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	while (n--)
		*d++ = *s++;
	return dst;
}

size_t strlen(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	return n;
}

int strcmp(const char *s1, const char *s2)
{
	while (*s1 && *s1 == *s2) {
		s1++;
		s2++;
	}
	return (unsigned char)*s1 - (unsigned char)*s2;
}

static int memcmp_n(const volatile void *a, const void *b, size_t n)
{
	const volatile uint8_t *pa = (const volatile uint8_t *)a;
	const uint8_t *pb = (const uint8_t *)b;
	for (size_t i = 0; i < n; i++) {
		if (pa[i] != pb[i])
			return (int)pa[i] - (int)pb[i];
	}
	return 0;
}

static void out(const char *s) { dbg_puts(s); }
static void out_hex(uint64_t v) { dbg_hex(v, v > 0xffffffffULL ? 16 : 8); }
static void out_dec(uint64_t v) { dbg_dec(v); }

/* ---- Run marker in high DRAM (3 copies) ---- */

static void marker_set(uint32_t v)
{
	volatile uint32_t *m = (volatile uint32_t *)MARKER_PA;
	m[0] = v;
	m[16] = v;
	m[32] = v;
	dcache_clean_range(MARKER_PA, 192);
}

static uint32_t marker_get(void)
{
	volatile uint32_t *m = (volatile uint32_t *)MARKER_PA;
	uint32_t a = m[0], b = m[16], c = m[32];
	if (a == b || a == c)
		return a;
	if (b == c)
		return b;
	return 0;
}

static void plog_flush(void)
{
	dcache_clean_range(RAMOOPS_BASE, RAMOOPS_SIZE);
	dcache_clean_range(MARKER_PA, 192);
}

static void __attribute__((noreturn)) reset_board(void)
{
	/* Restore PMIC WDT (0x0048) + set SC2730_RST_STATUS (0x1bac) = HWRST_STATUS_NORMAL (0x40)
	 * so ATF PSCI_SYSTEM_RESET & U-Boot reboot straight into Android even on USB! */
	if (adi_online) {
		uint16_t rst = 0;
		adi_write16(0x0060u, 0xe551u); /* WDG_LOCK unlock */
		adi_write16(0x0048u, 0x000au); /* restore U-Boot WDG_CTRL */
		adi_write16(0x0060u, 0x0000u); /* WDG_LOCK lock */
		if (adi_read16(SC2730_RST_STATUS, &rst)) {
			adi_write16(SC2730_RST_STATUS, (uint16_t)((rst & ~0xffu) | HWRST_STATUS_NORMAL));
			adi_read16(SC2730_RST_STATUS, &rst); /* barrier: wait for ADI write to land */
		}
		dbg_delay_ms(2);
	}
	plog_flush();
	psci_system_reset();
	/* Fallback: SC2730 direct hardware soft-reset (ums512_data: 0x1bf8|=0x10, 0x1824|=0x1) */
	if (adi_online) {
		uint16_t v = 0;
		if (adi_read16(0x1bf8u, &v))
			adi_write16(0x1bf8u, (uint16_t)(v | 0x0010u));
		if (adi_read16(0x1824u, &v))
			adi_write16(0x1824u, (uint16_t)(v | 0x0001u));
	}
	for (;;)
		__asm__ volatile("wfe");
}

/* ---- Chain back to stock Android kernel ---- */

static void __attribute__((noreturn)) chain_android(void)
{
	uint64_t load_pa = (uint64_t)_start;
	const volatile uint64_t *hdr = (const volatile uint64_t *)load_pa;
	const volatile uint32_t *img = (const volatile uint32_t *)(load_pa + CHAIN_OFFSET);
	uint64_t image_size = (hdr[5] + 7) & ~7ULL; /* res2 */

	marker_set(0);
	if (image_size == 0 || img[14] != 0x644d5241u) { /* "ARM\x64" */
		out("ERROR: no Android kernel at CHAIN_OFFSET, resetting\n");
		dbg_delay_ms(3000);
		reset_board();
	}
	plog_flush();

	volatile uint32_t *dst = (volatile uint32_t *)CHAIN_STUB_PA;
	const volatile uint32_t *src = (const volatile uint32_t *)chain_stub;
	for (uint64_t i = 0; i < (uint64_t)(chain_stub_end - chain_stub) / 4; i++)
		dst[i] = src[i];
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");

	void (*stub)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) = (void *)CHAIN_STUB_PA;
	stub(uboot_dtb, load_pa, (uint64_t)img, image_size, load_pa);
	__builtin_unreachable();
}

static void gic_quiesce_for_android(void)
{
	/* Mask timers and GIC-v3 CPU interface before handing off to Android Linux */
	__asm__ volatile(
		"msr daifset, #0xf\n"
		"mov x0, #2\n"
		"msr cntv_ctl_el0, x0\n"
		"msr cntp_ctl_el0, x0\n"
		"msr ICC_IGRPEN1_EL1, xzr\n"
		"isb\n"
		::: "x0", "memory");
	wr32(GICR_SGI + 0x180, 0xffffffffu); /* ICENABLER0 */
	wr32(GICR_SGI + 0x280, 0xffffffffu); /* ICPENDR0 */
	wr32(GICR_SGI + 0x380, 0xffffffffu); /* ICACTIVER0 */
	wr32(GIC_DIST_BASE + 0x0000, rd32(GIC_DIST_BASE + 0x0000) & ~3u);
	while (rd32(GIC_DIST_BASE + 0x0000) & (1u << 31)) { }
	__asm__ volatile("dsb sy; isb" ::: "memory");
}

void loader_fault(uint64_t vec, uint64_t esr, uint64_t elr, uint64_t far)
{
	fbc.fg = 0xffff4040u;
	out("\n*** sprdloader fault: vec=");
	out_hex(vec);
	out(" ESR=");
	out_hex(esr);
	out(" ELR=");
	out_hex(elr);
	out(" FAR=");
	out_hex(far);
	out("\n");
	marker_set(MARK_DONE);
	plog_flush();
	dbg_delay_ms(2000);
	reset_board();
}

/* ---- One-shot trigger via Android /dev/pmsg0 (ramoops) ---- */

static const char boot_xnu_flag[] = "HAKIOS_BOOT_ONCE";

static int pmsg_scan_zone(uint64_t zone_pa, uint32_t zone_sz, const char *flag, uint32_t n)
{
	volatile struct ramoops_hdr *h = (volatile struct ramoops_hdr *)zone_pa;
	volatile char *d = (volatile char *)(zone_pa + sizeof(struct ramoops_hdr));
	uint32_t cap = zone_sz - sizeof(struct ramoops_hdr);
	int found = 0;

	if (h->sig != RAMOOPS_SIG)
		return 0;

	for (uint32_t at = 0; at + n <= cap; at++) {
		uint32_t k = 0;
		while (k < n && d[at + k] == flag[k])
			k++;
		if (k == n) {
			uint32_t p = at + n;
			uint32_t wipe_end = p;

			/* Optional params: :cpus=N:secs=N:extra=... */
			if (p < cap && d[p] == ':') {
				uint32_t end = p;
				while (end < cap && d[end] != '\r' && d[end] != '\n' && d[end] != '\0')
					end++;
				wipe_end = end;
				uint32_t cur = p + 1;
				while (cur < end) {
					uint32_t next = cur;
					while (next < end && d[next] != ':')
						next++;
					uint32_t plen = next - cur;
					if (plen >= 5 && memcmp_n(&d[cur], "cpus=", 5) == 0) {
						uint32_t val = 0;
						for (uint32_t i = cur + 5; i < next; i++)
							if (d[i] >= '0' && d[i] <= '9')
								val = val * 10 + (uint32_t)(d[i] - '0');
						if (val >= 1 && val <= 7)
							runtime_cpus = val;
					} else if (plen >= 5 && memcmp_n(&d[cur], "secs=", 5) == 0) {
						uint32_t val = 0;
						for (uint32_t i = cur + 5; i < next; i++)
							if (d[i] >= '0' && d[i] <= '9')
								val = val * 10 + (uint32_t)(d[i] - '0');
						runtime_secs = val;
						runtime_secs_set = 1;
					} else if (plen == 7 && memcmp_n(&d[cur], "audtest", 7) == 0) {
						runtime_audtest = 1;
					} else if (plen >= 6 && memcmp_n(&d[cur], "extra=", 6) == 0) {
						uint32_t elen = next - (cur + 6);
						if (elen >= sizeof(runtime_extra_args))
							elen = sizeof(runtime_extra_args) - 1;
						for (uint32_t i = 0; i < elen; i++)
							runtime_extra_args[i] = d[cur + 6 + i];
						runtime_extra_args[elen] = '\0';
					}
					cur = next + 1;
				}
			}

			/* Wipe one-shot flag immediately */
			for (k = at; k < wipe_end; k++)
				d[k] = '-';
			dcache_clean_range(zone_pa, zone_sz);
			found = 1;
		}
	}
	return found;
}

static int xnu_requested(void)
{
	/* Check expected pmsg zone first, then scan all 32 KiB ramoops slots just in case */
	if (pmsg_scan_zone(RAMOOPS_PMSG, RAMOOPS_PMSG_SIZE, boot_xnu_flag, sizeof(boot_xnu_flag) - 1))
		return 1;
	for (uint64_t pa = RAMOOPS_BASE; pa < RAMOOPS_BASE + RAMOOPS_SIZE; pa += 0x8000u) {
		if (pa == RAMOOPS_PMSG)
			continue;
		if (pmsg_scan_zone(pa, 0x8000u, boot_xnu_flag, sizeof(boot_xnu_flag) - 1))
			return 1;
	}
	return 0;
}

/* ---- Payload & Mach-O symbol resolution ---- */

static uint64_t kva_to_pa(uint64_t va)
{
	return va + XNU_SLIDE;
}

static const struct payload_header *payload_find(void)
{
	const volatile uint64_t *hdr = (const volatile uint64_t *)_start;
	uint64_t off = hdr[6]; /* res3 */
	const struct payload_header *ph = (const struct payload_header *)((uint64_t)_start + off);
	if (off == 0 || (off & 15) || ph->magic != PAYLOAD_MAGIC)
		return NULL;
	return ph;
}

static int parse_payload(struct payload_info *pi)
{
	const struct payload_header *ph = payload_find();
	memset(pi, 0, sizeof(*pi));
	if (!ph)
		return 0;
	const uint8_t *p = (const uint8_t *)(ph + 1), *pend = p + ph->size;
	while (p + sizeof(struct payload_entry) <= pend) {
		const struct payload_entry *e = (const struct payload_entry *)p;
		if (e->name[0] == 0)
			break;
		if (strcmp(e->name, "kernel") == 0) {
			pi->kernel = p + sizeof(*e);
			pi->kernel_size = e->size;
		} else if (strcmp(e->name, "ramdisk") == 0) {
			pi->ramdisk = p + sizeof(*e);
			pi->ramdisk_size = e->size;
		} else if (strcmp(e->name, "cmdline") == 0) {
			pi->cmdline = (const char *)(p + sizeof(*e));
			pi->cmdline_size = e->size;
		}
		p += sizeof(*e) + ((e->size + 15) & ~15u);
	}
	return pi->kernel != NULL && ((const struct mach_header_64 *)pi->kernel)->magic == MH_MAGIC_64;
}

static void find_syms(const uint8_t *kernel, struct xnu_syms *s)
{
	static const char *const names[] = {
		"_loader_stub_slot", "_vc_colors", "_loader_log", "_loader_log_len",
		"_loader_log_ring_at", "_loader_log_wrapped", "_debugger_panic_str",
		"_debugger_panic_args", "_msgbufp", "_cpu_ttep", "_loader_live",
		"_vmapple_uart_init", "_vmapple_uart_transmit_ready", "_vmapple_uart_transmit_data",
		"_vmapple_uart_receive_ready", "_uart_putc", "_uart_putc_options",
		"_loader_log_putc", "_nprocs", "_tasks_count", "_initproc",
		"_gic_v3_irq_cpu_init", "_LowResetVectorBase", "_psci_smp_start_cpu",
		"_hakios_goodix_init", "_ml_io_map_unmappable", "_thread_call_allocate",
		"_thread_call_enter_delayed", "_clock_interval_to_deadline", "_hakios_touch_post",
	};
	_Static_assert(sizeof(struct xnu_syms) == sizeof(names), "xnu_syms mismatch");
	uint64_t *slots = (uint64_t *)s;
	const struct mach_header_64 *mh = (const struct mach_header_64 *)kernel;
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	const struct symtab_command *st = NULL;

	memset(s, 0, sizeof(*s));
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		if (lc->cmd == LC_SYMTAB)
			st = (const void *)lc;
	}
	if (!st)
		return;
	const struct nlist_64 *sym = (const struct nlist_64 *)(kernel + st->symoff);
	const char *strs = (const char *)(kernel + st->stroff);
	for (uint32_t i = 0; i < st->nsyms; i++) {
		const char *n = strs + sym[i].n_strx;
		if (n[0] != '_')
			continue;
		for (unsigned k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
			if (!slots[k] && strcmp(n, names[k]) == 0)
				slots[k] = sym[i].n_value;
		}
	}
}

/* ---- Apple DeviceTree + CHRP NVRAM builder ---- */

static void dt_prop(struct dt_writer *w, const char *name, const void *data, uint32_t len)
{
	memset(w->cur, 0, 32);
	memcpy(w->cur, name, strlen(name));
	*(volatile uint32_t *)(w->cur + 32) = len;
	memset(w->cur + 36, 0, (len + 3) & ~3u);
	memcpy(w->cur + 36, data, len);
	w->cur += 36 + ((len + 3) & ~3u);
	w->counts[w->depth - 1][0]++;
}

static void dt_prop_str(struct dt_writer *w, const char *name, const char *value)
{
	dt_prop(w, name, value, (uint32_t)strlen(value) + 1);
}

static void dt_prop_u32(struct dt_writer *w, const char *name, uint32_t value)
{
	dt_prop(w, name, &value, sizeof(value));
}

static void dt_prop_u64(struct dt_writer *w, const char *name, uint64_t value)
{
	dt_prop(w, name, &value, sizeof(value));
}

static void dt_prop_padded(struct dt_writer *w, const char *name, const char *value, uint32_t size)
{
	uint8_t field[64];
	memset(field, 0, sizeof(field));
	memcpy(field, value, strlen(value));
	dt_prop(w, name, field, size);
}

static void dt_begin(struct dt_writer *w, const char *name)
{
	if (w->depth > 0)
		w->counts[w->depth - 1][1]++;
	w->counts[w->depth++] = (uint32_t *)w->cur;
	memset(w->cur, 0, 8);
	w->cur += 8;
	dt_prop_str(w, "name", name);
}

static void dt_end(struct dt_writer *w) { w->depth--; }

static int dt_streq(const char *a, const char *b)
{
	while (*a && *a == *b) { a++; b++; }
	return *a == *b;
}

static void dt_identity(struct dt_writer *w, const struct identity_prop *props, uint32_t count, const unsigned char *data)
{
	for (uint32_t i = 0; i < count; i++) {
		/* Match xnuloader/loader.c: override iPhone X "P3" gamut with "sRGB" so WebKit/Safari
		 * draws 8-bit BGRA tiles instead of 10-bit w30r/b3a8 (which otherwise render black!). */
		if (dt_streq(props[i].name, "artwork-display-gamut")) {
			dt_prop(w, props[i].name, "sRGB", 5);
			continue;
		}
		dt_prop(w, props[i].name, data + props[i].offset, props[i].length);
	}
}

#define NVRAM_BANK_SIZE 0x2000u
static uint8_t nvram_image[NVRAM_BANK_SIZE];

static void nvram_chrp_header(uint8_t *h, uint8_t sig, uint32_t bytes, const char *name)
{
	uint16_t blocks = (uint16_t)(bytes / 16), sum;
	memset(h, 0, 16);
	h[0] = sig;
	h[2] = (uint8_t)blocks;
	h[3] = (uint8_t)(blocks >> 8);
	memcpy(h + 4, name, strlen(name));
	sum = h[0];
	for (int i = 2; i < 16; i++)
		sum += h[i];
	while (sum > 0xff)
		sum = (sum & 0xff) + (sum >> 8);
	h[1] = (uint8_t)sum;
}

static void build_nvram_image(uint8_t *image)
{
	uint32_t lo = 1, hi = 0, generation = 1;
	memset(image, 0, NVRAM_BANK_SIZE);
	nvram_chrp_header(image, 0x5a, 0x20, "nvram");
	nvram_chrp_header(image + 0x20, 0x70, NVRAM_BANK_SIZE - 0x20, "common");
	memcpy(image + 20, &generation, 4);
	for (uint32_t i = 20; i < NVRAM_BANK_SIZE; i++) {
		lo = (lo + image[i]) % 65521;
		hi = (hi + lo) % 65521;
	}
	uint32_t adler = (hi << 16) | lo;
	memcpy(image + 16, &adler, 4);
}

static uint32_t build_device_tree(uint64_t dt_pa, uint64_t rd_pa, uint64_t rd_size, uint64_t rd1_pa, uint64_t rd1_size)
{
	struct dt_writer w = { .base = (uint8_t *)dt_pa, .cur = (uint8_t *)dt_pa, .depth = 0 };
	uint64_t cntfrq = dbg_freq();
	uint8_t seed[64];
	for (unsigned i = 0; i < sizeof(seed); i++)
		seed[i] = (uint8_t)(dbg_ticks() >> (i & 7)) ^ (uint8_t)(i * 37);

	dt_begin(&w, "device-tree");
	dt_identity(&w, identity_root, sizeof(identity_root) / sizeof(identity_root[0]), identity_root_data);
	dt_prop_str(&w, "platform-name", "t8015");
	dt_prop_padded(&w, "serial-number", XNU_SERIAL, 32);
	dt_prop_padded(&w, "mlb-serial-number", XNU_SERIAL "MLB", 32);
	dt_prop_padded(&w, "model-number", "MQAC2", 32);
	dt_prop_padded(&w, "region-info", "LL/A", 32);
	dt_prop_padded(&w, "regulatory-model-number", "A1865", 32);
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);

	dt_begin(&w, "chosen");
	dt_prop_str(&w, "darwin-board", "serenity");
	dt_prop(&w, "random-seed", seed, sizeof(seed));
	dt_prop_u64(&w, "dram-base", XNU_PHYS_BASE);
	dt_prop_u64(&w, "dram-size", XNU_MEM_SIZE);
	dt_prop_u32(&w, "debug-enabled", 1);
	dt_prop_u32(&w, "display-scale", 3);
	dt_prop_u32(&w, "display-rotation", 0);
	dt_prop_str(&w, "psci-method", "smc");
	static const uint8_t wifi_mac[6] = { 0x02, 0x53, 0x52, 0x4e, 0x00, 0x01 };
	static const uint8_t bt_mac[6] = { 0x02, 0x53, 0x52, 0x4e, 0x00, 0x02 };
	static const uint8_t manifest_hash[48] = { 's', 'e', 'r', 'e', 'n', 'i', 't', 'y' };
	static const uint8_t no_behavior[16];
	dt_prop_u64(&w, "unique-chip-id", 0x000053524e30001ULL);
	dt_prop_u32(&w, "chip-id", 0x8015);
	dt_prop_u32(&w, "board-id", 0x06);
	dt_prop(&w, "mac-address-wifi0", wifi_mac, sizeof(wifi_mac));
	dt_prop(&w, "mac-address-bluetooth0", bt_mac, sizeof(bt_mac));
	dt_prop(&w, "boot-manifest-hash", manifest_hash, sizeof(manifest_hash));
	dt_prop(&w, "software-behavior", no_behavior, sizeof(no_behavior));
	dt_prop_str(&w, "firmware-version", "iBoot-8422.100.650");
	dt_prop_u32(&w, "certificate-production-status", 1);
	dt_prop_u32(&w, "certificate-security-mode", 1);
	dt_prop_u32(&w, "effective-production-status-ap", 1);
	dt_prop_u32(&w, "effective-security-mode-ap", 1);
	dt_prop_u32(&w, "secure-boot", 1);
	dt_prop_u32(&w, "production-cert", 1);
	dt_prop_u32(&w, "development-cert", 0);
	dt_prop_u32(&w, "embedded-panic-log-size", PANIC_LOG_SIZE);
	build_nvram_image(nvram_image);
	dt_prop_u32(&w, "nvram-bank-size", NVRAM_BANK_SIZE);
	dt_prop_u32(&w, "nvram-bank-count", 1);
	dt_prop_u32(&w, "nvram-current-bank", 0);
	dt_prop(&w, "nvram-proxy-data", nvram_image, sizeof(nvram_image));

	dt_begin(&w, "memory-map");
	if (rd_size != 0) {
		uint64_t rd_reg[2] = { rd_pa, rd_size };
		dt_prop(&w, "RAMDisk", rd_reg, sizeof(rd_reg));
	}
	if (rd1_size != 0) {
		uint64_t rd1_reg[2] = { rd1_pa, rd1_size };
		dt_prop(&w, "RAMDisk1", rd1_reg, sizeof(rd1_reg));
	}
	dt_end(&w);
	dt_end(&w); /* chosen */

	dt_begin(&w, "defaults");
	dt_prop_u32(&w, "kern.vm_compressor", 2);
	dt_end(&w);

	dt_begin(&w, "product");
	dt_identity(&w, identity_product, sizeof(identity_product) / sizeof(identity_product[0]), identity_product_data);
	dt_begin(&w, "haptics");
	dt_identity(&w, identity_haptics, sizeof(identity_haptics) / sizeof(identity_haptics[0]), identity_haptics_data);
	dt_end(&w);
	dt_end(&w);

	dt_begin(&w, "options");
	dt_end(&w);

	uint64_t pram_reg[2] = { PANIC_LOG_BASE, PANIC_LOG_SIZE };
	memset((void *)PANIC_LOG_BASE, 0, PANIC_LOG_SIZE);
	dt_begin(&w, "pram");
	dt_prop(&w, "reg", pram_reg, sizeof(pram_reg));
	dt_end(&w);

	dt_begin(&w, "cpus");
	uint32_t active_cpus = (runtime_cpus >= 1 && runtime_cpus <= 7) ? runtime_cpus : XNU_CORES;
	for (uint32_t i = 0; i < active_cpus; i++) {
		char name[5] = { 'c', 'p', 'u', (char)('0' + i), 0 };
		uint32_t mpidr = core_mpidr[i];
		dt_begin(&w, name);
		dt_prop_str(&w, "device_type", "cpu");
		dt_prop_str(&w, "state", i == 0 ? "running" : "waiting");
		dt_prop_u32(&w, "reg", mpidr);
		dt_prop_u32(&w, "cpu-id", i);
		dt_prop_u64(&w, "timebase-frequency", cntfrq);
		dt_prop_u64(&w, "fixed-frequency", cntfrq);
		dt_prop_u64(&w, "clock-frequency", (mpidr >= 0x600) ? CPU_CLOCK_BIG : CPU_CLOCK_LITTLE);
		dt_prop_u64(&w, "bus-frequency", 100000000ULL);
		dt_prop_u64(&w, "memory-frequency", 100000000ULL);
		dt_prop_u64(&w, "peripheral-frequency", 24000000ULL);
		if (mpidr < 0x600)
			dt_prop_u32(&w, "small-core", 1);
		dt_end(&w);
	}
	dt_end(&w);

	dt_begin(&w, "arm-io");
	dt_prop_str(&w, "device_type", "serenity");
	uint64_t ranges[3] = { 0, ARMIO_BASE, ARMIO_SIZE };
	dt_prop(&w, "ranges", ranges, sizeof(ranges));
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);

	dt_begin(&w, "gic");
	dt_prop_str(&w, "device_type", "interrupt-controller");
	dt_prop_str(&w, "compatible", "arm,gic-v3");
	uint64_t gic_reg[4] = {
		GIC_DIST_BASE - ARMIO_BASE, GIC_DIST_SIZE,
		GIC_CPU_BASE - ARMIO_BASE, GIC_CPU_SIZE
	};
	dt_prop(&w, "reg", gic_reg, sizeof(gic_reg));
	dt_end(&w);

	dt_begin(&w, "uart0");
	dt_prop_str(&w, "device_type", "uart");
	dt_prop_str(&w, "compatible", "arm,pl011");
	uint64_t uart_reg[2] = { UART1_BASE - ARMIO_BASE, 0x1000 };
	dt_prop(&w, "reg", uart_reg, sizeof(uart_reg));
	dt_prop_u32(&w, "boot-console", 1);
	dt_end(&w);

	dt_end(&w); /* arm-io */
	dt_end(&w); /* device-tree */
	return (uint32_t)(w.cur - w.base);
}

/* ---- GIC-v3 & Timer probe ---- */

static void gic_fix_eoimode(void)
{
	uint64_t sre, ctlr;
	__asm__ volatile("mrs %0, ICC_SRE_EL1" : "=r"(sre));
	if (!(sre & 1)) {
		__asm__ volatile("msr ICC_SRE_EL1, %0; isb" : : "r"(sre | 1ULL));
	}
	__asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr));
	out("ICC_CTLR_EL1=");
	out_hex(ctlr);
	if (ctlr & 2) {
		__asm__ volatile("msr ICC_CTLR_EL1, %0; isb" : : "r"(ctlr & ~2ULL));
		__asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr));
		out(" -> cleared EOImode: ");
		out_hex(ctlr);
	}
	out("\n");
}

static void timer_probe(void)
{
	uint64_t now, f = dbg_freq();
	uint32_t gicd_ctlr = rd32(GIC_DIST_BASE + 0x0000);
	uint32_t gicr_waker = rd32(GIC_CPU_BASE + 0x0014);
	out("GIC-v3: GICD_CTLR=");
	out_hex(gicd_ctlr);
	out(" GICR_WAKER=");
	out_hex(gicr_waker);
	out("\n");

	/* Wake GICR0 if asleep and enable GICD Group 1 NS */
	if (gicr_waker & 2u) {
		wr32(GIC_CPU_BASE + 0x0014, gicr_waker & ~2u);
		while (rd32(GIC_CPU_BASE + 0x0014) & 4u) { }
	}
	wr32(GIC_DIST_BASE + 0x0000, gicd_ctlr | 0x12u); /* ARE_NS | EnableGrp1NS */
	while (rd32(GIC_DIST_BASE + 0x0000) & (1u << 31)) { }
	/* Prepare ICC for Group 1 NS */
	__asm__ volatile("msr ICC_PMR_EL1, %0; msr ICC_BPR1_EL1, xzr; msr ICC_IGRPEN1_EL1, %1; isb"
	    : : "r"(0xf0ULL), "r"(1ULL));

	/* Enable virtual timer PPI 27 */
	uint32_t ppi = 27;
	wr32(GICR_SGI + 0x080, rd32(GICR_SGI + 0x080) | (1u << ppi));
	wr32(GICR_SGI + 0xd00, rd32(GICR_SGI + 0xd00) & ~(1u << ppi));
	*(volatile uint8_t *)(GICR_SGI + 0x400 + ppi) = 0xa0;
	wr32(GICR_SGI + 0x380, 1u << ppi);
	wr32(GICR_SGI + 0x100, 1u << ppi);

	irq_count = 0;
	irq_intid = 0;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(now));
	__asm__ volatile("msr cntv_cval_el0, %0; msr cntv_ctl_el0, %1; isb" : : "r"(now + f / 20), "r"(1ULL));
	irq_wait(now + f / 5);

	out("timer probe PPI 27: irqs=");
	out_dec(irq_count);
	out(" intid=");
	out_dec(irq_intid);
	out("\n");

	/* Clean up so XNU starts with clean timer & GICR state */
	__asm__ volatile("msr cntv_ctl_el0, %0; msr cntp_ctl_el0, %0; isb" : : "r"(2ULL));
	wr32(GICR_SGI + 0x180, 1u << ppi);
	wr32(GICR_SGI + 0x280, 1u << ppi);
	wr32(GICR_SGI + 0x380, 1u << ppi);
	__asm__ volatile("msr ICC_IGRPEN1_EL1, xzr; isb");
	__asm__ volatile("dsb sy; isb");
}

/* ---- Save XNU log into 32 KiB ramoops console (head + tail) ---- */

static int line_has_substr(const volatile char *line, uint64_t len, const char *sub)
{
	uint64_t slen = strlen(sub);
	if (slen == 0 || len < slen)
		return 0;
	for (uint64_t i = 0; i + slen <= len; i++) {
		uint64_t j = 0;
		while (j < slen && line[i + j] == sub[j])
			j++;
		if (j == slen)
			return 1;
	}
	return 0;
}

static int line_is_interesting(const volatile char *line, uint64_t len)
{
	static const char *const keys[] = {
		"mali:", "HakiosPanfrost", "hakios-gl", "hakios:", "panfrost",
		"OSMesa", "MiniIOMobileFramebuffer", "userabort", "battery:",
		"PERIPH", "dlopen", "EXC_", "panic", "Assertion", "abort"
	};
	for (unsigned k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
		if (line_has_substr(line, len, keys[k]))
			return 1;
	}
	return 0;
}

static void save_xnu_log(const volatile char *buf, uint64_t len)
{
	/* Keep 4 KiB head + up to 12 KiB filtered GPU/GL/backboardd lines + 10 KiB tail. */
	const uint64_t head_sz = 4 * 1024;
	const uint64_t mid_max = 12 * 1024;
	const uint64_t tail_sz = 10 * 1024;
	const uint64_t max_save = head_sz + mid_max + tail_sz;

	if (len > 4 * 1024 * 1024)
		len = 0;

	/* Scan for "\n--- kernel message buffer ---" so userland stdout isn't pushed out by msgbuf dump */
	const char *needle = "--- kernel message buffer ---";
	uint64_t eff_len = len;
	if (len > max_save) {
		for (uint64_t i = 0; i + 30 < len; i++) {
			if (buf[i] == '-' && buf[i + 1] == '-' && buf[i + 2] == '-' && buf[i + 3] == ' ') {
				int match = 1;
				for (uint64_t j = 0; needle[j]; j++) {
					if (buf[i + j] != needle[j]) {
						match = 0;
						break;
					}
				}
				if (match && i > 1024) {
					eff_len = i;
					break;
				}
			}
		}
	}

	if (eff_len <= max_save) {
		for (uint64_t i = 0; i < eff_len; i++) {
			char c = buf[i];
			if (c)
				plog_putc(c);
		}
	} else {
		for (uint64_t i = 0; i < head_sz; i++) {
			char c = buf[i];
			if (c)
				plog_putc(c);
		}
		const char *mid_hdr = "\n... [filtered middle: mali/gl/hakios/backboardd] ...\n";
		while (*mid_hdr)
			plog_putc(*mid_hdr++);
		uint64_t mid_end = eff_len - tail_sz;
		uint64_t saved = 0;
		uint64_t pos = head_sz;
		while (pos < mid_end && buf[pos] != '\n')
			pos++;
		if (pos < mid_end)
			pos++;
		while (pos < mid_end && saved < mid_max) {
			uint64_t lstart = pos;
			while (pos < mid_end && buf[pos] != '\n')
				pos++;
			uint64_t llen = pos - lstart;
			if (pos < mid_end && buf[pos] == '\n')
				pos++;
			if (llen > 0 && llen < 512 && line_is_interesting(buf + lstart, llen)) {
				if (saved + llen + 1 > mid_max)
					break;
				for (uint64_t k = 0; k < llen; k++) {
					char c = buf[lstart + k];
					if (c)
						plog_putc(c);
				}
				plog_putc('\n');
				saved += llen + 1;
			}
		}
		const char *mid_end_s = "... [tail] ...\n";
		while (*mid_end_s)
			plog_putc(*mid_end_s++);
		for (uint64_t i = eff_len - tail_sz; i < eff_len; i++) {
			char c = buf[i];
			if (c)
				plog_putc(c);
		}
	}
}

/* ---- XNU return handler ---- */

void xnu_returned(uint64_t log_pa, uint64_t len, uint64_t reason, uint64_t code, uint64_t elr, uint64_t far)
{
	xnu_back = 1;
	dcache_clean_range((uint64_t)&xnu_back, 8);
	marker_set(MARK_DONE);

	/* Give watcher core 0x500 a moment to finish any in-flight SDHCI read & power off */
	dbg_delay_ms(50);

	/* Sample & save live 720x1640 iOS framebuffer BEFORE drawing loader text over it */
	uint32_t fb_nonblack = 0;
	uint32_t fb_p_top = 0, fb_p_mid = 0, fb_p_bot = 0;
	int fbshot_ok = 0;
	{
		const volatile uint32_t *fb = (const volatile uint32_t *)FB_DEFAULT_BASE;
		uint32_t total = PANEL_W * PANEL_H;
		for (uint32_t i = 0; i < total; i += 17) {
			if ((fb[i] & 0x00ffffffu) != 0)
				fb_nonblack++;
		}
		fb_p_top = fb[PANEL_W * 120 + PANEL_W / 2];
		fb_p_mid = fb[PANEL_W * (PANEL_H / 2) + PANEL_W / 2];
		fb_p_bot = fb[PANEL_W * (PANEL_H - 120) + PANEL_W / 2];
		fbshot_ok = sdhci_write_fbshot(FBSHOT_LBA, FBSHOT_SECTORS, (const void *)FB_DEFAULT_BASE);
	}

	fbcon_init(FB_DEFAULT_BASE, PANEL_PITCH, 0, 1);
	fbc.fg = 0xff40ff40u;
	out("\n=== sprdloader: XNU returned! reason=");
	out_dec(reason);
	out(" code=");
	out_hex(code);
	if (reason == 1) {
		out(" ELR=");
		out_hex(elr);
		out(" FAR=");
		out_hex(far);
	}
	out(" ===\n");
	out("FBSHOT: saved=");
	out_dec((uint64_t)fbshot_ok);
	out(" nonblack=");
	out_dec(fb_nonblack);
	out(" top=");
	out_hex(fb_p_top);
	out(" mid=");
	out_hex(fb_p_mid);
	out(" bot=");
	out_hex(fb_p_bot);
	out("\n");
	if (xsyms.tasks_count) {
		out("tasks=");
		out_dec(rd32(kva_to_pa(xsyms.tasks_count)));
		if (xsyms.nprocs) {
			out(" nprocs=");
			out_dec(rd32(kva_to_pa(xsyms.nprocs)));
		}
		out("\n");
	}
	if (ufs_server_enabled) {
		volatile struct loader_block *lb = (volatile struct loader_block *)UFS_SHARED_PA;
		dcache_clean_range((uint64_t)&lb->answer, 128);
		out("RDWBLOCK: served=");
		out_dec(lb->answer.served);
		out(" failed=");
		out_dec(lb->answer.failed);
		out(" bytes=");
		out_dec(lb->answer.bytes);
		out("\nTOUCH: irq=");
		out_dec(nvt_irq_cnt);
		out(" ok=");
		out_dec(nvt_csum_ok);
		out(" bad=");
		out_dec(nvt_csum_bad);
		out(" dn=");
		out_dec(nvt_dn_cnt);
		out(" up=");
		out_dec(nvt_up_cnt);
		out(" ev=");
		out_dec(nvt_events_pushed);
		{
			volatile struct loader_haptic *lh = (volatile struct loader_haptic *)HAPTIC_SHARED_PA;
			out("\nHAPTIC: pulses=");
			out_dec(lh->pulses);
			out(" idle=");
			dbg_hex(lh->reg_idle, 4);
			out(" last=");
			dbg_hex(lh->reg_last, 4);
			out(" VOLDN: cnt=");
			out_dec(voldown_cnt);
			out(" b7_xor=");
			dbg_hex(gpio_b7_xor, 4);
		}
		{
			volatile struct loader_audio *la = (volatile struct loader_audio *)AUDIO_SHARED_PA;
			out("\nAUDIO: hw=");
			out_dec(la->hw_ready);
			out(" played=");
			out_dec(la->frames_played);
			out(" underrun=");
			out_dec(la->underruns);
			out(" w=");
			out_dec(la->write_idx);
			out(" r=");
			out_dec(la->read_idx);
			out(" vbc=");
			dbg_hex(la->vbc_probe, 8);
			out(" dbg=");
			dbg_hex(la->aud_dbg, 8);
			out(" sts=");
			dbg_hex(la->fifo_sts_l, 4);
			out(" fs15=");
			dbg_hex(la->fs15_id, 8);
		}
		out("\n");
		if (nvt_csum_bad) {
			out("TOUCH bad_raw:");
			for (int i = 0; i < 8; i++) {
				out(" ");
				dbg_hex(nvt_bad_raw[i], 2);
			}
			out("\n");
		}
		if (nvt_dbg_idx) {
			uint32_t cnt = nvt_dbg_idx < 8u ? nvt_dbg_idx : 8u;
			uint32_t start = nvt_dbg_idx - cnt;
			out("TOUCH samples:");
			for (uint32_t i = 0; i < cnt; i++) {
				struct nvt_dbg_sample *s = &nvt_dbg_ring[(start + i) & 7u];
				out(" [t");
				out_dec(s->type);
				out(" f");
				out_dec(s->id);
				out(" ");
				out_dec(s->nx);
				out(",");
				out_dec(s->ny);
				out("]");
			}
			out("\n");
		}
	}
	out("=== XNU log (");
	out_dec(len);
	out(" bytes) ===\n");
	save_xnu_log((const volatile char *)log_pa, len);
	/* Also extract all sc2355:/net: lines from full XNU log so they never get truncated */
	out("\n=== SC2355 XNU log ===\n");
	{
		const volatile char *p = (const volatile char *)log_pa;
		uint32_t i = 0, emitted = 0;
		while (i < len && emitted < 12000u) {
			uint32_t ls = i;
			while (i < len && p[i] != '\n') i++;
			uint32_t le = i;
			if (i < len && p[i] == '\n') i++;
			int match = 0;
			for (uint32_t k = ls; k + 7 <= le; k++) {
				if ((p[k] == 's' && p[k+1] == 'c' && p[k+2] == '2' && p[k+3] == '3' && p[k+4] == '5' && p[k+5] == '5' && p[k+6] == ':') ||
				    (p[k] == 'n' && p[k+1] == 'e' && p[k+2] == 't' && p[k+3] == ':' && p[k+4] == ' ')) {
					match = 1;
					break;
				}
			}
			if (match) {
				for (uint32_t k = ls; k < le && emitted < 12000u; k++) {
					char c = p[k];
					if (c >= 0x20 && c < 0x7f) {
						dbg_putc(c);
						emitted++;
					}
				}
				dbg_putc('\n');
				emitted++;
			}
		}
	}
	out("\n=== end XNU log ===\n");
	dbg_delay_ms(2000);
	/* Normalize PMIC reset status before handing off to Android via chain_android() */
	if (adi_online) {
		uint16_t rst = 0;
		if (adi_read16(SC2730_RST_STATUS, &rst)) {
			adi_write16(SC2730_RST_STATUS, (uint16_t)((rst & ~0xffu) | HWRST_STATUS_NORMAL));
			adi_read16(SC2730_RST_STATUS, &rst); /* barrier: wait for ADI write to land */
			dbg_delay_ms(2);
		}
	}
	/* Return directly via chain_android() so Unisoc never drops into USB charger mode */
	sprd_wcn_quiesce();
	gic_quiesce_for_android();
	chain_android();
}

/* ---- Rescue watcher on spare core (core_mpidr[7] = 0x500) ---- */

static uint64_t watcher_l1[512] __attribute__((aligned(4096)));
static volatile uint64_t watcher_started __attribute__((aligned(64)));

#define HDSU_MAGIC       0x55534448u /* "HDSU" */
#define HDSU_MAX_EXTENTS 1022u

struct hdsu_extent {
	uint64_t blk4k;
	uint32_t emmc_lba;
	uint32_t count4k;
};

struct hdsu_table {
	uint32_t magic;
	uint32_t version;
	uint32_t num_extents;
	uint32_t total_blks4k;
	uint32_t userdata_lba_min;
	uint32_t userdata_lba_max;
	uint32_t crc32;
	uint32_t reserved;
	struct hdsu_extent ext[HDSU_MAX_EXTENTS];
};
_Static_assert(sizeof(struct hdsu_table) == 16384, "hdsu_table must be 16384 bytes");

static struct hdsu_table hdsu_tbl __attribute__((aligned(4096)));
static uint8_t hdsu_hdr_blk[4096] __attribute__((aligned(4096)));
static int hdsu_active = 0;
static uint64_t darwin_data_blks4k = DARWIN_DATA_BLKS4K;
static uint64_t darwin_all_blks4k = DARWIN_ALL_BLKS4K;

static uint32_t hdsu_crc32(const uint8_t *p, uint32_t len)
{
	uint32_t crc = 0xffffffffu;
	for (uint32_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

static void hdsu_probe(void)
{
	hdsu_active = 0;
	darwin_data_blks4k = DARWIN_DATA_BLKS4K;
	darwin_all_blks4k = DARWIN_ALL_BLKS4K;

	if (!sdhci_read_blocks(HDSU_TABLE_LBA, HDSU_TABLE_SECTORS, &hdsu_tbl))
		return;
	if (hdsu_tbl.magic != HDSU_MAGIC || hdsu_tbl.version != 1u)
		return;
	if (hdsu_tbl.num_extents == 0 || hdsu_tbl.num_extents > HDSU_MAX_EXTENTS)
		return;
	if (hdsu_tbl.userdata_lba_min != USERDATA_LBA_MIN ||
	    hdsu_tbl.userdata_lba_max != USERDATA_LBA_MAX)
		return;

	uint32_t want_crc = hdsu_tbl.crc32;
	hdsu_tbl.crc32 = 0;
	uint32_t got_crc = hdsu_crc32((const uint8_t *)&hdsu_tbl, sizeof(hdsu_tbl));
	hdsu_tbl.crc32 = want_crc;
	if (got_crc != want_crc)
		return;

	uint64_t cur = 0;
	for (uint32_t i = 0; i < hdsu_tbl.num_extents; i++) {
		uint64_t b = hdsu_tbl.ext[i].blk4k;
		uint32_t lba = hdsu_tbl.ext[i].emmc_lba;
		uint32_t cnt = hdsu_tbl.ext[i].count4k;
		if (b != cur || cnt == 0)
			return;
		if (lba < USERDATA_LBA_MIN ||
		    (uint64_t)lba + (uint64_t)cnt * 8ULL > USERDATA_LBA_MAX)
			return;
		cur += cnt;
	}
	if (cur != hdsu_tbl.total_blks4k || cur < DARWIN_DATA_BLKS4K)
		return;

	/* Verify HFSX signature ("HX") at offset 1024 of DSU block 0 (detects gsi_tool wipe) */
	if (!sdhci_read_blocks(hdsu_tbl.ext[0].emmc_lba, 8, hdsu_hdr_blk))
		return;
	if (hdsu_hdr_blk[1024] != 'H' || hdsu_hdr_blk[1025] != 'X')
		return;

	hdsu_active = 1;
	darwin_data_blks4k = hdsu_tbl.total_blks4k;
	darwin_all_blks4k = DARWIN_SYS_BLKS4K + darwin_data_blks4k;
	out("HDSU: active extents=");
	out_dec(hdsu_tbl.num_extents);
	out(" data_mib=");
	out_dec(darwin_data_blks4k / 256ULL);
	out("\n");
}

static int hdsu_lookup(uint64_t data_blk4k, uint32_t *out_lba, uint64_t *out_avail4k,
    uint32_t *out_ext_lba, uint32_t *out_ext_secs)
{
	for (uint32_t i = 0; i < hdsu_tbl.num_extents; i++) {
		uint64_t start = hdsu_tbl.ext[i].blk4k;
		uint64_t cnt = hdsu_tbl.ext[i].count4k;
		if (data_blk4k >= start && data_blk4k < start + cnt) {
			uint64_t off = data_blk4k - start;
			*out_lba = hdsu_tbl.ext[i].emmc_lba + (uint32_t)(off * 8ULL);
			*out_avail4k = cnt - off;
			if (out_ext_lba)
				*out_ext_lba = hdsu_tbl.ext[i].emmc_lba;
			if (out_ext_secs)
				*out_ext_secs = (uint32_t)(cnt * 8ULL);
			return 1;
		}
	}
	return 0;
}

static int darwin_read_4k(uint64_t blk4k, uint64_t count4k, uint64_t dst_pa)
{
	while (count4k > 0) {
		uint32_t emmc_lba;
		uint64_t avail;
		if (blk4k < DARWIN_EXT0_BLKS4K) {
			emmc_lba = DARWIN_EXT0_LBA + (uint32_t)(blk4k * 8ULL);
			avail = DARWIN_EXT0_BLKS4K - blk4k;
		} else if (blk4k < DARWIN_SYS_BLKS4K) {
			uint64_t off = blk4k - DARWIN_EXT0_BLKS4K;
			emmc_lba = DARWIN_EXT1_LBA + (uint32_t)(off * 8ULL);
			avail = DARWIN_EXT1_BLKS4K - off;
		} else if (blk4k < darwin_all_blks4k) {
			uint64_t off = blk4k - DARWIN_SYS_BLKS4K;
			if (hdsu_active) {
				if (!hdsu_lookup(off, &emmc_lba, &avail, NULL, NULL))
					return 0;
			} else {
				emmc_lba = DARWIN_DATA_LBA + (uint32_t)(off * 8ULL);
				avail = DARWIN_DATA_BLKS4K - off;
			}
		} else {
			return 0;
		}
		uint64_t take = count4k < avail ? count4k : avail;
		if (!sdhci_read_blocks(emmc_lba, (uint32_t)(take * 8ULL), (void *)dst_pa))
			return 0;
		blk4k += take;
		count4k -= take;
		dst_pa += take * 4096ULL;
	}
	return 1;
}

static int darwin_write_data_4k(uint64_t blk4k, uint64_t count4k, uint64_t src_pa, int verify)
{
	if (count4k == 0 || blk4k < DARWIN_SYS_BLKS4K ||
	    blk4k >= darwin_all_blks4k || count4k > (darwin_all_blks4k - blk4k))
		return 0;
	while (count4k > 0) {
		uint64_t off = blk4k - DARWIN_SYS_BLKS4K;
		uint32_t emmc_lba, ext_lba = 0, ext_secs = 0;
		uint64_t avail;
		if (hdsu_active) {
			if (!hdsu_lookup(off, &emmc_lba, &avail, &ext_lba, &ext_secs))
				return 0;
		} else {
			emmc_lba = DARWIN_DATA_LBA + (uint32_t)(off * 8ULL);
			avail = DARWIN_DATA_BLKS4K - off;
		}
		uint64_t take = count4k < avail ? count4k : avail;
		uint32_t sectors = (uint32_t)(take * 8ULL);
		int wok = hdsu_active
		    ? sdhci_write_dsu_extent(emmc_lba, sectors, (const void *)src_pa, ext_lba, ext_secs)
		    : sdhci_write_data(emmc_lba, sectors, (const void *)src_pa);
		if (!wok)
			return 0;
		if (verify) {
			if (!sdhci_read_blocks(emmc_lba, sectors, (void *)UFS_VERIFY_PA))
				return 0;
			const uint64_t *a = (const uint64_t *)src_pa;
			const uint64_t *b = (const uint64_t *)UFS_VERIFY_PA;
			uint64_t words = take * 512ULL;
			for (uint64_t i = 0; i < words; i++) {
				if (a[i] != b[i])
					return 0;
			}
		}
		blk4k += take;
		count4k -= take;
		src_pa += take * 4096ULL;
	}
	return 1;
}

static void ufs_server_init(void)
{
	hdsu_probe();
	struct loader_block *lb = (struct loader_block *)UFS_SHARED_PA;
	memset(lb, 0, sizeof(*lb));
	lb->magic = BLOCK_MAGIC;
	lb->version = BLOCK_VERSION;
	lb->size = (uint32_t)sizeof(*lb);
	lb->parts = 1;
	lb->buffer_size = UFS_BUFFER_SIZE;
	lb->buffer_pa = UFS_BUFFER_PA;
	lb->write_part_plus_one = 1;
	lb->write_caps = BLOCK_CAN_FAST;
	lb->write_first = DARWIN_SYS_BLKS4K;
	memcpy(lb->part[0].name, "darwin", 7);
	lb->part[0].block_size = 4096;
	lb->part[0].blocks = darwin_all_blks4k;
	lb->part[0].start_lba = 0;
	lb->part[0].unit = 0;
	lb->part[0].lun = 0xff;
	lb->part[0].flags = 0;
	dcache_clean_range(UFS_SHARED_PA, sizeof(*lb));
	dcache_clean_range(UFS_BUFFER_PA, UFS_BUFFER_SIZE);
	ufs_server_enabled = 1;
	dcache_clean_range((uint64_t)&ufs_server_enabled, 64);
}

static inline void ufs_server_poll(void)
{
	volatile struct loader_block *lb = (volatile struct loader_block *)UFS_SHARED_PA;
	dcache_clean_range((uint64_t)&lb->ask, 128);
	uint32_t req = lb->ask.request;
	if (req == lb->answer.answered)
		return;

	uint32_t part = lb->ask.part;
	uint64_t lba = lb->ask.lba;
	uint64_t count = lb->ask.count;
	uint32_t op = lb->ask.op;
	uint64_t t0 = dbg_ticks();
	int64_t status = -1;

	if (op == BLOCK_OP_FLUSH) {
		status = sdhci_wait_inhibit(SDHCI_STATE_DAT_INHIBIT) ? 0 : -1;
	} else if (op == BLOCK_OP_READ && part == 0 &&
	    count > 0 && count <= (UFS_BUFFER_SIZE / 4096u) &&
	    lba <= darwin_all_blks4k && count <= (darwin_all_blks4k - lba)) {
		if (darwin_read_4k(lba, count, UFS_BUFFER_PA)) {
			status = 0;
			lb->answer.bytes += count * 4096ULL;
		}
	} else if ((op == BLOCK_OP_WRITE || op == BLOCK_OP_WRITE_FAST) && part == 0 &&
	    count > 0 && count <= (UFS_BUFFER_SIZE / 4096u) &&
	    lba >= DARWIN_SYS_BLKS4K && lba <= darwin_all_blks4k &&
	    count <= (darwin_all_blks4k - lba)) {
		int verify = (op == BLOCK_OP_WRITE) ? 1 : 0;
		if (darwin_write_data_4k(lba, count, UFS_BUFFER_PA, verify)) {
			status = 0;
			lb->answer.bytes += count * 4096ULL;
		}
	}

	uint64_t dt = dbg_ticks() - t0;
	lb->answer.ticks += dt;
	lb->answer.status = status;
	if (status == 0)
		lb->answer.served++;
	else
		lb->answer.failed++;
	dcache_clean_range((uint64_t)&lb->answer, 128);
	lb->answer.answered = req;
	dcache_clean_range((uint64_t)&lb->answer, 128);
}

void watcher_main(void)
{
	/* Identity-map 0..2 GB device, 2..8 GB normal WB inner-shareable */
	for (int i = 0; i < 512; i++) {
		uint64_t pa = (uint64_t)i << 30;
		if (i < 2)
			watcher_l1[i] = pa | (1u << 10) | (0u << 2) | 1;
		else if (i < 8)
			watcher_l1[i] = pa | (1u << 10) | (3u << 8) | (1u << 2) | 1;
		else
			watcher_l1[i] = 0;
	}
	mmu_on((uint64_t)watcher_l1);
	watcher_started = 1;
	dcache_clean_range((uint64_t)&watcher_started, 8);

	uint32_t watch_secs = runtime_secs_set ? (runtime_secs > 0 ? runtime_secs + 30u : 0u) : 0u;
	uint64_t freq = dbg_freq();
	uint64_t end = watch_secs > 0 ? (dbg_ticks() + freq * watch_secs) : 0ULL;
	uint64_t touch_step = freq / 250u; /* 4 ms = 250 Hz GPIO_RIS check */
	uint64_t next_touch = dbg_ticks() + touch_step;
	uint32_t iter = 0;
	while (1) {
		if (ufs_server_enabled)
			ufs_server_poll();
		sprd_audio_poll();
		if ((++iter & 0x3ffu) == 0) {
			dcache_clean_range((uint64_t)&xnu_back, 8);
			if (xnu_back) {
				sprd_audio_quiesce();
				sprd_periph_quiesce();
				psci_cpu_off();
			}
			uint64_t now = dbg_ticks();
			if (now >= next_touch) {
				next_touch = now + touch_step;
				nvt_poll_input();
				sprd_periph_poll();
				if (nvt_exit_requested)
					break;
			}
			if (end != 0ULL && now >= end)
				break;
		}
	}
	sprd_audio_quiesce();
	sprd_periph_quiesce();
	dcache_clean_range((uint64_t)&xnu_back, 8);
	if (xnu_back) {
		psci_cpu_off();
	}

	fbc.base = 0;
	marker_set(MARK_DONE);
	out("\n=== watcher timeout after ");
	out_dec(watch_secs);
	out("s ===\n");
	if (ufs_server_enabled) {
		volatile struct loader_block *lb = (volatile struct loader_block *)UFS_SHARED_PA;
		out("RDWBLOCK: served=");
		out_dec(lb->answer.served);
		out(" failed=");
		out_dec(lb->answer.failed);
		out(" bytes=");
		out_dec(lb->answer.bytes);
		out("\nTOUCH: irq=");
		out_dec(nvt_irq_cnt);
		out(" ok=");
		out_dec(nvt_csum_ok);
		out(" bad=");
		out_dec(nvt_csum_bad);
		out(" dn=");
		out_dec(nvt_dn_cnt);
		out(" up=");
		out_dec(nvt_up_cnt);
		out(" ev=");
		out_dec(nvt_events_pushed);
		{
			volatile struct loader_haptic *lh = (volatile struct loader_haptic *)HAPTIC_SHARED_PA;
			out("\nHAPTIC: pulses=");
			out_dec(lh->pulses);
			out(" idle=");
			dbg_hex(lh->reg_idle, 4);
			out(" last=");
			dbg_hex(lh->reg_last, 4);
			out(" VOLDN: cnt=");
			out_dec(voldown_cnt);
			out(" b7_xor=");
			dbg_hex(gpio_b7_xor, 4);
		}
		{
			volatile struct loader_audio *la = (volatile struct loader_audio *)AUDIO_SHARED_PA;
			out("\nAUDIO: hw=");
			out_dec(la->hw_ready);
			out(" played=");
			out_dec(la->frames_played);
			out(" underrun=");
			out_dec(la->underruns);
			out(" w=");
			out_dec(la->write_idx);
			out(" r=");
			out_dec(la->read_idx);
			out(" vbc=");
			dbg_hex(la->vbc_probe, 8);
			out(" dbg=");
			dbg_hex(la->aud_dbg, 8);
			out(" sts=");
			dbg_hex(la->fifo_sts_l, 4);
			out(" fs15=");
			dbg_hex(la->fs15_id, 8);
		}
		out("\n");
		if (nvt_csum_bad) {
			out("TOUCH bad_raw:");
			for (int i = 0; i < 8; i++) {
				out(" ");
				dbg_hex(nvt_bad_raw[i], 2);
			}
			out("\n");
		}
		if (nvt_dbg_idx) {
			uint32_t cnt = nvt_dbg_idx < 8u ? nvt_dbg_idx : 8u;
			uint32_t start = nvt_dbg_idx - cnt;
			out("TOUCH samples:");
			for (uint32_t i = 0; i < cnt; i++) {
				struct nvt_dbg_sample *s = &nvt_dbg_ring[(start + i) & 7u];
				out(" [t");
				out_dec(s->type);
				out(" f");
				out_dec(s->id);
				out(" ");
				out_dec(s->nx);
				out(",");
				out_dec(s->ny);
				out("]");
			}
			out("\n");
		}
	}
	if (xsyms.log && xsyms.log_len) {
		uint32_t len = rd32(kva_to_pa(xsyms.log_len));
		out("loader_log_len=");
		out_dec(len);
		if (xsyms.tasks_count) {
			out(" tasks=");
			out_dec(rd32(kva_to_pa(xsyms.tasks_count)));
		}
		if (xsyms.live) {
			out(" heartbeat=");
			out_dec(*(volatile uint64_t *)kva_to_pa(xsyms.live + 8));
		}
		out("\n");
		save_xnu_log((const volatile char *)kva_to_pa(xsyms.log), len);
		out("\n=== end watcher log ===\n");
	}
	reset_board();
}

static void watcher_start(void)
{
	uint32_t w_mpidr = core_mpidr[CPU_COUNT - 1]; /* 0x500: spare A55 */
	watcher_started = 0;
	dcache_clean_range((uint64_t)&watcher_started, 8);
	int64_t r = psci_cpu_on(w_mpidr, (uint64_t)watcher_entry, 0);
	if (r != 0) {
		out("watcher: psci_cpu_on(");
		out_hex(w_mpidr);
		out(") failed: ");
		out_hex((uint64_t)r);
		out("\n");
		return;
	}
	uint64_t limit = dbg_ticks() + dbg_freq() / 2;
	while (dbg_ticks() < limit) {
		dcache_clean_range((uint64_t)&watcher_started, 8);
		if (watcher_started)
			break;
	}
	out(watcher_started ? "watcher: online on core 0x500\n" : "watcher: did not check in\n");
}

/* ---- Load & jump to XNU ---- */

static void append_str(char *buf, uint32_t *pos, uint32_t max, const char *s)
{
	while (*s && *pos + 1 < max)
		buf[(*pos)++] = *s++;
}

static void append_dec(char *buf, uint32_t *pos, uint32_t max, uint32_t v)
{
	char tmp[12];
	int n = 0;
	if (v == 0) {
		tmp[n++] = '0';
	} else {
		while (v) {
			tmp[n++] = (char)('0' + (v % 10));
			v /= 10;
		}
	}
	while (n-- && *pos + 1 < max)
		buf[(*pos)++] = tmp[n];
}

static void __attribute__((noreturn)) run_xnu(void)
{
	struct payload_info pi;
	struct xnu_syms s;

	if (!parse_payload(&pi)) {
		out("No XNU payload in boot_b (probe-only image). Returning to Android...\n");
		marker_set(MARK_DONE);
		dbg_delay_ms(3000);
		chain_android();
	}

	out("XNUP payload: kernel=");
	out_dec(pi.kernel_size);
	out("B ramdisk=");
	out_dec(pi.ramdisk_size);
	out("B\n");

	const struct mach_header_64 *mh = (const struct mach_header_64 *)pi.kernel;
	uint64_t vm_hi = 0, entry_va = 0;
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *sg = (const void *)lc;
			if (sg->vmsize == 0)
				continue;
			if (sg->vmaddr + sg->vmsize > vm_hi)
				vm_hi = sg->vmaddr + sg->vmsize;
			uint64_t dst_pa = kva_to_pa(sg->vmaddr);
			memset((void *)dst_pa, 0, sg->vmsize);
			memcpy((void *)dst_pa, pi.kernel + sg->fileoff, sg->filesize);
		} else if (lc->cmd == LC_UNIXTHREAD) {
			entry_va = ((const uint64_t *)((const uint8_t *)lc + 16))[32];
		}
	}
	out("XNU loaded: entry_pa=");
	out_hex(kva_to_pa(entry_va));
	out(" vm_hi=");
	out_hex(vm_hi);
	out("\n");

	find_syms(pi.kernel, &s);
	xsyms = s;

	/* 1. Make XNU console 32bpp colors opaque */
	if (s.vc_colors) {
		volatile uint32_t *c = (volatile uint32_t *)kva_to_pa(s.vc_colors);
		for (int i = 0; i < 8; i++)
			c[i * 4 + 2] |= 0xff000000u;
	}

	/* 2. Disable PL011 MMIO init (avoids AXI SError on clock-gated Unisoc UART)
	 *    and redirect console output to _loader_log_putc */
	if (s.uart_init) {
		volatile uint32_t *ui = (volatile uint32_t *)kva_to_pa(s.uart_init);
		ui[0] = 0xd65f03c0u; /* ret */
		out("patched _vmapple_uart_init -> ret\n");
	}
	if (s.uart_tx_ready && s.uart_tx_data && s.log_putc) {
		volatile uint32_t *r = (volatile uint32_t *)kva_to_pa(s.uart_tx_ready);
		volatile uint32_t *d = (volatile uint32_t *)kva_to_pa(s.uart_tx_data);
		r[0] = 0x52800020u; /* mov w0, #1 */
		r[1] = 0xd65f03c0u; /* ret */
		int64_t rel = (int64_t)(s.log_putc - s.uart_tx_data) >> 2;
		d[0] = (rel >= -(1 << 25) && rel < (1 << 25))
		    ? (0x14000000u | ((uint32_t)rel & 0x03ffffffu))
		    : 0xd65f03c0u;
		if (s.uart_rx_ready) {
			volatile uint32_t *rx = (volatile uint32_t *)kva_to_pa(s.uart_rx_ready);
			rx[0] = 0x52800000u; /* mov w0, #0 */
			rx[1] = 0xd65f03c0u; /* ret */
		}
	}
	if (s.log_putc) {
		const uint64_t from[2] = { s.uart_putc, s.uart_putc_options };
		for (int i = 0; i < 2; i++) {
			if (!from[i])
				continue;
			volatile uint32_t *at = (volatile uint32_t *)kva_to_pa(from[i]);
			int64_t rel = (int64_t)(s.log_putc - from[i]) >> 2;
			if (rel >= -(1 << 25) && rel < (1 << 25))
				at[0] = 0x14000000u | ((uint32_t)rel & 0x03ffffffu);
		}
		out("patched console -> _loader_log_putc\n");
	}

	/* 3. Clear EOImode on every core inside gic_v3_irq_cpu_init */
	if (s.gic_cpu_init) {
		volatile uint32_t *at = (volatile uint32_t *)kva_to_pa(s.gic_cpu_init);
		for (int i = 0; i < 256; i++) {
			if (at[i] == 0xd518cc7fu) {
				at[i] = 0xd518cc9fu;
				out("patched gic_v3_irq_cpu_init EOImode\n");
				break;
			}
		}
	}

	/* 3b. Install EL2->EL1 SMP trampoline at SMP_TRAMPOLINE_PA (0x86010000, < 4 GiB)
	 *     and patch _psci_smp_start_cpu+0x28 so PSCI_CPU_ON uses 0x86010000 */
	if (s.low_reset_vec && s.psci_start_cpu) {
		uint64_t sz = (uint64_t)(el2_to_el1_secondary_stub_end - el2_to_el1_secondary_stub);
		if (sz <= 0x100) {
			volatile uint32_t *dst = (volatile uint32_t *)SMP_TRAMPOLINE_PA;
			const volatile uint32_t *src = (const volatile uint32_t *)el2_to_el1_secondary_stub;
			for (uint64_t i = 0; i < sz / 4; i++)
				dst[i] = src[i];
			*(volatile uint64_t *)(SMP_TRAMPOLINE_PA + 0x100) = kva_to_pa(s.low_reset_vec) + 0x400;
			dcache_clean_range(SMP_TRAMPOLINE_PA, 0x200);

			/* Patch _psci_smp_start_cpu+0x28: replace adrp/add/bl ml_static_vtop/mov x21,x0
			 * with movz x21,#0; movk x21,#0x8601,lsl#16; nop; nop */
			volatile uint32_t *ps = (volatile uint32_t *)kva_to_pa(s.psci_start_cpu + 0x28);
			if (ps[3] == 0xaa0003f5u) { /* mov x21, x0 */
				ps[0] = 0xd2800015u; /* movz x21, #0x0000 */
				ps[1] = 0xf2b0c035u; /* movk x21, #0x8601, lsl #16 */
				ps[2] = 0xd503201fu; /* nop */
				ps[3] = 0xd503201fu; /* nop */
				out("installed SMP EL2->EL1 trampoline at 0x86010000 -> ");
				out_hex(kva_to_pa(s.low_reset_vec) + 0x400);
				out("\n");
			}
		}
	}

	/* 3c. Initialize Novatek NT36528A SPI touchscreen, Mali-G57, SC2730 ADI & SC2355 WCN */
	nvt_touch_init();
	sprd_mali_probe();
	sprd_periph_init();
	sprd_audio_init();
	sprd_wcn_boot();
	/* Persist early boot log (MALI/PERIPH/WCN/MBOX) to 4 KiB scratch tail in super -cow */
	dcache_clean_range(RAMOOPS_CONSOLE, 4096);
	sdhci_write_fbshot(FBSHOT_LBA + FBSHOT_SECTORS, 8u, (const void *)RAMOOPS_CONSOLE);
	if (s.goodix_init && s.ml_io_map_unmappable && s.thread_call_allocate &&
	    s.thread_call_enter_delayed && s.clock_interval_to_deadline && s.hakios_touch_post) {
		uint64_t sz = (uint64_t)(xnu_touch_stub_end - xnu_touch_stub);
		uint64_t ptr_off = (uint64_t)(xnu_touch_ptrs - xnu_touch_stub);
		uint64_t dst_pa = kva_to_pa(s.goodix_init);
		memcpy((void *)dst_pa, xnu_touch_stub, sz);
		uint64_t tmp_ptrs[8] = {
			s.ml_io_map_unmappable,
			s.thread_call_allocate,
			s.thread_call_enter_delayed,
			s.clock_interval_to_deadline,
			s.hakios_touch_post,
			TOUCH_SHARED_PA,
			TOUCH_RING_MAGIC,
			0
		};
		memcpy((void *)(dst_pa + ptr_off), tmp_ptrs, sizeof(tmp_ptrs));
		out("installed XNU 125Hz touch ring bridge at _hakios_goodix_init (");
		out_dec(sz);
		out("B)\n");
	}

	/* 4. Wire loader_stub_slot so XNU returns to xnu_return_stub */
	if (s.stub_slot) {
		volatile uint64_t *slot = (volatile uint64_t *)kva_to_pa(s.stub_slot);
		if (slot[0] == 0x545352444c554e58ULL) { /* "XNULDRST" */
			slot[1] = (uint64_t)xnu_return_stub;
			slot[2] = 0;
			slot[3] = XNU_SLIDE;
			out("wired xnu_return_stub at ");
			out_hex(slot[1]);
			out("\n");
		}
	}

	/* Check if full iOS 16.5 (flashboot_serenity.apfs + root_serenity.apfs + system_serenity.apfs) is staged */
	int ios_flash_ready = 0;
	{
		static uint8_t hdr_fb[512] __attribute__((aligned(64)));
		static uint8_t hdr_root[512] __attribute__((aligned(64)));
		static uint8_t hdr_sys[512] __attribute__((aligned(64)));
		if (sdhci_read_blocks(FLASHBOOT_APFS_LBA, 1, hdr_fb) &&
		    sdhci_read_blocks(ROOT_APFS_LBA, 1, hdr_root) &&
		    sdhci_read_blocks(DARWIN_EXT0_LBA, 1, hdr_sys)) {
			uint32_t m_fb = *(const uint32_t *)(hdr_fb + 32);
			uint32_t m_root = *(const uint32_t *)(hdr_root + 32);
			uint32_t m_sys = *(const uint32_t *)(hdr_sys + 32);
			if (m_fb == 0x4253584eu && m_root == 0x4253584eu && m_sys == 0x4253584eu) { /* "NXSB" */
				ios_flash_ready = 1;
				out("eMMC iOS 16.5 detected! flashboot(md0) + root(md1) + system(ufs_darwin) valid\n");
			}
		}
	}

	/* Place ramdisk(s), DeviceTree, and boot_args right above loaded XNU segments */
	uint64_t kern_hi = (kva_to_pa(vm_hi) + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	uint64_t rd_pa = kern_hi;
	uint64_t rd_size = 0;
	uint64_t rd1_pa = 0;
	uint64_t rd1_size = 0;
	if (ios_flash_ready) {
		rd_size = FLASHBOOT_APFS_SIZE;
		rd1_pa = rd_pa + rd_size;
		rd1_size = ROOT_APFS_SIZE;
		out("Loading flashboot(4M) + root(20M) from eMMC...");
		if (sdhci_read_blocks(FLASHBOOT_APFS_LBA, FLASHBOOT_APFS_SIZE / 512u, (void *)rd_pa) &&
		    sdhci_read_blocks(ROOT_APFS_LBA, ROOT_APFS_SIZE / 512u, (void *)rd1_pa)) {
			out(" OK\n");
			ufs_server_init();
		} else {
			out(" FAILED (falling back to embedded ramdisk)\n");
			ios_flash_ready = 0;
			rd1_pa = 0;
			rd1_size = 0;
		}
	}
	if (!ios_flash_ready) {
		rd_size = (pi.ramdisk_size + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
		if (rd_size) {
			memset((void *)rd_pa, 0, rd_size);
			memcpy((void *)rd_pa, pi.ramdisk, pi.ramdisk_size);
		}
	}
	uint64_t dt_pa = rd_pa + rd_size + rd1_size;
	uint32_t dt_len = build_device_tree(dt_pa, rd_pa, rd_size, rd1_pa, rd1_size);
	uint64_t ba_pa = (dt_pa + dt_len + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	uint64_t top = ba_pa + PAGE_SIZE_MAX;

	struct boot_args *ba = (struct boot_args *)ba_pa;
	memset(ba, 0, sizeof(*ba));
	ba->revision = 2;
	ba->version = 2;
	ba->physBase = XNU_PHYS_BASE;
	ba->virtBase = KERNEL_VIRT_BASE;
	ba->memSize = XNU_MEM_SIZE;
	ba->memSizeActual = XNU_MEM_SIZE;
	ba->topOfKernelData = top;
	ba->deviceTreeP = dt_pa - XNU_SLIDE;
	ba->deviceTreeLength = dt_len;
	ba->video.v_baseAddr = FB_DEFAULT_BASE;
	ba->video.v_display = ios_flash_ready ? 1 : 0; /* 1 = graphics mode for iOS SpringBoard */
	ba->video.v_rowBytes = PANEL_PITCH;
	ba->video.v_width = PANEL_W;
	ba->video.v_height = PANEL_H;
	ba->video.v_depth = 32;

	/* Build boot-args */
	uint32_t pos = 0;
	if (ios_flash_ready) {
		append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline),
		    "debug=0x8 serial=3 rd=md0 ufs_shared_pa=0x170200000 root_apfs=ufs_darwin "
		    "ufs_write=1 var_hfs=ufs_darwin_data "
		    "battery=1 battery_shared_pa=0x170220000 haptic=10 sprd_audio=1 "
		    "fbwidth=1125 fbheight=2562 "
		    "mali=6 mali_clk=4 glblit=0 glwait=1 ca_vbl=1 "
		    "caenv=CA_ENABLE_REDUCED_SERVER_VSYNC_RENDER=0 vblur=0 fb_threads=1 fb_filter=0 ");
		if (wcn_cp2_ready)
			append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), "sc2355=1 ");
		if (sprd_rtc_epoch != 0) {
			append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), "rtc_epoch=");
			append_dec(runtime_cmdline, &pos, sizeof(runtime_cmdline), sprd_rtc_epoch);
			append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), " ");
		}
	} else {
		append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), "debug=0x8 serial=3 rd=md0 -v ");
	}
	if (runtime_cpus > 0) {
		append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), "cpus=");
		append_dec(runtime_cmdline, &pos, sizeof(runtime_cmdline), runtime_cpus);
		append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), " ");
	} else {
		append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), "cpus=");
		append_dec(runtime_cmdline, &pos, sizeof(runtime_cmdline), XNU_CORES);
		append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), " ");
	}
	if (!ios_flash_ready) {
		append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), "hello_wait=10 ");
	}
	{
		uint32_t secs = runtime_secs_set ? runtime_secs : (ios_flash_ready ? 0 : 30);
		append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), "loader_return_after=");
		append_dec(runtime_cmdline, &pos, sizeof(runtime_cmdline), secs);
	}
	if (runtime_extra_args[0]) {
		append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), " ");
		append_str(runtime_cmdline, &pos, sizeof(runtime_cmdline), runtime_extra_args);
	}
	runtime_cmdline[pos] = '\0';
	memcpy(ba->commandLine, runtime_cmdline, sizeof(ba->commandLine));

	out("boot-args: ");
	out(runtime_cmdline);
	out("\n");

	marker_set(MARK_RUNNING);
	watcher_start();

	/* Clear screen to black before handing display to XNU */
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	dcache_clean_range(FB_DEFAULT_BASE, (uint64_t)PANEL_H * PANEL_PITCH);

	out("Jumping to XNU...\n");
	plog_flush();
	jump_to_kernel(kva_to_pa(entry_va), ba_pa);
	__builtin_unreachable();
}

/* ---- Normal-boot hardware button dual-boot menu ---- */

static int dualboot_adi_probe(void)
{
	if (adi_online)
		return 1;

	uint32_t f0 = 0, f1 = 0;
	int ok0 = adi_read_raw(SC2730_FGU_VBAT_VAL, &f0);
	uint16_t v0 = (uint16_t)(f0 & 0x1fffu);
	if (ok0 && v0 >= 1500 && v0 <= 4000) {
		adi_addr_or = 0;
		adi_online = 1;
		return 1;
	}
	int ok1 = adi_read_raw(SC2730_FGU_VBAT_VAL | 0x8000u, &f1);
	uint16_t v1 = (uint16_t)(f1 & 0x1fffu);
	if (ok1 && v1 >= 1500 && v1 <= 4000) {
		adi_addr_or = 0x8000u;
		adi_online = 1;
		return 1;
	}
	return 0;
}

static void dualboot_fb_puts(const char *s)
{
	while (*s)
		fbcon_putc(*s++);
}

static void dualboot_draw_menu(int sel, int adi_ok)
{
	static const char *const items[3] = {
		"Android 15",
		"HakiOS (iOS 16.5)",
		"Reboot",
	};
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff001020u);
	fbc.x = 0;
	fbc.y = fbc.top;
	fbc.fg = 0xff40ff80u;
	dualboot_fb_puts("== Redmi A5 Dual-Boot ==\n\n");
	for (int i = 0; i < 3; i++) {
		if (i == sel) {
			fbc.fg = 0xffffe040u;
			dualboot_fb_puts(" > ");
		} else {
			fbc.fg = 0xffb0c0d0u;
			dualboot_fb_puts("   ");
		}
		dualboot_fb_puts(items[i]);
		dualboot_fb_puts("\n");
	}
	fbc.fg = 0xffffffffu;
	dualboot_fb_puts("\n[Vol Up] Next\n[Power]  Select\n");
	if (!adi_ok) {
		fbc.fg = 0xffff6060u;
		dualboot_fb_puts("\n(ADI offline - booting Android)\n");
	}
}

static int dualboot_menu(void)
{
	fbcon_init(FB_DEFAULT_BASE, PANEL_PITCH, 32, 2);
	fbc.bg = 0xff001020u;
	fbc.scale = 2;
	fbc.fg = 0xffffffffu;

	int adi_ok = dualboot_adi_probe();
	uint16_t eic_idle = 0;
	if (adi_ok) {
		/* Pause PMIC WDT while waiting in the boot menu so it never resets mid-choice */
		adi_write16(0x0060u, 0xe551u);
		adi_write16(0x0048u, 0x0000u);
		adi_write16(0x0060u, 0x0000u);
		dbg_delay_ms(40);
		adi_read16(SC2730_EIC_DATA, &eic_idle);
	}

	int sel = 0; /* 0=Android, 1=HakiOS, 2=Reboot */
	dualboot_draw_menu(sel, adi_ok);

	if (!adi_ok) {
		dbg_delay_ms(1500);
		fbc.base = 0;
		return 0;
	}

	int prev_vu = 0, prev_pw = 0;
	for (;;) {
		uint16_t eic = 0;
		if (adi_read16(SC2730_EIC_DATA, &eic)) {
			uint16_t diff = (uint16_t)(eic ^ eic_idle);
			int vu = (diff & SC2730_EIC_VOLUP_BIT) ? 1 : 0;
			int pw = (diff & SC2730_EIC_PBINT_BIT) ? 1 : 0;
			if (vu && !prev_vu) {
				sel = (sel + 1) % 3;
				dualboot_draw_menu(sel, adi_ok);
			}
			if (pw && !prev_pw) {
				break;
			}
			prev_vu = vu;
			prev_pw = pw;
		}
		dbg_delay_ms(15);
	}

	if (sel == 2) {
		out(">> Rebooting...\n");
		reset_board();
	}
	if (sel == 1) {
		runtime_cpus = 7;
		runtime_secs = 0;
		runtime_secs_set = 1;
		out(">> Booting HakiOS...\n");
		return 1;
	}
	out(">> Booting Android...\n");
	fbc.base = 0;
	return 0;
}

void sprdloader_main(uint64_t dtb)
{
	uboot_dtb = dtb;
	dcache_clean_range(MARKER_PA, 192);
	dcache_clean_range(RAMOOPS_BASE, RAMOOPS_SIZE);

	uint32_t mark = marker_get();
	if (mark == MARK_DONE) {
		/* Previous XNU session saved its log; clear marker so next armed boot works */
		marker_set(0);
		if (!xnu_requested()) {
			chain_android();
		}
	} else if (!xnu_requested()) {
		/* Normal boot: 3s hardware button menu (Vol Up=HakiOS, Vol Down/timeout=Android) */
		if (!dualboot_menu())
			chain_android();
	}

	/* Armed! Clear ramoops console & draw banner on live 720x1640 framebuffer */
	plog_reset();
	fbcon_init(FB_DEFAULT_BASE, PANEL_PITCH, 32, 2);
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff001020u);
	fbc.fg = 0xff40ff80u;
	out("== HakiOS / XNU on Redmi A5 (serenity) | Port by Timothy Kenneth ==\n");
	fbc.fg = 0xffffffffu;
	fbc.scale = 1;

	uint64_t el, mpidr, frq, pct, vct;
	__asm__ volatile(
		"mrs %0, CurrentEL\n"
		"mrs %1, mpidr_el1\n"
		"mrs %2, cntfrq_el0\n"
		"isb\n"
		"mrs %3, cntpct_el0\n"
		"mrs %4, cntvct_el0\n"
		: "=r"(el), "=r"(mpidr), "=r"(frq), "=r"(pct), "=r"(vct));
	out("EL=");
	out_dec((el >> 2) & 3);
	out(" MPIDR=");
	out_hex(mpidr);
	out(" _start=");
	out_hex((uint64_t)_start);
	out(" dtb=");
	out_hex(dtb);
	out("\nCNTFRQ=");
	out_dec(frq);
	out(" CNTPCT=");
	out_hex(pct);
	out(" CNTVCT=");
	out_hex(vct);
	out(" delta=");
	out_hex(pct - vct);
	out("\n");

	/* Report ramoops zones found */
	out("ramoops DBGC zones:");
	for (uint64_t pa = RAMOOPS_BASE; pa < RAMOOPS_BASE + RAMOOPS_SIZE; pa += 0x8000u) {
		volatile struct ramoops_hdr *h = (volatile struct ramoops_hdr *)pa;
		if (h->sig == RAMOOPS_SIG) {
			out(" ");
			out_hex(pa);
		}
	}
	out("\n");

	/* Fast EL2 bare-metal audio diagnostic: run BEFORE drop_to_el1 so we chain straight to Android! */
	if (runtime_audtest) {
		sprd_periph_init();
		sprd_audio_init();
		sprd_periph_quiesce();
		dcache_clean_range(RAMOOPS_CONSOLE, 4096);
		sdhci_write_fbshot(FBSHOT_LBA + FBSHOT_SECTORS, 8u, (const void *)RAMOOPS_CONSOLE);
		plog_flush();
		chain_android();
	}

	/* Drop cleanly from EL2 -> EL1 before GIC/timer probe and XNU boot */
	drop_to_el1();
	__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
	out("dropped to EL=");
	out_dec((el >> 2) & 3);
	out("\n");

	gic_fix_eoimode();
	timer_probe();

	/* Quick non-destructive eMMC SDHCI-r11 read probe (LBA 1 GPT + LBA 747520 boot_b) */
	{
		static uint8_t sdbuf[2048] __attribute__((aligned(64)));
		out("SDHCI 0x201d0000: PSTATE=");
		out_hex(sd_rd32(SDHCI_PRESENT_STATE));
		out(" CLK=");
		out_hex(sd_rd16(SDHCI_CLOCK_CONTROL));
		out(" HCTL=");
		out_hex(sd_rd8(SDHCI_HOST_CONTROL));
		out(" HCTL2=");
		out_hex(sd_rd16(SDHCI_HOST_CONTROL2));
		out("\n");
		if (sdhci_read_blocks(1, 1, sdbuf)) {
			out("eMMC LBA 1 (GPT): ");
			for (int i = 0; i < 8; i++)
				dbg_putc(sdbuf[i] >= 0x20 && sdbuf[i] < 0x7f ? (char)sdbuf[i] : '.');
			out("\n");
		} else {
			out("eMMC LBA 1 FAILED at ");
			out(sdhci_last_stage ? sdhci_last_stage : "?");
			out(" err=");
			out_hex(sdhci_last_err);
			out("\n");
		}
		if (sdhci_read_blocks(747520, 4, sdbuf)) {
			out("eMMC LBA 747520 (boot_b CMD18x4): ");
			for (int i = 0; i < 8; i++)
				dbg_putc(sdbuf[i] >= 0x20 && sdbuf[i] < 0x7f ? (char)sdbuf[i] : '.');
			out("\n");
		} else {
			out("eMMC CMD18 FAILED at ");
			out(sdhci_last_stage ? sdhci_last_stage : "?");
			out(" err=");
			out_hex(sdhci_last_err);
			out("\n");
		}
	}

	run_xnu();
}
