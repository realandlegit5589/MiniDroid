/*
 * Samsung Exynos4412 (quad Cortex-A9) SoC for the Galaxy S3 (GT-I9300).
 *
 * Memory map, interrupt routing and boot ABI follow Samsung's open-source
 * GT-I9300 kernel (arch/arm/mach-exynos, linux 3.0 "smdk4412"/midas/m0).
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 or later.
 */

#ifndef HW_ARM_EXYNOS4412_H
#define HW_ARM_EXYNOS4412_H

#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/i2c/i2c.h"
#include "target/arm/cpu-qom.h"
#include "qom/object.h"

#define EXYNOS4412_NCPUS            4

#define EXYNOS4412_DRAM_BASE        0x40000000
#define EXYNOS4412_DRAM_MAX         (2 * GiB)

#define EXYNOS4412_IROM_BASE        0x00000000
#define EXYNOS4412_IROM_SIZE        0x00010000
#define EXYNOS4412_IROM_MIRROR      0x02000000
#define EXYNOS4412_IRAM_BASE        0x02020000
#define EXYNOS4412_IRAM_SIZE        0x00040000   /* 256 KiB */
#define EXYNOS4412_SYSRAM_NS        0x0204F000

#define EXYNOS4412_CHIPID_BASE      0x10000000
#define EXYNOS4412_PMU_BASE         0x10020000
#define EXYNOS4412_CMU_BASE         0x10030000
#define EXYNOS4412_MCT_BASE         0x10050000
#define EXYNOS4412_WDT_BASE         0x10060000
#define EXYNOS4412_RTC_BASE         0x10070000
#define EXYNOS4412_TMU_BASE         0x100C0000
#define EXYNOS4412_SYSREG_BASE      0x10010000
#define EXYNOS4412_COMBINER_BASE    0x10440000
#define EXYNOS4412_GIC_CPU_BASE     0x10480000
#define EXYNOS4412_GIC_DIST_BASE    0x10490000
#define EXYNOS4412_GIC_BANK_STRIDE  0x4000
#define EXYNOS4412_SCU_BASE         0x10500000
#define EXYNOS4412_L2CC_BASE        0x10502000
#define EXYNOS4412_GPIO_RIGHT_BASE  0x11000000
#define EXYNOS4412_GPIO_LEFT_BASE   0x11400000
#define EXYNOS4412_FIMD0_BASE       0x11C00000
#define EXYNOS4412_DSIM0_BASE       0x11C80000
#define EXYNOS4412_MDNIE_BASE       0x11CA0000
#define EXYNOS4412_SDHCI_BASE       0x12510000   /* + 0x10000 * n, n = 0..3 */
#define EXYNOS4412_DWMMC_BASE       0x12550000
#define EXYNOS4412_EHCI_BASE        0x12580000
#define EXYNOS4412_OHCI_BASE        0x12590000
#define EXYNOS4412_PDMA0_BASE       0x12680000
#define EXYNOS4412_PDMA1_BASE       0x12690000
#define EXYNOS4412_MDMA1_BASE       0x12850000
#define EXYNOS4412_UART_BASE        0x13800000   /* + 0x10000 * n, n = 0..3 */
#define EXYNOS4412_I2C_BASE         0x13860000   /* + 0x10000 * n, n = 0..7 */
#define EXYNOS4412_PWM_BASE         0x139D0000
#define EXYNOS4412_ADC_BASE         0x126C0000   /* EXYNOS4412_PA_ADC */
#define EXYNOS4412_GPIO_AUDIO_BASE  0x03860000
#define EXYNOS4412_GPIO_C2C_BASE    0x106E0000

#define EXYNOS4412_CHIP_ID          0xE4412211   /* Exynos4412 rev 1.1 */

/* GIC: 32 private + 128 shared interrupts.  SPI(n) is GIC id n + 32. */
#define EXYNOS4412_GIC_NIRQ         160
#define EXYNOS4412_SPI(n)           (n)
#define EXYNOS4412_PPI_MCT_L        28

/* Shared peripheral interrupt numbers (irqs-exynos4.h, IRQ_SPI(x)) */
enum {
    E4412_SPI_COMBINER0  = 0,    /* combiner groups 0..15 -> SPI 0..15 */
    E4412_SPI_EINT0      = 16,   /* EINT0..15 -> SPI 16..31 */
    E4412_SPI_EINT16_31  = 32,
    E4412_SPI_MDMA0      = 33,
    E4412_SPI_PDMA0      = 35,
    E4412_SPI_PDMA1      = 36,
    E4412_SPI_TIMER0     = 37,   /* PWM timers 0..4 -> SPI 37..41 */
    E4412_SPI_WDT        = 43,
    E4412_SPI_RTC_ALARM  = 44,
    E4412_SPI_RTC_TIC    = 45,
    E4412_SPI_GPIO_XB    = 46,
    E4412_SPI_GPIO_XA    = 47,
    E4412_SPI_COMBINER18 = 48,
    E4412_SPI_COMBINER19 = 49,
    E4412_SPI_UART0      = 52,   /* UART0..3 -> SPI 52..55 */
    E4412_SPI_MCT_G0     = 57,
    E4412_SPI_I2C0       = 58,   /* I2C0..7 -> SPI 58..65 */
    E4412_SPI_USB_HOST   = 70,
    E4412_SPI_HSMMC0     = 73,   /* HSMMC0..3 -> SPI 73..76 */
    E4412_SPI_DWMCI      = 77,
    E4412_SPI_MIPIDSI0   = 79,
    E4412_SPI_COMBINER16 = 107,
    E4412_SPI_COMBINER17 = 108,
};

#define EXYNOS4412_COMBINER_NGRP    20
#define EXYNOS4412_I2C_NUMBER       8
#define EXYNOS4412_SDHCI_NUMBER     4

/* GPX0..GPX3 = 32 wakeup-capable pins in the right GPIO block */
#define EXYNOS4412_GPX_PIN(bank, pin)  ((bank) * 8 + (pin))

#define TYPE_EXYNOS4412_SOC "exynos4412"
OBJECT_DECLARE_SIMPLE_TYPE(Exynos4412State, EXYNOS4412_SOC)

struct Exynos4412State {
    SysBusDevice parent_obj;

    uint32_t num_cpus;

    ARMCPU *cpu[EXYNOS4412_NCPUS];
    DeviceState *gic;
    DeviceState *combiner;
    DeviceState *gpio_right;   /* GPX0..3 + EINT */
    DeviceState *sdhci[EXYNOS4412_SDHCI_NUMBER];
    DeviceState *fimd;
    I2CBus *i2c[EXYNOS4412_I2C_NUMBER];
    I2CBus *i2c_fuel;          /* i2c-gpio bus 14 on GPF1(4)/GPF1(5) */
    I2CBus *i2c_if_pmic;       /* i2c-gpio bus 17 on GPM2(1)/GPM2(0) */
    I2CBus *i2c_touchkey;      /* i2c-gpio bus 8 on GPL0(1)/GPL0(2) */

    MemoryRegion irom;
    MemoryRegion irom_mirror;
    MemoryRegion iram;
    MemoryRegion chipid;
    MemoryRegion gic_cpu_banks;
    MemoryRegion gic_dist_banks;
    MemoryRegion gic_cpu_alias[EXYNOS4412_NCPUS];
    MemoryRegion gic_dist_alias[EXYNOS4412_NCPUS];
};

/* Returns the qemu_irq for shared peripheral interrupt @spi (0..127). */
qemu_irq exynos4412_spi(Exynos4412State *s, int spi);
/* Returns the qemu_irq for interrupt combiner input (@grp, @bit). */
qemu_irq exynos4412_combiner_irq(Exynos4412State *s, int grp, int bit);
/* Drive an external level onto a GPX pin (keys, card detect, ...). */
void exynos4412_set_gpx_input(Exynos4412State *s, int pin, bool level);

/* Device type names implemented in exynos4412_devices.c */
#define TYPE_EXYNOS4412_COMBINER "exynos4412.combiner"
#define TYPE_EXYNOS4412_MCT      "exynos4412.mct"
#define TYPE_EXYNOS4412_CMU      "exynos4412.cmu"
#define TYPE_EXYNOS4412_PMU      "exynos4412.pmu"
#define TYPE_EXYNOS4412_GPIO     "exynos4412.gpio"
#define TYPE_EXYNOS4412_DSIM     "exynos4412.dsim"
#define TYPE_EXYNOS4412_DWMMC    "exynos4412.dwmmc"
#define TYPE_EXYNOS4412_TMU      "exynos4412.tmu"
#define TYPE_EXYNOS4412_REGFILE  "exynos4412.regfile"
#define TYPE_EXYNOS4412_ADC      "exynos4412.adc"
#define TYPE_EXYNOS4412_HDMIPHY_I2C "exynos4412.hdmiphy-i2c"

#endif /* HW_ARM_EXYNOS4412_H */
