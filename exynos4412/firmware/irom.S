/*
 * MiniDroid Exynos4412 boot ROM (iROM @ 0x00000000).
 *
 * The stock Galaxy S3 (GT-I9300) kernel is built with CONFIG_ARM_TRUSTZONE
 * and talks to Samsung's secure-world firmware with "smc #0".  QEMU boots
 * the kernel in Non-secure SVC with MVBAR = 0, so this table doubles as the
 * Monitor vector table and implements the subset of Samsung's SMC ABI that
 * the I9300 kernel uses (arch/arm/mach-exynos/include/mach/smc.h):
 *
 *   SMC_CMD_INIT/INFO/SLEEP/CPU0AFTR/C15RESUME   -> return 0
 *   SMC_CMD_CPU1BOOT                              -> return 0 (pen polls)
 *   SMC_CMD_L2X0CTRL       r1 -> PL310 CTRL
 *   SMC_CMD_L2X0SETUP1     r1 tag lat, r2 data lat, r3 prefetch
 *   SMC_CMD_L2X0SETUP2     r1 power ctrl, r2 aux val, r3 aux mask
 *   SMC_CMD_L2X0INVALL / L2X0DEBUG                -> return 0
 *   SMC_CMD_REG            secure SFR read / write proxy
 *
 * Only r0-r3 may be touched (exynos_smc() declares nothing else clobbered).
 *
 * Secondary CPUs (1..3) are parked by QEMU at SMP_PEN below.  They enable
 * their GIC CPU interface and wait for the kernel to write their entry
 * point to SYSRAM_NS + 0x1C + 4 * cpu (platsmp.c, TrustZone 4412 layout).
 *
 * Build: arm-linux-gnueabi-as irom.S -o irom.o && objcopy -O binary
 * The generated words are embedded in hw/arm/exynos4412/exynos4412_irom.h
 * by scripts/gen-irom.sh.
 */
    .arch armv7-a
    .arch_extension sec
    .syntax unified
    .arm
    .text

    .equ L2CC,          0x10502000
    .equ GICC,          0x10480000
    .equ BOOT_BASE,     0x0204F01C

vectors:
    b       .               @ 0x00 reset (unused, never taken)
    b       .               @ 0x04 undef
    b       smc_handler     @ 0x08 SMC  (Monitor vector)
    b       .               @ 0x0c prefetch abort
    b       .               @ 0x10 data abort
    b       .               @ 0x14 reserved
    b       .               @ 0x18 IRQ
    b       .               @ 0x1c FIQ

smc_handler:
    cmn     r0, #101        @ SMC_CMD_REG (-101)
    beq     smc_reg
    cmn     r0, #21         @ SMC_CMD_L2X0CTRL
    beq     l2_ctrl
    cmn     r0, #22         @ SMC_CMD_L2X0SETUP1
    beq     l2_setup1
    cmn     r0, #23         @ SMC_CMD_L2X0SETUP2
    beq     l2_setup2
    mov     r0, #0
    movs    pc, lr

l2_ctrl:
    ldr     r0, =L2CC
    str     r1, [r0, #0x100]
    mov     r0, #0
    movs    pc, lr

l2_setup1:
    ldr     r0, =L2CC
    str     r1, [r0, #0x108]        @ tag RAM latency
    str     r2, [r0, #0x10c]        @ data RAM latency
    str     r3, [r0, #0xf60]        @ prefetch control
    mov     r0, #0
    movs    pc, lr

l2_setup2:
    ldr     r0, =L2CC
    str     r1, [r0, #0xf80]        @ power control
    ldr     r1, [r0, #0x104]        @ aux ctrl
    and     r1, r1, r3
    orr     r1, r1, r2
    str     r1, [r0, #0x104]
    mov     r0, #0
    movs    pc, lr

smc_reg:
    @ r1 = class[31:30] | (addr >> 2)
    lsr     r3, r1, #30
    lsl     r1, r1, #2              @ r1 = physical SFR address
    cmp     r3, #3                  @ SMC_REG_CLASS_SFR_R
    beq     reg_read
    cmp     r3, #1                  @ SMC_REG_CLASS_SFR_W
    bne     reg_done
    str     r2, [r1]
reg_done:
    mov     r0, #0
    mov     r1, #0
    movs    pc, lr
reg_read:
    ldr     r2, [r1]
    mvn     r0, #100                @ r0 = SMC_CMD_REG: "handled, r1 = status"
    mov     r1, #0
    movs    pc, lr

    .ltorg

    .balign 0x100
    .global smp_pen
smp_pen:
    mrc     p15, 0, r0, c0, c0, 5   @ MPIDR
    and     r0, r0, #3
    ldr     r2, =GICC
    mov     r1, #1
    str     r1, [r2]                @ GICC_CTLR: enable
    mov     r1, #0xff
    str     r1, [r2, #4]            @ GICC_PMR: unmask all priorities
    ldr     r3, =BOOT_BASE
    add     r3, r3, r0, lsl #2
    dsb
1:  wfi
    ldr     r1, [r3]
    tst     r1, r1
    beq     1b
    bx      r1

    .ltorg
