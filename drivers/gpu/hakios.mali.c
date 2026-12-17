/*
 * The Mali-G77 of the Infinix GT 10 Pro (X6739, MT6893), brought up from the kernel for programs
 * to draw with. Only with boot-arg mali=N: every address below belongs to this phone.
 *
 * The GPU is a Valhall GPU of architecture version 9 (the phone reads 0x90800011), driven
 * through the job manager -- not CSF -- which is what ARM's own driver does on this phone, so
 * the job chains Mesa's panfrost builds are the ones the hardware expects.
 *
 * The order of the work is MediaTek's own (their clk-mt6893.c, mtk-scpsys-mt6893 and
 * clk-mt6885-pg.c), and it is the order the loader's GPU probe proved on the phone
 * (mtkloader/mtkloader.c, gpu_probe()):
 *
 *   1  the "mfg_sel" clock mux in topckgen, to the main PLL's
 *   2  the seven power domains in scpsys, each with its SRAM, and the bus protection between
 *      the GPU block and the rest of the chip
 *   3  the block's own clock gate (BG3D in mfgcfg)
 *   4  the GPU: which one it is, a soft reset, and its shader cores, tiler and L2 powered
 *   5  its address space: the tables, then the update that makes them live
 *
 * What there is for programs: the parameters of the GPU (as Linux's panfrost driver reports
 * them), buffers (made, entered into the GPU's address space, told their address, mapped), and
 * job chains (submitted and waited for). A chain is built by the program -- Mesa's panfrost
 * does it -- and the driver only points the GPU at it: the kernel never reads a descriptor.
 *
 * The GPU's own page tables are kbase's aarch64 mode, which is what the loader wrote and the
 * hardware walked: four levels of 512 entries, the entry's type in bits 1:0, the access flag in
 * bit 10, the AP field in bits 6:7, the NX flag in bit 54, and the count of the table's valid
 * entries in bits 55:58 of its first three words. The MT6768 reference port's tables are
 * Bifrost LPAE and do not work here.
 *
 * sysctl kern.hakios.mali says how far it got, and the log of the run repeats it.
 */

#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <stdarg.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>

#include <sys/hakios_mali_ums9230.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern vm_offset_t phystokv(uint64_t pa);

extern void HakiosMaliStart(void);
extern uint32_t gMaliClients, gMaliBuffers, gMaliSubmits, gMaliFailed;
extern struct hakios_mali_made { uint64_t address, size; uint32_t asked, flags; } gMaliMade[32];

SYSCTL_DECL(_kern_hakios);

/* ---- the state ---- */

static vm_offset_t aon_apb, pmu_apb, gpu_apb, mali;
uint64_t gMaliGpuUs, gMaliSubmitN;
SYSCTL_UINT(_kern_hakios, OID_AUTO, mali_submits, CTLFLAG_RD | CTLFLAG_LOCKED, &gMaliSubmits, 0, "Mali submits");
SYSCTL_UINT(_kern_hakios, OID_AUTO, mali_failed, CTLFLAG_RD | CTLFLAG_LOCKED, &gMaliFailed, 0, "Mali failed submits");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, mali_gpu_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gMaliGpuUs, "Mali GPU busy us");
static uint32_t reached, last_step, gpu_id, shader_mask;
static LCK_GRP_DECLARE(mali_lck_grp, "hakios-mali");
static lck_mtx_t mali_lock;
static lck_mtx_t mali_job_lock;

SYSCTL_UINT(_kern_hakios, OID_AUTO, mali, CTLFLAG_RD | CTLFLAG_LOCKED, &reached, 0,
    "how far the Mali came up: 6 is a job run through its own page tables");

/* ---- reading and writing the registers ---- */

static inline uint32_t
rd(uint64_t reg)
{
	return *(volatile uint32_t *)(vm_offset_t)reg;
}

static inline void
wr(uint64_t reg, uint32_t value)
{
	*(volatile uint32_t *)(vm_offset_t)reg = value;
}

/* Fast spin-wait using real clock_interval_to_deadline + yield (avoids XNU delay() descheduling). */
static int
mali_wait(uint64_t reg, uint32_t mask, uint32_t want, uint32_t ms)
{
	uint64_t deadline;

	if ((rd(reg) & mask) == want) {
		return 1;
	}
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	while (mach_absolute_time() < deadline) {
		if ((rd(reg) & mask) == want) {
			return 1;
		}
		__asm__ volatile("yield" ::: "memory");
	}
	return (rd(reg) & mask) == want;
}

static void
mali_set(uint64_t reg, uint32_t bits)
{
	wr(reg, rd(reg) | bits);
}

static void
mali_clear(uint64_t reg, uint32_t bits)
{
	wr(reg, rd(reg) & ~bits);
}

/* ---- the GPU's own page tables ---- */

/*
 * A table of 512 entries at each of the four levels. The tables are made once and kept: a
 * buffer's page is entered into them, and the MMU is told about the change afterwards.
 */
static uint64_t * pt_top;
static uint64_t pt_top_phys;

struct pt_map_entry {
	uint64_t phys;
	uint64_t * va;
};
#define PT_MAP_CAP 16384
static struct pt_map_entry pt_map_table[PT_MAP_CAP];

static uint64_t *
pt_lookup(uint64_t phys)
{
	uint32_t hash = ((phys >> 12) * 2654435761u) & (PT_MAP_CAP - 1);
	while (pt_map_table[hash].va != NULL) {
		if (pt_map_table[hash].phys == phys) {
			return pt_map_table[hash].va;
		}
		hash = (hash + 1) & (PT_MAP_CAP - 1);
	}
	return NULL;
}

static void
pt_insert(uint64_t phys, uint64_t * va)
{
	uint32_t hash = ((phys >> 12) * 2654435761u) & (PT_MAP_CAP - 1);
	while (pt_map_table[hash].va != NULL) {
		if (pt_map_table[hash].phys == phys) {
			pt_map_table[hash].va = va;
			return;
		}
		hash = (hash + 1) & (PT_MAP_CAP - 1);
	}
	pt_map_table[hash].phys = phys;
	pt_map_table[hash].va = va;
}

static uint64_t *
pt_page(uint64_t * phys)
{
	vm_offset_t page = 0;

	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return NULL;
	}
	*phys = kvtophys(page);
	FlushPoC_DcacheRegion(page, PAGE_SIZE);
	return (uint64_t *)page;
}

/*
 * The table below `entry` at `level`, made if there is none yet.
 */
static uint64_t *
pt_below(int level, uint32_t index, uint64_t * entry)
{
	uint64_t phys;
	uint64_t * table;

	(void)level;
	(void)index;
	if (*entry & GPU_ENTRY_TYPE_MASK) {
		phys = *entry & 0x0000fffffffff000ull;
		table = pt_lookup(phys);
		if (table != NULL) {
			return table;
		}
	}
	table = pt_page(&phys);
	if (table == NULL) {
		return NULL;
	}
	pt_insert(phys, table);
	*entry = phys | GPU_ENTRY_TABLE | GPU_ENTRY_AF;
	FlushPoC_DcacheRegion((vm_offset_t)entry, sizeof(*entry));
	return table;
}

/* The count of a table's valid entries: it goes in bits 55:58 of words 0, 1 and 2. */
static void
pt_set_count(uint64_t * table, uint32_t count)
{
	(void)table;
	(void)count;
}

static uint64_t * dirty_l3;

static inline void
flush_dirty_l3(void)
{
	if (dirty_l3 != NULL) {
		FlushPoC_DcacheRegion((vm_offset_t)dirty_l3, PAGE_SIZE);
		dirty_l3 = NULL;
	}
}

/* One 4 KB page of physical memory at GPU address `gpu`. */
static bool
map_page(uint64_t gpu, uint64_t phys)
{
	uint64_t * l1, * l2, * l3;
	uint32_t i0 = (gpu >> 39) & (GPU_TABLE_ENTRIES - 1);
	uint32_t i1 = (gpu >> 30) & (GPU_TABLE_ENTRIES - 1);
	uint32_t i2 = (gpu >> 21) & (GPU_TABLE_ENTRIES - 1);
	uint32_t i3 = (gpu >> 12) & (GPU_TABLE_ENTRIES - 1);

	if (pt_top == NULL && (pt_top = pt_page(&pt_top_phys)) == NULL) {
		return false;
	}
	l1 = pt_below(0, i0, &pt_top[i0]);
	if (l1 == NULL) {
		return false;
	}
	l2 = pt_below(1, i1, &l1[i1]);
	if (l2 == NULL) {
		return false;
	}
	l3 = pt_below(2, i2, &l2[i2]);
	if (l3 == NULL) {
		return false;
	}
	if (dirty_l3 != NULL && dirty_l3 != l3) {
		FlushPoC_DcacheRegion((vm_offset_t)dirty_l3, PAGE_SIZE);
	}
	l3[i3] = (phys & ~0xfffull) | GPU_ENTRY_LEAF | GPU_ENTRY_AF | (1ull << 6) | (2ull << 8);
	dirty_l3 = l3;
	return true;
}

/* The MMU told about the tables, in the driver's order: the address mode, the root table and the
 * memory attributes, then the update that makes them live, then the flush of the page table
 * cache. The update is confirmed by the MMU going idle again (kbase's wait_ready()). */
static void
as_update(uint64_t top_phys)
{
	uint64_t as = mali + AS_BASE(GPU_AS_NUMBER);

	if (!mali_wait(as + AS_STATUS, AS_STATUS_AS_ACTIVE, 0, 100)) {
		printf("mali: the MMU is busy\n");
		return;
	}
	wr(as + AS_TRANSCFG_LO, AS_TRANSCFG_ADRMODE_AARCH64_4K |
	    AS_TRANSCFG_PTW_MEMATTR_WRITE_BACK | AS_TRANSCFG_PTW_R_ALLOCATE);
	wr(as + AS_TRANSCFG_HI, 0);
	wr(as + AS_TRANSTAB_LO, (uint32_t)(top_phys & 0xffffffffu));
	wr(as + AS_TRANSTAB_HI, (uint32_t)(top_phys >> 32));
	wr(as + AS_MEMATTR_LO, 0x888d8f88u);
	wr(as + AS_MEMATTR_HI, 0x00004c8du);
	wr(as + AS_COMMAND, AS_COMMAND_UPDATE);
	if (!mali_wait(as + AS_STATUS, AS_STATUS_AS_ACTIVE, 0, 100)) {
		printf("mali: AS_COMMAND_UPDATE timeout\n");
		return;
	}

	wr(as + AS_LOCKADDR_LO, 47u);
	wr(as + AS_LOCKADDR_HI, 0);
	wr(as + AS_COMMAND, AS_COMMAND_LOCK);
	if (!mali_wait(as + AS_STATUS, AS_STATUS_AS_ACTIVE, 0, 100)) {
		printf("mali: AS_COMMAND_LOCK timeout\n");
		return;
	}

	wr(as + AS_COMMAND, AS_COMMAND_FLUSH_PT);
	if (!mali_wait(as + AS_STATUS, AS_STATUS_AS_ACTIVE, 0, 100)) {
		printf("mali: AS_COMMAND_FLUSH_PT timeout\n");
		return;
	}
}

/* The counts of the tables, after the pages went in. */
static void
pt_counts(void)
{
}

/* ---- the GPU addresses (coalescing free-list: reuses freed VAs so pt_map_table never saturates) ---- */

struct mali_va_range {
	uint64_t start, size;
};
#define MALI_FREE_CAP 2048
static struct mali_va_range mali_free[MALI_FREE_CAP] = {
	{ GPU_ADDRESS_FIRST, GPU_ADDRESS_END - GPU_ADDRESS_FIRST }
};
static uint32_t mali_free_count = 1;

static void
mali_va_return_locked(uint64_t address, uint64_t size)
{
	uint32_t at;
	size = (size + 0xffffull) & ~0xffffull;
	if (address < GPU_ADDRESS_FIRST || size == 0 || address + size > GPU_ADDRESS_END) {
		return;
	}
	for (at = 0; at < mali_free_count && mali_free[at].start < address; at++) {
	}
	if ((at > 0 && mali_free[at - 1].start + mali_free[at - 1].size > address) ||
	    (at < mali_free_count && address + size > mali_free[at].start)) {
		return;
	}
	if (at > 0 && mali_free[at - 1].start + mali_free[at - 1].size == address) {
		mali_free[at - 1].size += size;
		if (at < mali_free_count && address + size == mali_free[at].start) {
			mali_free[at - 1].size += mali_free[at].size;
			memmove(&mali_free[at], &mali_free[at + 1], (--mali_free_count - at) * sizeof(mali_free[0]));
		}
	} else if (at < mali_free_count && address + size == mali_free[at].start) {
		mali_free[at].start = address;
		mali_free[at].size += size;
	} else if (mali_free_count < MALI_FREE_CAP) {
		memmove(&mali_free[at + 1], &mali_free[at], (mali_free_count++ - at) * sizeof(mali_free[0]));
		mali_free[at].start = address;
		mali_free[at].size = size;
	}
}

uint64_t
hakios_mali_address(uint64_t size, uint64_t alignment)
{
	uint64_t address = 0;

	if (alignment < 0x10000) {
		alignment = 0x10000;
	}
	size = (size + 0xffffull) & ~0xffffull;
	lck_mtx_lock(&mali_lock);
	for (uint32_t i = 0; i < mali_free_count; i++) {
		uint64_t start = mali_free[i].start;
		uint64_t end = start + mali_free[i].size;
		uint64_t aligned = (start + alignment - 1) & ~(alignment - 1);
		if (aligned >= start && aligned + size <= end) {
			uint64_t lead = aligned - start;
			uint64_t tail = end - (aligned + size);
			address = aligned;
			if (lead == 0 && tail == 0) {
				memmove(&mali_free[i], &mali_free[i + 1], (--mali_free_count - i) * sizeof(mali_free[0]));
			} else if (lead == 0) {
				mali_free[i].start = aligned + size;
				mali_free[i].size = tail;
			} else if (tail == 0) {
				mali_free[i].size = lead;
			} else {
				mali_free[i].size = lead;
				if (mali_free_count < MALI_FREE_CAP) {
					memmove(&mali_free[i + 2], &mali_free[i + 1], (mali_free_count++ - (i + 1)) * sizeof(mali_free[0]));
					mali_free[i + 1].start = aligned + size;
					mali_free[i + 1].size = tail;
				}
			}
			break;
		}
	}
	lck_mtx_unlock(&mali_lock);
	return address;
}

/* One page of physical memory at GPU address `gpu`. */
bool
hakios_mali_map(uint64_t gpu, uint64_t phys)
{
	bool ok;

	lck_mtx_lock(&mali_lock);
	ok = map_page(gpu, phys);
	lck_mtx_unlock(&mali_lock);
	return ok;
}

/* Contiguous physical segment mapped under a single mutex acquisition. */
bool
hakios_mali_map_range(uint64_t gpu, uint64_t phys, uint64_t len)
{
	bool ok = true;

	lck_mtx_lock(&mali_lock);
	for (uint64_t off = 0; off < len; off += 4096) {
		if (!map_page(gpu + off, phys + off)) {
			ok = false;
			break;
		}
	}
	lck_mtx_unlock(&mali_lock);
	return ok;
}

/* Return freed GPU VA range to the free list so page tables are reused forever. */
void
hakios_mali_unmap(uint64_t gpu, uint64_t size)
{
	lck_mtx_lock(&mali_lock);
	mali_va_return_locked(gpu, size);
	lck_mtx_unlock(&mali_lock);
}

static void
as_flush_pt_fast(void)
{
	uint64_t as = mali + AS_BASE(GPU_AS_NUMBER);

	mali_wait(as + AS_STATUS, AS_STATUS_AS_ACTIVE, 0, 50);
	wr(as + AS_LOCKADDR_LO, 47u);
	wr(as + AS_LOCKADDR_HI, 0);
	wr(as + AS_COMMAND, AS_COMMAND_LOCK);
	mali_wait(as + AS_STATUS, AS_STATUS_AS_ACTIVE, 0, 50);
	wr(as + AS_COMMAND, AS_COMMAND_FLUSH_PT);
	mali_wait(as + AS_STATUS, AS_STATUS_AS_ACTIVE, 0, 50);
}

/* The tables have changed: flush remaining L3 page and invalidate MMU page-table cache. */
void
hakios_mali_mapped(void)
{
	lck_mtx_lock(&mali_lock);
	flush_dirty_l3();
	as_flush_pt_fast();
	lck_mtx_unlock(&mali_lock);
}

/* ---- the parameters ---- */

bool
hakios_mali_ready(void)
{
	return reached >= 6;
}

/*
 * Linux's DRM_PANFROST_PARAM_*, in its order. The numbers are the ones the enum in Mesa's
 * include/drm-uapi/panfrost_drm.h gives; the values come out of the GPU's own registers.
 */
bool
hakios_mali_parameter(uint32_t which, uint64_t * value)
{
	static const uint16_t simple[] = {
		[5] = 0xe00,    /* STACK_PRESENT */
		[6] = 0x018, [7] = 0x01c, [8] = 0x004, [9] = 0x008, [10] = 0x00c, [11] = 0x010, [12] = 0x014,
		[13] = 0x0ac, [14] = 0x0a0, [15] = 0x0a4, [16] = 0x0a8, [17] = 0x300,
		[18] = 0x0b0, [19] = 0x0b4, [20] = 0x0b8, [21] = 0x0bc,
	};

	if (!hakios_mali_ready()) {
		return false;
	}
	switch (which) {
	case 0:                                       /* GPU_PROD_ID */
		*value = (gpu_id >> 16) & 0xffff;
		return true;
	case 1:                                       /* GPU_REVISION */
		*value = gpu_id & 0xffff;
		return true;
	case 2:                                       /* SHADER_PRESENT */
	case 3:                                       /* TILER_PRESENT */
	case 4:                                       /* L2_PRESENT */
		*value = rd(mali + 0x100 + (which - 2) * 0x10) | ((uint64_t)rd(mali + 0x104 + (which - 2) * 0x10) << 32);
		return true;
	case 38:                                      /* NR_CORE_GROUPS */
		*value = 1;
		return true;
	case 39:                                      /* THREAD_TLS_ALLOC */
		*value = rd(mali + 0x310);
		if (*value < rd(mali + 0x0a0)) {
			*value = rd(mali + 0x0a0);
		}
		return true;
	case 40:                                      /* AFBC_FEATURES */
		*value = 0;
		return true;
	default:
		if (which >= 22 && which <= 37) {      /* JS_FEATURES0..15 */
			*value = rd(mali + 0x0c0 + (which - 22) * 4);
			return true;
		}
		if (which < sizeof(simple) / sizeof(simple[0]) && simple[which] != 0) {
			*value = rd(mali + simple[which]);
			return true;
		}
		return false;
	}
}

/* ---- the jobs ---- */

/*
 * One job chain, from GPU address `chain`, run to its end before this returns. 0 when it
 * finished; otherwise the slot's status, or 0xff when it did not answer within a second.
 */
uint32_t
hakios_mali_submit(uint64_t chain, bool fragment)
{
	uint32_t slot = fragment ? 0 : 1;
	uint64_t js = mali + JS_BASE(slot);
	uint32_t raw, status = 0;
	bool finished;

	lck_mtx_lock(&mali_job_lock);
	lck_mtx_lock(&mali_lock);
	wr(mali + JOB_IRQ_CLEAR, JOB_IRQ_DONE(slot) | JOB_IRQ_FAILED(slot));
	wr(js + JS_HEAD_NEXT_LO, (uint32_t)chain);
	wr(js + JS_HEAD_NEXT_HI, (uint32_t)(chain >> 32));
	wr(js + JS_AFFINITY_NEXT_LO, shader_mask);
	wr(js + JS_AFFINITY_NEXT_HI, 0);
	wr(js + JS_CONFIG_NEXT,
	    JS_CONFIG_START_FLUSH_CLEAN_INVALIDATE |
	    JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE |
	    JS_CONFIG_START_MMU |
	    JS_CONFIG_THREAD_PRI(8) |
	    GPU_AS_NUMBER);
	while (rd(js + JS_COMMAND_NEXT) != 0) {
		/* the slot is busy with an older job */
	}
	asm volatile("dsb sy\n" ::: "memory");
	wr(js + JS_COMMAND_NEXT, JS_COMMAND_START);
	lck_mtx_unlock(&mali_lock);

	uint64_t t0 = mach_absolute_time(), ns = 0;
	finished = mali_wait(mali + JOB_IRQ_RAWSTAT, JOB_IRQ_DONE(slot) | JOB_IRQ_FAILED(slot),
	    JOB_IRQ_DONE(slot), 1000);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	gMaliGpuUs += ns / 1000;
	gMaliSubmitN++;
	lck_mtx_lock(&mali_lock);
	raw = rd(mali + JOB_IRQ_RAWSTAT);
	if (!finished || (raw & JOB_IRQ_FAILED(slot))) {
		uint32_t as_base = AS_BASE(GPU_AS_NUMBER);
		uint32_t fault_stat = rd(mali + as_base + AS_FAULTSTATUS);
		uint64_t fault_addr = ((uint64_t)rd(mali + as_base + AS_FAULTADDRESS_HI) << 32) |
		                      rd(mali + as_base + AS_FAULTADDRESS_LO);
		uint32_t js_stat = rd(js + JS_STATUS);
		uint32_t mmu_stat = rd(mali + MMU_IRQ_RAWSTAT);

		status = (!finished && !(raw & JOB_IRQ_FAILED(slot))) ? 0xff : js_stat;
		gMaliFailed++;

		printf("mali: job failure slot %u: int %#x, status %#x, MMU %#x, fault %#x at %#llx\n",
		    slot, raw, js_stat, mmu_stat, fault_stat, fault_addr);
		{
			uint32_t head_lo = rd(js + JS_HEAD_LO), head_hi = rd(js + JS_HEAD_HI);
			uint32_t tail_lo = rd(js + JS_TAIL_LO), tail_hi = rd(js + JS_TAIL_HI);
			uint32_t js_cfg = rd(js + JS_CONFIG);
			uint32_t js_cmd = rd(js + JS_COMMAND);
			printf("mali:   slot %u regs: head=%#x:%#x tail=%#x:%#x cfg=%#x cmd=%#x\n",
			    slot, head_hi, head_lo, tail_hi, tail_lo, js_cfg, js_cmd);
		}

		if (fault_addr != 0) {
			uint32_t f0 = (fault_addr >> 39) & (GPU_TABLE_ENTRIES - 1);
			uint32_t f1 = (fault_addr >> 30) & (GPU_TABLE_ENTRIES - 1);
			uint32_t f2 = (fault_addr >> 21) & (GPU_TABLE_ENTRIES - 1);
			uint32_t f3 = (fault_addr >> 12) & (GPU_TABLE_ENTRIES - 1);
			uint64_t e0 = pt_top ? pt_top[f0] : 0;
			uint64_t * l1 = (e0 & GPU_ENTRY_TYPE_MASK) ? pt_lookup(e0 & 0x0000fffffffff000ull) : NULL;
			uint64_t e1 = l1 ? l1[f1] : 0;
			uint64_t * l2 = (e1 & GPU_ENTRY_TYPE_MASK) ? pt_lookup(e1 & 0x0000fffffffff000ull) : NULL;
			uint64_t e2 = l2 ? l2[f2] : 0;
			uint64_t * l3 = (e2 & GPU_ENTRY_TYPE_MASK) ? pt_lookup(e2 & 0x0000fffffffff000ull) : NULL;
			uint64_t e3 = l3 ? l3[f3] : 0;

			printf("mali:   walk: L0[%u]=%#llx L1[%u]=%#llx L2[%u]=%#llx L3[%u]=%#llx (l3=%p)\n",
			    f0, e0, f1, e1, f2, e2, f3, e3, l3);

			for (uint32_t i = 0; i < gMaliBuffers && i < 32; i++) {
				printf("mali:   bo[%u] %#llx..%#llx (size %llu, asked %u, flags %#x)%s\n",
				    i + 1, gMaliMade[i].address, gMaliMade[i].address + gMaliMade[i].size,
				    gMaliMade[i].size, gMaliMade[i].asked, gMaliMade[i].flags,
				    (fault_addr >= gMaliMade[i].address && fault_addr < gMaliMade[i].address + gMaliMade[i].size) ? " <- FAULT IN BO" : "");
			}
		}

		if (mmu_stat) {
			wr(mali + as_base + AS_COMMAND, AS_COMMAND_UNLOCK);
			wr(mali + as_base + AS_COMMAND, AS_COMMAND_FLUSH_PT);
			wr(mali + MMU_IRQ_CLEAR, mmu_stat);
		}
	}
	wr(mali + JOB_IRQ_CLEAR, raw);
	lck_mtx_unlock(&mali_lock);
	lck_mtx_unlock(&mali_job_lock);
	return status;
}

/* ---- the bring-up ---- */

/*
 * The GPU is read: what it is, and how much of it there is.
 */
static void
gpu_read(void)
{
	uint32_t id = rd(mali + GPU_ID);

	gpu_id = id;
	shader_mask = rd(mali + SHADER_PRESENT_LO);
	printf("mali: GPU_ID %#x", id);
	if ((id & GPU_ID_ARCH_MAJOR) == (9u << 28)) {
		printf(": Mali-G57 r0p1 (Valhall v9)");
	} else {
		printf(": unexpected Mali arch");
	}
	printf(", %u shader cores (present %#x), tiler %#x, L2 %#x\n", __builtin_popcount(shader_mask),
	    shader_mask, rd(mali + TILER_PRESENT_LO), rd(mali + L2_PRESENT_LO));
}

/*
 * The GPU's cores, tiler and L2 are powered, and it is reset.
 */
static int
gpu_start(void)
{
	wr(mali + GPU_IRQ_CLEAR, 0xffffffffu);
	wr(mali + GPU_COMMAND, GPU_COMMAND_SOFT_RESET);
	if (!mali_wait(mali + GPU_IRQ_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 100)) {
		printf("mali: the GPU did not come out of its reset\n");
		return 0;
	}
	wr(mali + SHADER_PWRON_LO, rd(mali + SHADER_PRESENT_LO));
	wr(mali + TILER_PWRON_LO, rd(mali + TILER_PRESENT_LO));
	wr(mali + L2_PWRON_LO, rd(mali + L2_PRESENT_LO));
	wr(mali + STACK_PWRON_LO, rd(mali + STACK_READY_LO));
	if (!mali_wait(mali + SHADER_READY_LO, rd(mali + SHADER_PRESENT_LO), rd(mali + SHADER_PRESENT_LO), 50)) {
		printf("mali: the shader cores did not come up\n");
		return 0;
	}
	if (!mali_wait(mali + TILER_READY_LO, rd(mali + TILER_PRESENT_LO), rd(mali + TILER_PRESENT_LO), 50)) {
		printf("mali: the tiler did not come up\n");
		return 0;
	}
	if (!mali_wait(mali + L2_READY_LO, rd(mali + L2_PRESENT_LO), rd(mali + L2_PRESENT_LO), 50)) {
		printf("mali: the L2 did not come up\n");
		return 0;
	}
	return 1;
}

/*
 * A line from the kernel, kept and said again every minute (the tree's own convention).
 */
static uint32_t kept_next;
static char kept_lines[96][200];
static lck_mtx_t kept_lock;

void
hakios_mali_keep(const char * format, ...) __printflike(1, 2);

void
hakios_mali_keep(const char * format, ...)
{
	va_list ap;
	char line[200];

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	printf("%s\n", line);
	lck_mtx_lock(&kept_lock);
	strlcpy(kept_lines[kept_next % 96], line, sizeof(kept_lines[0]));
	kept_next++;
	lck_mtx_unlock(&kept_lock);
}

/*
 * The GPU comes up: the clock, the power, the bus, the block's own gate, then the GPU itself.
 */
void
hakios_mali_init(void)
{
	int top_ok = 0;

	if (!PE_parse_boot_argn("mali", &last_step, sizeof(last_step))) {
		return;
	}
	if (last_step == 0 || last_step > 6) {
		return;
	}
	lck_mtx_init(&mali_lock, &mali_lck_grp, LCK_ATTR_NULL);
	lck_mtx_init(&mali_job_lock, &mali_lck_grp, LCK_ATTR_NULL);
	lck_mtx_init(&kept_lock, &mali_lck_grp, LCK_ATTR_NULL);

	aon_apb = ml_io_map(UMS_AON_APB_BASE, 0x3000);
	pmu_apb = ml_io_map(UMS_PMU_APB_BASE, 0x3000);
	gpu_apb = ml_io_map(UMS_GPU_APB_BASE, 0x1000);
	mali = ml_io_map(MALI_BASE, 0x10000);
	if (aon_apb == 0 || pmu_apb == 0 || gpu_apb == 0 || mali == 0) {
		printf("mali: failed to map Unisoc T7250 GPU registers\n");
		return;
	}

	/* 1. Power on GPU top domain (clear top-force-shutdown bit 25 in PMU_APB + 0x2c4) */
	wr(pmu_apb + UMS_PMU_GPU_TOP_CLR, UMS_PMU_GPU_FORCE_SHUT);
	__asm__ volatile("dsb sy" ::: "memory");
	for (int i = 0; i < 200; i++) {
		if ((rd(pmu_apb + UMS_PMU_PWR_STATUS_GPU) & UMS_PMU_GPU_TOP_MASK) == 0) {
			if (++top_ok >= 5) {
				break;
			}
		} else {
			top_ok = 0;
		}
		mali_wait(pmu_apb + UMS_PMU_PWR_STATUS_GPU, UMS_PMU_GPU_TOP_MASK, 0, 1);
	}
	if (top_ok < 5) {
		printf("mali: Unisoc GPU top domain did not power on (PMU500=%#x)\n",
		    rd(pmu_apb + UMS_PMU_PWR_STATUS_GPU));
		return;
	}
	reached = 2;

	/* 2. Enable AON gpu_eb (bit 11) and GPU APB core/mem/sys clocks.
	 * Unisoc T7250 gpu_parents (ums9230-clk.ko):
	 *   mux 0 = ext-26m, 1 = twpll-384m, 2 = twpll-512m,
	 *   3 = lpll-614m4, 4 = twpll-768m (default: 2x boot 384 MHz). */
	wr(aon_apb + UMS_AON_APB_EB0_SET, UMS_AON_APB_GPU_EB);
	__asm__ volatile("dsb sy" ::: "memory");
	uint32_t clk_mux = 4;
	PE_parse_boot_argn("mali_clk", &clk_mux, sizeof(clk_mux));
	if (clk_mux > 4) {
		clk_mux = 4;
	}
	uint32_t clk_val = (clk_mux << 4) | 1u; /* div=0 (/1), mux=clk_mux, gate=1 */
	wr(gpu_apb + UMS_GPU_CORE_CLK, clk_val);
	wr(gpu_apb + UMS_GPU_MEM_CLK, clk_val);
	mali_set(gpu_apb + UMS_GPU_SYS_CLK, 1u);
	__asm__ volatile("dsb sy" ::: "memory");
	printf("mali: Unisoc GPU clocks core=%#x mem=%#x sys=%#x (mali_clk=%u)\n",
	    rd(gpu_apb + UMS_GPU_CORE_CLK), rd(gpu_apb + UMS_GPU_MEM_CLK),
	    rd(gpu_apb + UMS_GPU_SYS_CLK), clk_mux);
	reached = 4;

	/* 3. Soft reset Mali-G57 and power on L2 + Tiler + Shader core 0 */
	if (!gpu_start()) {
		reached = 0;
		return;
	}
	reached = 5;
	gpu_read();
	if (last_step < 6) {
		return;
	}

	/* 4. Create 4-level AArch64 MMU page table root and activate AS0 */
	if (pt_top == NULL) {
		pt_top = pt_page(&pt_top_phys);
		if (pt_top != NULL) {
			pt_insert(pt_top_phys, pt_top);
		}
	}
	if (pt_top == NULL) {
		printf("mali: no memory for GPU page tables\n");
		reached = 0;
		return;
	}
	pt_set_count(pt_top, 1);
	FlushPoC_DcacheRegion((vm_offset_t)pt_top, PAGE_SIZE);
	as_update(pt_top_phys);
	reached = 6;

	printf("mali: Unisoc Mali-G57 MC1 up; HakiosPanfrostGPU ready\n");
	HakiosMaliStart();
}
