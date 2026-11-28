/*
 * Samsung Exynos4412 SoC (Galaxy S3 GT-I9300).
 *
 * Built from QEMU's Exynos4210 peripheral models (UART, I2C, SDHCI, FIMD,
 * PWM, RTC, PL330, EHCI) plus the 4412-specific blocks in
 * exynos4412_devices.c.  Interrupt topology follows the I9300 kernel:
 *
 *   - a single GIC (PL390) at 0x10490000/0x10480000 whose distributor and
 *     CPU interface are banked per core at a 0x4000 stride
 *     (gic_bank_offset in arch/arm/mach-exynos/cpu-exynos4.c);
 *   - one 20-group interrupt combiner, groups 0..15 cascaded into SPI 0..15
 *     and 16..19 into SPI 107, 108, 48, 49 (COMBINER_MAP());
 *   - MCT local timers on PPI 28 (MCT_INT_PPI).
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/or-irq.h"
#include "hw/arm/boot.h"
#include "hw/arm/exynos4210.h"
#include "hw/intc/arm_gic.h"
#include "hw/misc/a9scu.h"
#include "hw/sd/sdhci.h"
#include "hw/usb/hcd-ehci.h"
#include "hw/usb/hcd-ohci.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "exynos4412.h"
#include "exynos4412_irom.h"

qemu_irq exynos4412_spi(Exynos4412State *s, int spi)
{
    assert(spi >= 0 && spi < EXYNOS4412_GIC_NIRQ - GIC_INTERNAL);
    return qdev_get_gpio_in(s->gic, spi);
}

qemu_irq exynos4412_combiner_irq(Exynos4412State *s, int grp, int bit)
{
    assert(grp < EXYNOS4412_COMBINER_NGRP && bit < 8);
    return qdev_get_gpio_in(s->combiner, grp * 8 + bit);
}

void exynos4412_set_gpx_input(Exynos4412State *s, int pin, bool level)
{
    qemu_set_irq(qdev_get_gpio_in(s->gpio_right, pin), level);
}

static const int combiner_cascade_spi[EXYNOS4412_COMBINER_NGRP] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    E4412_SPI_COMBINER16, E4412_SPI_COMBINER17,
    E4412_SPI_COMBINER18, E4412_SPI_COMBINER19,
};

static uint32_t chipid_regs[] = {
    EXYNOS4412_CHIP_ID,     /* 0x00 PRO_ID */
    0x00000000,             /* 0x04 PACKAGE_ID */
    0x00000000, 0x00000000,
    0x00000008,             /* 0x10 OMR: boot from eMMC 4.4 */
};

static uint64_t chipid_read(void *opaque, hwaddr off, unsigned size)
{
    uint32_t v = 0;
    if ((off >> 2) < ARRAY_SIZE(chipid_regs)) {
        v = chipid_regs[off >> 2];
    }
    return extract32(v, (off & 3) * 8, size * 8);
}

static void chipid_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
}

static const MemoryRegionOps chipid_ops = {
    .read = chipid_read,
    .write = chipid_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static DeviceState *create_simple(const char *type, hwaddr base)
{
    DeviceState *dev = qdev_new(type);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
    return dev;
}

static void create_regfile_init(const char *name, hwaddr base, uint32_t size,
                               uint32_t init_off, uint32_t init_val)
{
    DeviceState *dev = qdev_new(TYPE_EXYNOS4412_REGFILE);
    qdev_prop_set_string(dev, "name", name);
    qdev_prop_set_uint32(dev, "size", size);
    qdev_prop_set_uint32(dev, "init-offset", init_off);
    qdev_prop_set_uint32(dev, "init-value", init_val);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    /* Low priority so real devices inside the window win */
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, base, -10);
}

static void create_regfile(const char *name, hwaddr base, uint32_t size)
{
    create_regfile_init(name, base, size, 0, 0);
}

static DeviceState *pl330_create(hwaddr base, qemu_irq irq,
                                 int nreq, int nevents, int width)
{
    DeviceState *dev = qdev_new("pl330");
    DeviceState *orgate = qdev_new(TYPE_OR_IRQ);
    SysBusDevice *busdev = SYS_BUS_DEVICE(dev);

    object_property_set_link(OBJECT(dev), "memory",
                             OBJECT(get_system_memory()), &error_fatal);
    qdev_prop_set_uint8(dev, "num_events", nevents);
    qdev_prop_set_uint8(dev, "num_chnls", 8);
    qdev_prop_set_uint8(dev, "num_periph_req", nreq);
    qdev_prop_set_uint8(dev, "wr_cap", 4);
    qdev_prop_set_uint8(dev, "wr_q_dep", 8);
    qdev_prop_set_uint8(dev, "rd_cap", 4);
    qdev_prop_set_uint8(dev, "rd_q_dep", 8);
    qdev_prop_set_uint8(dev, "data_width", width);
    qdev_prop_set_uint16(dev, "data_buffer_dep", width);
    sysbus_realize_and_unref(busdev, &error_fatal);
    sysbus_mmio_map(busdev, 0, base);

    qdev_prop_set_uint16(orgate, "num-lines", nevents + 1);
    qdev_realize_and_unref(orgate, NULL, &error_fatal);
    for (int i = 0; i < nevents + 1; i++) {
        sysbus_connect_irq(busdev, i, qdev_get_gpio_in(orgate, i));
    }
    qdev_connect_gpio_out(orgate, 0, irq);
    return dev;
}

static void exynos4412_realize(DeviceState *socdev, Error **errp)
{
    Exynos4412State *s = EXYNOS4412_SOC(socdev);
    MemoryRegion *sysmem = get_system_memory();
    SysBusDevice *busdev;
    DeviceState *dev, *uart[4], *pdma0, *pdma1;
    uint32_t ncpu = s->num_cpus;

    if (ncpu < 1 || ncpu > EXYNOS4412_NCPUS) {
        error_setg(errp, "exynos4412: num-cpus must be 1..4");
        return;
    }

    /*** CPUs: Cortex-A9 MPCore r3p0, cluster id 0xA, with EL3 so that the
     * TrustZone SMC calls of the stock kernel reach the iROM monitor. ***/
    for (int n = 0; n < ncpu; n++) {
        Object *cpuobj = object_new(ARM_CPU_TYPE_NAME("cortex-a9"));

        object_property_add_child(OBJECT(s), "cpu[*]", cpuobj);
        object_property_set_bool(cpuobj, "has_el3", true, &error_fatal);
        object_property_set_int(cpuobj, "mp-affinity", (0xa << 8) | n,
                                &error_abort);
        object_property_set_int(cpuobj, "reset-cbar", EXYNOS4412_SCU_BASE,
                                &error_abort);
        if (!qdev_realize(DEVICE(cpuobj), NULL, errp)) {
            return;
        }
        s->cpu[n] = ARM_CPU(cpuobj);
        object_unref(cpuobj);
    }

    /*** SCU + PL310 L2 cache controller ***/
    dev = qdev_new(TYPE_A9_SCU);
    qdev_prop_set_uint32(dev, "num-cpu", ncpu);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, EXYNOS4412_SCU_BASE);
    sysbus_create_simple("l2x0", EXYNOS4412_L2CC_BASE, NULL);

    /*** GIC with Exynos4412 per-CPU register banking ***/
    s->gic = qdev_new(TYPE_ARM_GIC);
    qdev_prop_set_uint32(s->gic, "num-cpu", ncpu);
    qdev_prop_set_uint32(s->gic, "num-irq", EXYNOS4412_GIC_NIRQ);
    busdev = SYS_BUS_DEVICE(s->gic);
    sysbus_realize_and_unref(busdev, &error_fatal);
    for (int n = 0; n < ncpu; n++) {
        sysbus_connect_irq(busdev, n,
                           qdev_get_gpio_in(DEVICE(s->cpu[n]), ARM_CPU_IRQ));
        sysbus_connect_irq(busdev, n + ncpu,
                           qdev_get_gpio_in(DEVICE(s->cpu[n]), ARM_CPU_FIQ));
    }
    memory_region_init(&s->gic_cpu_banks, OBJECT(s), "exynos4412.gicc",
                       0x10000);
    memory_region_init(&s->gic_dist_banks, OBJECT(s), "exynos4412.gicd",
                       0x10000);
    for (int n = 0; n < EXYNOS4412_NCPUS; n++) {
        /* Every bank shows the accessing CPU's own view */
        memory_region_init_alias(&s->gic_cpu_alias[n], OBJECT(s),
                                 "exynos4412.gicc-bank",
                                 sysbus_mmio_get_region(busdev, 1), 0, 0x100);
        memory_region_add_subregion(&s->gic_cpu_banks,
                                    n * EXYNOS4412_GIC_BANK_STRIDE,
                                    &s->gic_cpu_alias[n]);
        memory_region_init_alias(&s->gic_dist_alias[n], OBJECT(s),
                                 "exynos4412.gicd-bank",
                                 sysbus_mmio_get_region(busdev, 0), 0, 0x1000);
        memory_region_add_subregion(&s->gic_dist_banks,
                                    n * EXYNOS4412_GIC_BANK_STRIDE,
                                    &s->gic_dist_alias[n]);
    }
    memory_region_add_subregion(sysmem, EXYNOS4412_GIC_CPU_BASE,
                                &s->gic_cpu_banks);
    memory_region_add_subregion(sysmem, EXYNOS4412_GIC_DIST_BASE,
                                &s->gic_dist_banks);

    /*** Interrupt combiner ***/
    s->combiner = qdev_new(TYPE_EXYNOS4412_COMBINER);
    busdev = SYS_BUS_DEVICE(s->combiner);
    sysbus_realize_and_unref(busdev, &error_fatal);
    sysbus_mmio_map(busdev, 0, EXYNOS4412_COMBINER_BASE);
    for (int g = 0; g < EXYNOS4412_COMBINER_NGRP; g++) {
        sysbus_connect_irq(busdev, g,
                           exynos4412_spi(s, combiner_cascade_spi[g]));
    }

    /*** On-chip memories ***/
    memory_region_init_rom(&s->irom, OBJECT(s), "exynos4412.irom",
                           EXYNOS4412_IROM_SIZE, &error_fatal);
    memcpy(memory_region_get_ram_ptr(&s->irom), exynos4412_irom_code,
           sizeof(exynos4412_irom_code));
    memory_region_add_subregion(sysmem, EXYNOS4412_IROM_BASE, &s->irom);
    memory_region_init_alias(&s->irom_mirror, OBJECT(s),
                             "exynos4412.irom-mirror", &s->irom, 0,
                             EXYNOS4412_IROM_SIZE);
    memory_region_add_subregion(sysmem, EXYNOS4412_IROM_MIRROR,
                                &s->irom_mirror);
    memory_region_init_ram(&s->iram, OBJECT(s), "exynos4412.iram",
                           EXYNOS4412_IRAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, EXYNOS4412_IRAM_BASE, &s->iram);

    memory_region_init_io(&s->chipid, OBJECT(s), &chipid_ops, NULL,
                          "exynos4412.chipid", 0x1000);
    memory_region_add_subregion(sysmem, EXYNOS4412_CHIPID_BASE, &s->chipid);

    /*** Clocks, power, thermal ***/
    create_simple(TYPE_EXYNOS4412_CMU, EXYNOS4412_CMU_BASE);
    create_simple(TYPE_EXYNOS4412_PMU, EXYNOS4412_PMU_BASE);
    create_simple(TYPE_EXYNOS4412_TMU, EXYNOS4412_TMU_BASE);

    /*** Multi-core timer ***/
    dev = create_simple(TYPE_EXYNOS4412_MCT, EXYNOS4412_MCT_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       exynos4412_spi(s, E4412_SPI_MCT_G0));
    for (int n = 0; n < ncpu; n++) {
        /* PPIs follow the SPIs in the GIC's GPIO input space */
        int ppi = (EXYNOS4412_GIC_NIRQ - GIC_INTERNAL) + n * GIC_INTERNAL +
                  EXYNOS4412_PPI_MCT_L;
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1 + n,
                           qdev_get_gpio_in(s->gic, ppi));
    }

    /*** PWM timers and RTC ***/
    sysbus_create_varargs("exynos4210.pwm", EXYNOS4412_PWM_BASE,
                          exynos4412_spi(s, E4412_SPI_TIMER0),
                          exynos4412_spi(s, E4412_SPI_TIMER0 + 1),
                          exynos4412_spi(s, E4412_SPI_TIMER0 + 2),
                          exynos4412_spi(s, E4412_SPI_TIMER0 + 3),
                          exynos4412_spi(s, E4412_SPI_TIMER0 + 4),
                          NULL);
    sysbus_create_varargs("exynos4210.rtc", EXYNOS4412_RTC_BASE,
                          exynos4412_spi(s, E4412_SPI_RTC_ALARM),
                          exynos4412_spi(s, E4412_SPI_RTC_TIC),
                          NULL);

    /*** GPIO blocks.  The right block (0x11000000) owns GPX0..3 + EINT. ***/
    s->gpio_right = qdev_new(TYPE_EXYNOS4412_GPIO);
    qdev_prop_set_bit(s->gpio_right, "eint", true);
    /* GPM2(1)=SCL, GPM2(0)=SDA: MAX77693 interface PMIC (i2c-gpio bus 17,
     * GPIO_IF_PMIC_SCL/SDA in gpio-rev00-m0.h) */
    qdev_prop_set_uint32(s->gpio_right, "bitbang-bank", 0x2a0);
    qdev_prop_set_uint32(s->gpio_right, "bitbang-scl", 1);
    qdev_prop_set_uint32(s->gpio_right, "bitbang-sda", 0);
    /* GPL0(1)=SCL, GPL0(2)=SDA: Cypress touch keys (i2c-gpio bus 8) */
    qdev_prop_set_uint32(s->gpio_right, "bitbang2-bank", 0x0c0);
    qdev_prop_set_uint32(s->gpio_right, "bitbang2-scl", 1);
    qdev_prop_set_uint32(s->gpio_right, "bitbang2-sda", 2);
    busdev = SYS_BUS_DEVICE(s->gpio_right);
    sysbus_realize_and_unref(busdev, &error_fatal);
    s->i2c_if_pmic = (I2CBus *)qdev_get_child_bus(s->gpio_right, "i2c");
    s->i2c_touchkey = (I2CBus *)qdev_get_child_bus(s->gpio_right, "i2c.1");
    sysbus_mmio_map(busdev, 0, EXYNOS4412_GPIO_RIGHT_BASE);
    for (int i = 0; i < 16; i++) {
        sysbus_connect_irq(busdev, i, exynos4412_spi(s, E4412_SPI_EINT0 + i));
    }
    sysbus_connect_irq(busdev, 16, exynos4412_spi(s, E4412_SPI_EINT16_31));
    /* Left block: GPF1(4)=SCL, GPF1(5)=SDA carry the MAX17047 fuel gauge
     * (i2c-gpio bus 14, GPIO_FUEL_SCL/SDA in gpio-rev00-m0.h) */
    dev = qdev_new(TYPE_EXYNOS4412_GPIO);
    qdev_prop_set_uint32(dev, "bitbang-bank", 0x1a0);
    qdev_prop_set_uint32(dev, "bitbang-scl", 4);
    qdev_prop_set_uint32(dev, "bitbang-sda", 5);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, EXYNOS4412_GPIO_LEFT_BASE);
    s->i2c_fuel = (I2CBus *)qdev_get_child_bus(dev, "i2c");
    create_simple(TYPE_EXYNOS4412_GPIO, EXYNOS4412_GPIO_AUDIO_BASE);
    create_simple(TYPE_EXYNOS4412_GPIO, EXYNOS4412_GPIO_C2C_BASE);

    /*** I2C controllers 0..7 ***/
    for (int n = 0; n < EXYNOS4412_I2C_NUMBER; n++) {
        dev = qdev_new("exynos4210.i2c");
        busdev = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(busdev, &error_fatal);
        sysbus_mmio_map(busdev, 0, EXYNOS4412_I2C_BASE + 0x10000 * n);
        sysbus_connect_irq(busdev, 0, exynos4412_spi(s, E4412_SPI_I2C0 + n));
        s->i2c[n] = (I2CBus *)qdev_get_child_bus(dev, "i2c");
    }

    /*** UART0..3 (console on UART2 = ttySAC2) ***/
    static const int uart_fifo[4] = { 256, 64, 16, 16 };
    for (int n = 0; n < 4; n++) {
        uart[n] = exynos4210_uart_create(EXYNOS4412_UART_BASE + 0x10000 * n,
                                         uart_fifo[n], n, serial_hd(n),
                                         exynos4412_spi(s, E4412_SPI_UART0 + n));
    }

    /*** SDHCI 0..3 (no cards: the board attaches them) ***/
    for (int n = 0; n < EXYNOS4412_SDHCI_NUMBER; n++) {
        dev = qdev_new(TYPE_S3C_SDHCI);
        qdev_prop_set_uint64(dev, "capareg", 0x05E80080);
        busdev = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(busdev, &error_fatal);
        sysbus_mmio_map(busdev, 0, EXYNOS4412_SDHCI_BASE + 0x10000 * n);
        sysbus_connect_irq(busdev, 0, exynos4412_spi(s, E4412_SPI_HSMMC0 + n));
        s->sdhci[n] = dev;
    }

    /*** DesignWare MMC (eMMC host on real hardware, empty here) ***/
    dev = create_simple(TYPE_EXYNOS4412_DWMMC, EXYNOS4412_DWMMC_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       exynos4412_spi(s, E4412_SPI_DWMCI));

    /*** Display: FIMD0 + MIPI-DSI master + mDNIe ***/
    s->fimd = qdev_new("exynos4210.fimd");
    /*
     * Samsung's s3cfb programs the window as ARGB8888 (blue in the low
     * byte), which the stock Mali gralloc fills accordingly.  Mali is not
     * emulated, and the generic gralloc.default Android falls back to
     * always renders RGBX8888, so red and blue are exchanged on output.
     */
    qdev_prop_set_bit(s->fimd, "swap-red-blue", true);
    object_property_set_link(OBJECT(s->fimd), "framebuffer-memory",
                             OBJECT(sysmem), &error_fatal);
    busdev = SYS_BUS_DEVICE(s->fimd);
    sysbus_realize_and_unref(busdev, &error_fatal);
    sysbus_mmio_map(busdev, 0, EXYNOS4412_FIMD0_BASE);
    for (int n = 0; n < 3; n++) {
        sysbus_connect_irq(busdev, n, exynos4412_combiner_irq(s, 11, n));
    }
    dev = create_simple(TYPE_EXYNOS4412_DSIM, EXYNOS4412_DSIM0_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       exynos4412_spi(s, E4412_SPI_MIPIDSI0));

    /*** ADC (battery thermistor on channel 2) ***/
    dev = create_simple(TYPE_EXYNOS4412_ADC, EXYNOS4412_ADC_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       exynos4412_combiner_irq(s, 10, 3));

    /*** USB host: EHCI (high speed) + OHCI companion (full/low speed),
     * sharing IRQ_USB_HOST like the real s5p-ehci/s5p-ohci pair ***/
    {
        DeviceState *usb_or = qdev_new(TYPE_OR_IRQ);
        DeviceState *ehci, *ohci;
        BusState *ehci_bus;

        qdev_prop_set_uint16(usb_or, "num-lines", 2);
        qdev_realize_and_unref(usb_or, NULL, &error_fatal);
        qdev_connect_gpio_out(usb_or, 0, exynos4412_spi(s, E4412_SPI_USB_HOST));

        ehci = qdev_new(TYPE_EXYNOS4210_EHCI);
        qdev_prop_set_bit(ehci, "companion-enable", true);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(ehci), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(ehci), 0, EXYNOS4412_EHCI_BASE);
        sysbus_connect_irq(SYS_BUS_DEVICE(ehci), 0,
                           qdev_get_gpio_in(usb_or, 0));

        ehci_bus = QLIST_FIRST(&ehci->child_bus);
        ohci = qdev_new(TYPE_SYSBUS_OHCI);
        qdev_prop_set_string(ohci, "masterbus", ehci_bus->name);
        qdev_prop_set_uint32(ohci, "num-ports", EHCI_PORTS);
        qdev_prop_set_uint32(ohci, "firstport", 0);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(ohci), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(ohci), 0, EXYNOS4412_OHCI_BASE);
        sysbus_connect_irq(SYS_BUS_DEVICE(ohci), 0,
                           qdev_get_gpio_in(usb_or, 1));
    }

    /*** DMA ***/
    pdma0 = pl330_create(EXYNOS4412_PDMA0_BASE,
                         exynos4412_spi(s, E4412_SPI_PDMA0), 32, 32, 32);
    pdma1 = pl330_create(EXYNOS4412_PDMA1_BASE,
                         exynos4412_spi(s, E4412_SPI_PDMA1), 32, 32, 32);
    pl330_create(EXYNOS4412_MDMA1_BASE,
                 exynos4412_spi(s, E4412_SPI_MDMA0), 1, 31, 64);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart[0]), 1, qdev_get_gpio_in(pdma0, 15));
    sysbus_connect_irq(SYS_BUS_DEVICE(uart[1]), 1, qdev_get_gpio_in(pdma1, 15));
    sysbus_connect_irq(SYS_BUS_DEVICE(uart[2]), 1, qdev_get_gpio_in(pdma0, 17));
    sysbus_connect_irq(SYS_BUS_DEVICE(uart[3]), 1, qdev_get_gpio_in(pdma1, 17));

    /*** Read/write-back register files for blocks the kernel only
     * configures (sysreg, watchdog, mDNIe, power-domain-gated IPs).  Each
     * sits under the real devices with lower priority. ***/
    create_regfile("exynos4412.sysreg", EXYNOS4412_SYSREG_BASE, 0x10000);
    create_regfile("exynos4412.wdt", EXYNOS4412_WDT_BASE, 0x1000);
    create_regfile("exynos4412.mdnie", EXYNOS4412_MDNIE_BASE, 0x10000);
    /* DREX2 MEMCONTROL: mem_type[11:8] = 5 (LPDDR2), checked by busfreq */
    create_regfile_init("exynos4412.dmc0", 0x10600000, 0x10000, 0x04, 0x00312540);
    create_regfile_init("exynos4412.dmc1", 0x10610000, 0x10000, 0x04, 0x00312540);
    create_regfile("exynos4412.ppmu", 0x106A0000, 0x40000);
    create_regfile("exynos4412.sysmmu", 0x11A20000, 0x100000);
    create_regfile("exynos4412.fimc", 0x11800000, 0x40000);
    create_regfile("exynos4412.jpeg", 0x11840000, 0x10000);
    create_regfile("exynos4412.mfc", 0x13400000, 0x10000);
    create_regfile("exynos4412.g3d", 0x13000000, 0x10000);
    create_regfile("exynos4412.tv", 0x12C00000, 0x200000);
    create_regfile("exynos4412.usbotg", 0x12480000, 0x20000);
    create_regfile("exynos4412.usbphy", 0x125B0000, 0x10000);
    create_regfile("exynos4412.audss", 0x03810000, 0x10000);
    create_regfile("exynos4412.i2s0", 0x03830000, 0x10000);
    create_regfile("exynos4412.spi", 0x13920000, 0x30000);
    create_regfile("exynos4412.c2c", 0x10540000, 0x10000);
    create_simple(TYPE_EXYNOS4412_HDMIPHY_I2C, 0x138E0000);
    create_regfile("exynos4412.ace", 0x10830000, 0x10000);
    create_regfile("exynos4412.fimc-is", 0x12000000, 0x400000);
    create_regfile("exynos4412.coresight", 0x10880000, 0x80000);
}

static const Property exynos4412_props[] = {
    DEFINE_PROP_UINT32("num-cpus", Exynos4412State, num_cpus,
                       EXYNOS4412_NCPUS),
};

static void exynos4412_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = exynos4412_realize;
    device_class_set_props(dc, exynos4412_props);
    /* Uses serial_hd() and get_system_memory() */
    dc->user_creatable = false;
}

static const TypeInfo exynos4412_info = {
    .name = TYPE_EXYNOS4412_SOC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Exynos4412State),
    .class_init = exynos4412_class_init,
};

static void exynos4412_register_types(void)
{
    type_register_static(&exynos4412_info);
}

type_init(exynos4412_register_types)
