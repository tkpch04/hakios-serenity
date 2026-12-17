/*
 * sprdloader entry for Redmi A5 (serenity, Unisoc T7250 / UMS9230E).
 *
 * Unisoc U-Boot starts this as a standard Linux arm64 Image at 0x80080000,
 * x0 = DTB address (0x9df00000), MMU and caches off.
 * Adapted from the HakiOS bare-metal chainboot architecture.
 */
.global _start
.global drop_to_el1
.global el2_to_el1_secondary_stub
.global el2_to_el1_secondary_stub_end
.global xnu_touch_stub
.global xnu_touch_ptrs
.global xnu_touch_stub_end
.global jump_to_kernel
.global chain_stub
.global chain_stub_end
.global xnu_return_stub
.global psci_system_reset
.global psci_cpu_on
.global psci_cpu_off
.global watcher_entry
.global mmu_on
.global dcache_clean_range
.global irq_wait
.section .text.boot

_start:
    /* Standard Linux ARM64 Image header (64 bytes); tools/chainboot_serenity.py fills image_size, res2, res3 */
    b       primary_entry       /* code0 */
    .word   0                   /* code1 */
    .quad   0                   /* text_offset (matches stock boot_b) */
    .quad   0x04000000          /* image_size */
    .quad   0x0a                /* flags: little-endian, 4K pages, anywhere */
    .quad   0                   /* res2: length of Android's Image (at CHAIN_OFFSET) */
    .quad   0                   /* res3: offset of the XNU payload ("XNUP") from _start */
    .quad   0                   /* res4 */
    .ascii  "ARM\x64"
    .word   0

primary_entry:
    msr     daifset, #0xf
    mov     x19, x0             /* save U-Boot DTB pointer */

    mrs     x1, CurrentEL
    lsr     x1, x1, #2
    adrp    x2, sprd_vectors
    add     x2, x2, :lo12:sprd_vectors
    cmp     x1, #2
    b.ne    10f
    msr     vbar_el2, x2
    b       20f
10: msr     vbar_el1, x2
20:
    /* Stack 32 KiB below _start (0x80078000; 0x80005000..0x8007ffff is free RAM) */
    adr     x0, _start
    sub     x0, x0, #0x8000
    mov     sp, x0

    /* Clear BSS */
    adrp    x0, __bss_start
    add     x0, x0, :lo12:__bss_start
    adrp    x1, __bss_end
    add     x1, x1, :lo12:__bss_end
1:  cmp     x0, x1
    b.ge    2f
    str     xzr, [x0], #8
    b       1b
2:
    mov     x0, x19
    bl      sprdloader_main
3:  wfe
    b       3b

/*
 * drop_to_el1(): if running at EL2, configure EL2 cleanly for an EL1 OS (XNU)
 * and drop to EL1h, returning to the caller (x30) with the same stack pointer.
 */
drop_to_el1:
    mrs     x0, CurrentEL
    lsr     x0, x0, #2
    cmp     x0, #2
    b.ne    1f

    /* Enable EL1 access to physical counter & timer; zero virtual offset */
    mrs     x0, cnthctl_el2
    orr     x0, x0, #3
    msr     cnthctl_el2, x0
    msr     cntvoff_el2, xzr

    /* Enable GICv3 system register access at EL1 (ICC_SRE_EL2: Enable|DIB|DFB|SRE) */
    mrs     x0, icc_sre_el2
    orr     x0, x0, #0xf
    msr     icc_sre_el2, x0
    isb
    msr     ich_hcr_el2, xzr

    /* Disable FP/SIMD, debug, and system register traps to EL2 */
    mov     x0, #0x33ff
    msr     cptr_el2, x0
    msr     mdcr_el2, xzr
    msr     hstr_el2, xzr
    msr     vttbr_el2, xzr

    /* Mirror real MIDR/MPIDR to EL1 */
    mrs     x0, midr_el1
    msr     vpidr_el2, x0
    mrs     x0, mpidr_el1
    msr     vmpidr_el2, x0

    /* HCR_EL2: RW=1 (AArch64 EL1), all IRQs/FIQs/SErrors stay at EL1 */
    mov     x0, #(1 << 31)
    msr     hcr_el2, x0

    /* Clean EL1 control register (MMU/caches off) and install EL1 vectors */
    ldr     x0, =0x30d00800
    msr     sctlr_el1, x0
    adrp    x0, sprd_vectors
    add     x0, x0, :lo12:sprd_vectors
    msr     vbar_el1, x0

    /* Preserve stack pointer and return to caller in EL1h */
    mov     x0, sp
    msr     sp_el1, x0
    mov     x0, #0x3c5          /* EL1h, DAIF masked */
    msr     spsr_el2, x0
    msr     elr_el2, x30
    isb
    eret
1:  ret

/*
 * Position-independent EL2->EL1 trampoline copied to SMP_TRAMPOLINE_PA (0x86010000, < 4 GiB
 * so Unisoc ATF accepts PSCI_CPU_ON). Reads target 64-bit PA (_reset_vector) from
 * SMP_TRAMPOLINE_PA + 0x100, drops EL2 -> EL1h cleanly, and branches to it.
 */
el2_to_el1_secondary_stub:
    mrs     x9, CurrentEL
    lsr     x9, x9, #2
    cmp     x9, #2
    b.ne    1f
    mrs     x9, cnthctl_el2
    orr     x9, x9, #3
    msr     cnthctl_el2, x9
    msr     cntvoff_el2, xzr
    mrs     x9, icc_sre_el2
    orr     x9, x9, #0xf
    msr     icc_sre_el2, x9
    isb
    msr     ich_hcr_el2, xzr
    mov     x9, #0x33ff
    msr     cptr_el2, x9
    msr     mdcr_el2, xzr
    msr     hstr_el2, xzr
    msr     vttbr_el2, xzr
    mrs     x9, midr_el1
    msr     vpidr_el2, x9
    mrs     x9, mpidr_el1
    msr     vmpidr_el2, x9
    mov     x9, #(1 << 31)
    msr     hcr_el2, x9
    movz    x9, #0x0800
    movk    x9, #0x30d0, lsl #16
    msr     sctlr_el1, x9
    mov     x9, #0x3c5
    msr     spsr_el2, x9
    adr     x9, el2_to_el1_secondary_stub
    ldr     x9, [x9, #0x100]
    msr     elr_el2, x9
    isb
    eret
1:  adr     x9, el2_to_el1_secondary_stub
    ldr     x9, [x9, #0x100]
    br      x9
el2_to_el1_secondary_stub_end:

/*
 * xnu_touch_stub: position-independent AArch64 stub stamped over unused _hakios_goodix_init
 * in prebuilt/hakios-kernel. Maps TOUCH_SHARED_PA (0x170210000) uncached and runs a 125 Hz
 * (8 ms) thread_call draining touch/button events from core 0x500 into _hakios_touch_post.
 */
.balign 8
xnu_touch_stub:
    sub     sp, sp, #0x30
    stp     x29, x30, [sp, #0x00]
    stp     x19, x20, [sp, #0x10]
    mov     x29, sp
    adr     x19, xnu_touch_ptrs
    ldr     x0, [x19, #40]              /* TOUCH_SHARED_PA */
    mov     x1, #0x4000
    mov     w2, #6                      /* VM_WIMG_WCOMB */
    ldr     x9, [x19, #0]               /* _ml_io_map_unmappable */
    blr     x9
    cbz     x0, 1f
    mov     x20, x0                     /* ring_va */
    ldr     x8, [x20, #0]               /* ring_va->magic */
    ldr     x9, [x19, #48]              /* TOUCH_RING_MAGIC */
    cmp     x8, x9
    b.ne    1f
    adr     x0, xnu_touch_poll
    mov     x1, x20
    ldr     x9, [x19, #8]               /* _thread_call_allocate */
    blr     x9
    cbz     x0, 1f
    str     x0, [x20, #8]               /* ring_va->kcall */
    mov     w0, #50                     /* first poll in 50 ms */
    movz    w1, #0x4240
    movk    w1, #0x000f, lsl #16        /* 1000000 (NSEC_PER_MSEC) */
    add     x2, sp, #0x20
    ldr     x9, [x19, #24]              /* _clock_interval_to_deadline */
    blr     x9
    ldr     x0, [x20, #8]
    ldr     x1, [sp, #0x20]
    ldr     x9, [x19, #16]              /* _thread_call_enter_delayed */
    blr     x9
1:  ldp     x19, x20, [sp, #0x10]
    ldp     x29, x30, [sp, #0x00]
    add     sp, sp, #0x30
    ret

xnu_touch_poll:
    sub     sp, sp, #0x40
    stp     x29, x30, [sp, #0x00]
    stp     x19, x20, [sp, #0x10]
    stp     x21, x22, [sp, #0x20]
    mov     x29, sp
    mov     x20, x0                     /* ring_va */
    adr     x19, xnu_touch_ptrs
2:  ldr     w21, [x20, #128]            /* head */
    ldr     w22, [x20, #256]            /* tail */
    dmb     ld
    cmp     w21, w22
    b.eq    3f
    and     w8, w21, #127
    add     x9, x20, #384               /* &ring_va->ev[0] */
    add     x9, x9, x8, lsl #4          /* &ring_va->ev[idx] */
    ldp     w0, w1, [x9, #0]            /* type, finger */
    ldp     w2, w3, [x9, #8]            /* x, y */
    add     w21, w21, #1
    str     w21, [x20, #128]
    dmb     ishst
    ldr     x10, [x19, #32]             /* _hakios_touch_post */
    blr     x10
    b       2b
3:  mov     w0, #4                      /* 4 ms = 250 Hz */
    movz    w1, #0x4240
    movk    w1, #0x000f, lsl #16        /* 1000000 */
    add     x2, sp, #0x30
    ldr     x9, [x19, #24]              /* _clock_interval_to_deadline */
    blr     x9
    ldr     x0, [x20, #8]
    ldr     x1, [sp, #0x30]
    ldr     x9, [x19, #16]              /* _thread_call_enter_delayed */
    blr     x9
    ldp     x21, x22, [sp, #0x20]
    ldp     x19, x20, [sp, #0x10]
    ldp     x29, x30, [sp, #0x00]
    add     sp, sp, #0x40
    ret

.balign 8
xnu_touch_ptrs:
    .quad   0                           /* [0] _ml_io_map_unmappable */
    .quad   0                           /* [1] _thread_call_allocate */
    .quad   0                           /* [2] _thread_call_enter_delayed */
    .quad   0                           /* [3] _clock_interval_to_deadline */
    .quad   0                           /* [4] _hakios_touch_post */
    .quad   0                           /* [5] TOUCH_SHARED_PA */
    .quad   0                           /* [6] TOUCH_RING_MAGIC */
    .quad   0
xnu_touch_stub_end:

/* jump_to_kernel(entry_pa, boot_args_pa): enter XNU at EL1h, MMU and caches off */
jump_to_kernel:
    msr     daifset, #0xf
    mov     x16, x0
    mov     x17, x1
    bl      drop_to_el1
    mrs     x2, sctlr_el1
    bic     x2, x2, #0x1
    bic     x2, x2, #0x4
    bic     x2, x2, #0x1000
    msr     sctlr_el1, x2
    isb
    ic      iallu
    dsb     sy
    isb
    mov     x0, x17
    br      x16

/*
 * chain_stub(dtb, dst, src, len, entry): position-independent copier that moves
 * the stock Android Image back down over _start and jumps to it cleanly.
 */
chain_stub:
1:  ldr     x6, [x2], #8
    str     x6, [x1], #8
    subs    x3, x3, #8
    b.hi    1b
    dsb     sy
    ic      iallu
    dsb     sy
    isb
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    br      x4
chain_stub_end:

/*
 * xnu_return_stub: XNU jumps here via loader_stub_slot[1] on orderly exit, panic,
 * or early exception.
 * x0 = log PA, x1 = log length, x2 = reason (0 end, 1 early exc, 2 checkpoint),
 * x3 = code (ESR), x4 = ELR, x5 = FAR.
 */
xnu_return_stub:
    msr     daifset, #0xf
    mov     x19, x0
    mov     x20, x1
    mov     x21, x2
    mov     x22, x3
    mov     x23, x4
    mov     x24, x5
    mov     x25, x29
    mov     x26, x30
    bl      dcache_clean_all
    mrs     x9, sctlr_el1
    bic     x9, x9, #0x1
    bic     x9, x9, #0x4
    bic     x9, x9, #0x1000
    msr     sctlr_el1, x9
    isb
    ic      iallu
    tlbi    vmalle1
    dsb     sy
    isb
    adrp    x9, sprd_vectors
    add     x9, x9, :lo12:sprd_vectors
    msr     vbar_el1, x9
    adrp    x9, xnu_fp
    add     x9, x9, :lo12:xnu_fp
    str     x25, [x9]
    str     x26, [x9, #8]
    mrs     x10, tcr_el1
    str     x10, [x9, #16]
    mrs     x10, ttbr1_el1
    str     x10, [x9, #24]
    adr     x9, _start
    sub     sp, x9, #0x8000
    mov     x0, x19
    mov     x1, x20
    mov     x2, x21
    mov     x3, x22
    mov     x4, x23
    mov     x5, x24
    bl      xnu_returned
1:  wfe
    b       1b

/* Clean and invalidate every data/unified cache level up to LoC by set/way. */
dcache_clean_all:
    mrs     x0, clidr_el1
    and     w3, w0, #0x07000000
    lsr     w3, w3, #23
    cbz     w3, 5f
    mov     w10, #0
1:  add     w2, w10, w10, lsr #1
    lsr     w1, w0, w2
    and     w1, w1, #7
    cmp     w1, #2
    b.lt    4f
    msr     csselr_el1, x10
    isb
    mrs     x1, ccsidr_el1
    and     w2, w1, #7
    add     w2, w2, #4
    ubfx    w4, w1, #3, #10
    clz     w5, w4
    ubfx    w7, w1, #13, #15
2:  mov     w9, w4
3:  lsl     w6, w9, w5
    orr     w11, w10, w6
    lsl     w6, w7, w2
    orr     w11, w11, w6
    dc      cisw, x11
    subs    w9, w9, #1
    b.ge    3b
    subs    w7, w7, #1
    b.ge    2b
4:  add     w10, w10, #2
    cmp     w3, w10
    b.gt    1b
5:  dsb     sy
    isb
    ret

/* PSCI SYSTEM_RESET through ATF (warm reset keeping DRAM / ramoops intact). */
psci_system_reset:
    ldr     x0, =0x84000009
    smc     #0
    ret

/* psci_cpu_on(mpidr, entry_pa, context): 0 on success */
psci_cpu_on:
    mov     x3, x2
    mov     x2, x1
    mov     x1, x0
    ldr     x0, =0xc4000003
    smc     #0
    ret

/* psci_cpu_off(): cleanly power off current secondary core in ATF */
psci_cpu_off:
    ldr     x0, =0x84000002
    smc     #0
1:  wfe
    b       1b

/* Second core rescue watcher entry */
watcher_entry:
    msr     daifset, #0xf
    adr     x9, _start
    sub     sp, x9, #0x18000
    bl      drop_to_el1
    adrp    x9, sprd_vectors
    add     x9, x9, :lo12:sprd_vectors
    msr     vbar_el1, x9
    bl      watcher_main
1:  wfe
    b       1b

/* mmu_on(l1_table_pa): 4K granule, 39-bit identity map, MAIR 0=device, 1=WB */
mmu_on:
    ldr     x1, =0xff00
    msr     mair_el1, x1
    ldr     x1, =0x200803519
    msr     tcr_el1, x1
    msr     ttbr0_el1, x0
    isb
    tlbi    vmalle1
    dsb     sy
    isb
    mrs     x1, sctlr_el1
    orr     x1, x1, #0x1
    orr     x1, x1, #0x4
    orr     x1, x1, #0x1000
    msr     sctlr_el1, x1
    isb
    ret

/* dcache_clean_range(va, len): clean and invalidate to PoC */
dcache_clean_range:
    add     x1, x0, x1
    bic     x0, x0, #63
1:  dc      civac, x0
    add     x0, x0, #64
    cmp     x0, x1
    b.lo    1b
    dsb     sy
    ret

/* irq_wait(until_ticks): unmask IRQ/FIQ until cntpct_el0 >= until_ticks */
irq_wait:
    mov     x9, x0
    msr     daifclr, #0x3
    isb
1:  isb
    mrs     x0, cntpct_el0
    cmp     x0, x9
    b.lo    1b
    msr     daifset, #0xf
    isb
    adrp    x0, irq_count
    add     x0, x0, :lo12:irq_count
    ldr     x0, [x0]
    ret

irq_entry:
    sub     sp, sp, #0x60
    stp     x0, x1, [sp, #0x00]
    stp     x2, x3, [sp, #0x10]
    stp     x4, x5, [sp, #0x20]
    mrs     x0, ICC_IAR1_EL1
    adrp    x1, irq_count
    add     x1, x1, :lo12:irq_count
    ldr     x2, [x1]
    add     x2, x2, #1
    str     x2, [x1]
    adrp    x1, irq_intid
    add     x1, x1, :lo12:irq_intid
    str     x0, [x1]
    mov     x3, #2
    msr     cntv_ctl_el0, x3
    msr     cntp_ctl_el0, x3
    msr     ICC_EOIR1_EL1, x0
    isb
    ldp     x4, x5, [sp, #0x20]
    ldp     x2, x3, [sp, #0x10]
    ldp     x0, x1, [sp, #0x00]
    add     sp, sp, #0x60
    eret

.macro vec off
    .balign 0x80
    mov     x0, #\off
    b       fault_common
.endm

fault_common:
    mrs     x4, CurrentEL
    lsr     x4, x4, #2
    cmp     x4, #2
    b.ne    1f
    mrs     x1, esr_el2
    mrs     x2, elr_el2
    mrs     x3, far_el2
    b       2f
1:  mrs     x1, esr_el1
    mrs     x2, elr_el1
    mrs     x3, far_el1
2:  adr     x5, _start
    sub     sp, x5, #0x10000
    bl      loader_fault
3:  wfe
    b       3b

    .balign 0x800
sprd_vectors:
    vec 0x000
    .balign 0x80
    b       irq_entry
    vec 0x100
    vec 0x180
    vec 0x200
    .balign 0x80
    b       irq_entry
    vec 0x300
    vec 0x380
    vec 0x400
    vec 0x480
    vec 0x500
    vec 0x580
    vec 0x600
    vec 0x680
    vec 0x700
    vec 0x780
