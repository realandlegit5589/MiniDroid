/*
 * Exynos4412 on-chip peripherals not covered by QEMU's Exynos4210 models:
 *
 *   exynos4412.combiner  20-group interrupt combiner (irq-combiner.c)
 *   exynos4412.mct       multi-core timer, 4 local timers on PPI 28
 *   exynos4412.cmu       clock controller (PLL lock / mux status emulation)
 *   exynos4412.pmu       power management unit (core power, reset, power off)
 *   exynos4412.gpio      GPIO block with readback + GPX EINT controller
 *   exynos4412.dsim      MIPI-DSI master (always "PLL stable / lanes stopped")
 *   exynos4412.dwmmc     Synopsys "mshci" host with no card attached
 *   exynos4412.tmu       thermal unit reporting a constant 45 C
 *   exynos4412.regfile   generic read/write-back register file
 *
 * Register semantics are taken from Samsung's GT-I9300 kernel sources.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "system/runstate.h"
#include "hw/i2c/bitbang_i2c.h"
#include "exynos4412.h"

/* ------------------------------------------------------------------------
 * Interrupt combiner
 *
 * Groups are packed four to a 16-byte block; group g owns byte (g % 4) of
 * ENABLE_SET (0x0), ENABLE_CLEAR (0x4) and INT_STATUS (0xC, masked).  Each
 * group has one output (cascaded into the GIC by the SoC).
 * ---------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(E4412CombinerState, EXYNOS4412_COMBINER)

struct E4412CombinerState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint8_t enable[EXYNOS4412_COMBINER_NGRP];
    uint8_t level[EXYNOS4412_COMBINER_NGRP];
    qemu_irq out[EXYNOS4412_COMBINER_NGRP];
};

static void combiner_update(E4412CombinerState *s, int grp)
{
    qemu_set_irq(s->out[grp], (s->level[grp] & s->enable[grp]) != 0);
}

static void combiner_set_irq(void *opaque, int n, int level)
{
    E4412CombinerState *s = opaque;
    int grp = n / 8, bit = n % 8;

    if (level) {
        s->level[grp] |= 1 << bit;
    } else {
        s->level[grp] &= ~(1 << bit);
    }
    combiner_update(s, grp);
}

static uint64_t combiner_read(void *opaque, hwaddr off, unsigned size)
{
    E4412CombinerState *s = opaque;
    int base_grp = (off >> 4) * 4;
    uint32_t val = 0;

    for (int i = 0; i < 4 && base_grp + i < EXYNOS4412_COMBINER_NGRP; i++) {
        int g = base_grp + i;
        switch (off & 0xf) {
        case 0x0:
        case 0x4:
            val |= (uint32_t)s->enable[g] << (8 * i);
            break;
        case 0x8:
            val |= (uint32_t)s->level[g] << (8 * i);
            break;
        case 0xc:
            val |= (uint32_t)(s->level[g] & s->enable[g]) << (8 * i);
            break;
        }
    }
    return val;
}

static void combiner_write(void *opaque, hwaddr off, uint64_t val,
                           unsigned size)
{
    E4412CombinerState *s = opaque;
    int base_grp = (off >> 4) * 4;

    for (int i = 0; i < 4 && base_grp + i < EXYNOS4412_COMBINER_NGRP; i++) {
        int g = base_grp + i;
        uint8_t m = (val >> (8 * i)) & 0xff;
        switch (off & 0xf) {
        case 0x0:
            s->enable[g] |= m;
            break;
        case 0x4:
            s->enable[g] &= ~m;
            break;
        default:
            continue;
        }
        combiner_update(s, g);
    }
}

static const MemoryRegionOps combiner_ops = {
    .read = combiner_read,
    .write = combiner_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void combiner_init(Object *obj)
{
    E4412CombinerState *s = EXYNOS4412_COMBINER(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &combiner_ops, s,
                          "exynos4412.combiner", 0x100);
    sysbus_init_mmio(sbd, &s->iomem);
    qdev_init_gpio_in(DEVICE(obj), combiner_set_irq,
                      EXYNOS4412_COMBINER_NGRP * 8);
    for (int i = 0; i < EXYNOS4412_COMBINER_NGRP; i++) {
        sysbus_init_irq(sbd, &s->out[i]);
    }
}

static void combiner_reset(DeviceState *dev)
{
    E4412CombinerState *s = EXYNOS4412_COMBINER(dev);
    memset(s->enable, 0, sizeof(s->enable));
}

static void combiner_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), combiner_reset);
}

/* ------------------------------------------------------------------------
 * Multi-core timer (MCT)
 *
 * Global 64-bit free-running counter at the 24 MHz crystal with comparator
 * 0 (auto-increment) on SPI 57, plus four per-CPU local timers that raise
 * PPI 28 on their own core (Exynos4412 uses MCT_INT_PPI).  A local timer
 * expires every (TCNTB + 1) * (ICNTB + 1) crystal ticks.
 * ---------------------------------------------------------------------- */

#define MCT_FREQ_HZ     24000000ULL

OBJECT_DECLARE_SIMPLE_TYPE(E4412MctState, EXYNOS4412_MCT)

typedef struct E4412MctLocal {
    struct E4412MctState *mct;
    int idx;
    QEMUTimer *timer;
    uint32_t tcntb, icntb, tcon, int_cstat, int_enb, wstat;
    int64_t period_ns;
    int64_t next_ns;
    qemu_irq irq;
} E4412MctLocal;

struct E4412MctState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;

    uint32_t cfg;
    uint64_t cnt_base;      /* counter value at cnt_base_ns */
    int64_t cnt_base_ns;
    bool running;
    uint32_t cnt_wstat;

    uint64_t comp0;
    uint32_t comp0_incr;
    uint32_t g_tcon, g_int_cstat, g_int_enb, g_wstat;
    QEMUTimer *g_timer;
    qemu_irq g_irq;

    E4412MctLocal lt[EXYNOS4412_NCPUS];
};

static int64_t mct_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static uint64_t mct_ticks_to_ns(uint64_t t)
{
    return muldiv64(t, NANOSECONDS_PER_SECOND, MCT_FREQ_HZ);
}

static uint64_t mct_counter(E4412MctState *s)
{
    if (!s->running) {
        return s->cnt_base;
    }
    return s->cnt_base + muldiv64(mct_ns() - s->cnt_base_ns, MCT_FREQ_HZ,
                                  NANOSECONDS_PER_SECOND);
}

static void mct_g_update(E4412MctState *s)
{
    qemu_set_irq(s->g_irq, (s->g_int_cstat & s->g_int_enb & 1) != 0);
}

static void mct_g_arm(E4412MctState *s)
{
    if (!s->running || !(s->g_tcon & 1)) {
        timer_del(s->g_timer);
        return;
    }
    uint64_t now = mct_counter(s);
    uint64_t delta = s->comp0 > now ? s->comp0 - now : 0;
    timer_mod_ns(s->g_timer, mct_ns() + mct_ticks_to_ns(delta));
}

static void mct_g_cb(void *opaque)
{
    E4412MctState *s = opaque;

    s->g_int_cstat |= 1;
    mct_g_update(s);
    if ((s->g_tcon & 2) && s->comp0_incr) {     /* COMP0_AUTO_INC */
        uint64_t now = mct_counter(s);
        s->comp0 += s->comp0_incr;
        if (s->comp0 <= now) {
            s->comp0 = now + s->comp0_incr;
        }
    } else {
        s->g_tcon &= ~1;
    }
    mct_g_arm(s);
}

static void mct_l_update(E4412MctLocal *lt)
{
    qemu_set_irq(lt->irq, (lt->int_cstat & lt->int_enb & 1) != 0);
}

static void mct_l_arm(E4412MctLocal *lt)
{
    /* Both TIMER_START (bit 0) and INT_START (bit 1) are required */
    if ((lt->tcon & 3) != 3) {
        timer_del(lt->timer);
        return;
    }
    uint64_t ticks = ((uint64_t)lt->tcntb + 1) *
                     ((uint64_t)(lt->icntb & 0x7fffffff) + 1);
    lt->period_ns = MAX(mct_ticks_to_ns(ticks), 10000);
    lt->next_ns = mct_ns() + lt->period_ns;
    timer_mod_ns(lt->timer, lt->next_ns);
}

static void mct_l_cb(void *opaque)
{
    E4412MctLocal *lt = opaque;

    lt->int_cstat |= 1;
    mct_l_update(lt);
    if (lt->tcon & 4) {      /* INTERVAL_MODE: auto reload */
        int64_t now = mct_ns();
        lt->next_ns += lt->period_ns;
        if (lt->next_ns <= now) {
            /* fell behind (host stall): resynchronise instead of bursting */
            lt->next_ns = now + lt->period_ns;
        }
        timer_mod_ns(lt->timer, lt->next_ns);
    } else {
        lt->tcon &= ~2;
    }
}

static uint64_t mct_read(void *opaque, hwaddr off, unsigned size)
{
    E4412MctState *s = opaque;

    if (off >= 0x300 && off < 0x300 + 0x100 * EXYNOS4412_NCPUS) {
        E4412MctLocal *lt = &s->lt[(off - 0x300) >> 8];
        switch (off & 0xff) {
        case 0x00: return lt->tcntb;
        case 0x04: return lt->tcntb;     /* TCNTO: not modelled */
        case 0x08: return lt->icntb;
        case 0x0c: return lt->icntb & 0x7fffffff;
        case 0x20: return lt->tcon;
        case 0x30: return lt->int_cstat;
        case 0x34: return lt->int_enb;
        case 0x40: return lt->wstat;
        default:   return 0;
        }
    }

    switch (off) {
    case 0x000: return s->cfg;
    case 0x100: return (uint32_t)mct_counter(s);
    case 0x104: return (uint32_t)(mct_counter(s) >> 32);
    case 0x110: return s->cnt_wstat;
    case 0x200: return (uint32_t)s->comp0;
    case 0x204: return (uint32_t)(s->comp0 >> 32);
    case 0x208: return s->comp0_incr;
    case 0x240: return s->g_tcon | (s->running ? 1 << 8 : 0);
    case 0x244: return s->g_int_cstat;
    case 0x248: return s->g_int_enb;
    case 0x24c: return s->g_wstat;
    default:
        return 0;
    }
}

static void mct_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    E4412MctState *s = opaque;

    if (off >= 0x300 && off < 0x300 + 0x100 * EXYNOS4412_NCPUS) {
        E4412MctLocal *lt = &s->lt[(off - 0x300) >> 8];
        switch (off & 0xff) {
        case 0x00:
            lt->tcntb = val;
            lt->wstat |= 1;
            break;
        case 0x08:
            lt->icntb = val;
            lt->wstat |= 2;
            break;
        case 0x20:
            lt->tcon = val & 7;
            lt->wstat |= 8;
            mct_l_arm(lt);
            return;
        case 0x30:
            lt->int_cstat &= ~val;
            mct_l_update(lt);
            return;
        case 0x34:
            lt->int_enb = val & 1;
            mct_l_update(lt);
            return;
        case 0x40:
            lt->wstat &= ~val;
            return;
        default:
            return;
        }
        if ((lt->tcon & 3) == 3 && (off & 0xff) == 0x08) {
            mct_l_arm(lt);
        }
        return;
    }

    switch (off) {
    case 0x000:
        s->cfg = val;
        break;
    case 0x100:
    case 0x104: {
        uint64_t c = mct_counter(s);
        if (off == 0x100) {
            c = (c & ~0xffffffffULL) | (uint32_t)val;
        } else {
            c = (c & 0xffffffffULL) | ((uint64_t)val << 32);
        }
        s->cnt_base = c;
        s->cnt_base_ns = mct_ns();
        s->cnt_wstat |= off == 0x100 ? 1 : 2;
        mct_g_arm(s);
        break;
    }
    case 0x110:
        s->cnt_wstat &= ~val;
        break;
    case 0x200:
        s->comp0 = (s->comp0 & ~0xffffffffULL) | (uint32_t)val;
        s->g_wstat |= 1;
        mct_g_arm(s);
        break;
    case 0x204:
        s->comp0 = (s->comp0 & 0xffffffffULL) | ((uint64_t)val << 32);
        s->g_wstat |= 2;
        mct_g_arm(s);
        break;
    case 0x208:
        s->comp0_incr = val;
        s->g_wstat |= 4;
        break;
    case 0x240: {
        bool run = val & (1 << 8);
        if (run != s->running) {
            s->cnt_base = mct_counter(s);
            s->cnt_base_ns = mct_ns();
            s->running = run;
        }
        s->g_tcon = val & 0xff;
        s->g_wstat |= 1 << 16;
        mct_g_arm(s);
        break;
    }
    case 0x244:
        s->g_int_cstat &= ~val;
        mct_g_update(s);
        break;
    case 0x248:
        s->g_int_enb = val & 0xf;
        mct_g_update(s);
        break;
    case 0x24c:
        s->g_wstat &= ~val;
        break;
    }
}

static const MemoryRegionOps mct_ops = {
    .read = mct_read,
    .write = mct_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void mct_init(Object *obj)
{
    E4412MctState *s = EXYNOS4412_MCT(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &mct_ops, s, "exynos4412.mct",
                          0x800);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->g_irq);
    s->g_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mct_g_cb, s);
    for (int i = 0; i < EXYNOS4412_NCPUS; i++) {
        s->lt[i].mct = s;
        s->lt[i].idx = i;
        s->lt[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mct_l_cb, &s->lt[i]);
        sysbus_init_irq(sbd, &s->lt[i].irq);
    }
}

static void mct_reset(DeviceState *dev)
{
    E4412MctState *s = EXYNOS4412_MCT(dev);

    timer_del(s->g_timer);
    s->cfg = 0;
    s->cnt_base = 0;
    s->cnt_base_ns = mct_ns();
    s->running = false;
    s->comp0 = 0;
    s->comp0_incr = 0;
    s->g_tcon = s->g_int_cstat = s->g_int_enb = s->g_wstat = 0;
    s->cnt_wstat = 0;
    for (int i = 0; i < EXYNOS4412_NCPUS; i++) {
        E4412MctLocal *lt = &s->lt[i];
        timer_del(lt->timer);
        lt->tcntb = lt->icntb = lt->tcon = 0;
        lt->int_cstat = lt->int_enb = lt->wstat = 0;
    }
}

static void mct_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), mct_reset);
}

/* ------------------------------------------------------------------------
 * Generic register file: every register reads back what was written.
 * Used for blocks whose only requirement is read-modify-write sanity
 * (sysreg, mDNIe, watchdog, audio subsystem, ...).
 * ---------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(E4412RegfileState, EXYNOS4412_REGFILE)

struct E4412RegfileState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t size;
    char *name;
    uint32_t *regs;
    uint32_t init_off;          /* optional single preset register */
    uint32_t init_val;
};

static uint64_t regfile_read(void *opaque, hwaddr off, unsigned size)
{
    E4412RegfileState *s = opaque;
    uint32_t v = s->regs[off >> 2];
    return extract32(v, (off & 3) * 8, size * 8);
}

static void regfile_write(void *opaque, hwaddr off, uint64_t val,
                          unsigned size)
{
    E4412RegfileState *s = opaque;
    s->regs[off >> 2] = deposit32(s->regs[off >> 2], (off & 3) * 8, size * 8,
                                  val);
}

static const MemoryRegionOps regfile_ops = {
    .read = regfile_read,
    .write = regfile_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void regfile_realize(DeviceState *dev, Error **errp)
{
    E4412RegfileState *s = EXYNOS4412_REGFILE(dev);

    if (!s->size) {
        error_setg(errp, "regfile: size must be set");
        return;
    }
    s->regs = g_new0(uint32_t, s->size / 4);
    if (s->init_off && s->init_off < s->size) {
        s->regs[s->init_off >> 2] = s->init_val;
    }
    memory_region_init_io(&s->iomem, OBJECT(dev), &regfile_ops, s,
                          s->name ? s->name : "exynos4412.regfile", s->size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static const Property regfile_props[] = {
    DEFINE_PROP_UINT32("size", E4412RegfileState, size, 0x1000),
    DEFINE_PROP_STRING("name", E4412RegfileState, name),
    DEFINE_PROP_UINT32("init-offset", E4412RegfileState, init_off, 0),
    DEFINE_PROP_UINT32("init-value", E4412RegfileState, init_val, 0),
};

static void regfile_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = regfile_realize;
    device_class_set_props(dc, regfile_props);
}

/* ------------------------------------------------------------------------
 * Clock management unit (0x10030000, 128 KiB)
 *
 * Register file pre-loaded with the values the S3 boot loader leaves
 * behind, plus the status registers the kernel polls:
 *   PLL CON0 bit 29 (LOCKED) follows bit 31 (ENABLE)
 *   CLK_MUX_STAT_x (SRC + 0x200) reports every 1-bit mux as settled
 *   CLK_DIV_STAT_x (0x6xx rows) always reads 0 (dividers stable)
 * ---------------------------------------------------------------------- */

#define CMU_SIZE    0x20000

OBJECT_DECLARE_SIMPLE_TYPE(E4412CmuState, EXYNOS4412_CMU)

struct E4412CmuState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[CMU_SIZE / 4];
};

/* PLL35xx: Fout = MDIV * Fin / (PDIV * 2^SDIV) */
#define PLL_CON0(m, p, s_) ((1u << 31) | ((m) << 16) | ((p) << 8) | (s_))

static const struct { uint32_t off, val; } cmu_reset_values[] = {
    { 0x14100, PLL_CON0(175, 3, 0) },   /* APLL 1400 MHz */
    { 0x14104, 0x00803800 },
    { 0x10108, PLL_CON0(100, 3, 0) },   /* MPLL  800 MHz */
    { 0x1010c, 0x00803800 },
    { 0x0c110, PLL_CON0(64, 2, 2) },    /* EPLL  192 MHz */
    { 0x0c114, 0x00000000 },
    { 0x0c120, PLL_CON0(175, 3, 2) },   /* VPLL  350 MHz */
    { 0x0c124, 0x00000000 },
    { 0x14200, 0x01000001 },            /* CLK_SRC_CPU: APLL, MPLL_USER */
    { 0x0c210, 0x00000000 },            /* CLK_SRC_TOP0 */
    { 0x0c214, 0x01111000 },            /* CLK_SRC_TOP1 */
    { 0x10200, 0x00011000 },            /* CLK_SRC_DMC */
    { 0x14500, 0x01100710 },            /* CLK_DIV_CPU0 */
    { 0x14504, 0x00000004 },            /* CLK_DIV_CPU1 */
    { 0x0c510, 0x00015473 },            /* CLK_DIV_TOP */
};

static bool cmu_is_pll_con0(hwaddr off)
{
    return off == 0x14100 || off == 0x10108 || off == 0x0c110 ||
           off == 0x0c120;
}

static uint64_t cmu_read(void *opaque, hwaddr off, unsigned size)
{
    E4412CmuState *s = opaque;
    uint32_t v = s->regs[off >> 2];

    off &= ~3;
    if (cmu_is_pll_con0(off)) {
        if (v & (1u << 31)) {
            v |= 1u << 29;
        }
        return v;
    }
    switch (off & 0xf00) {
    case 0x400: {               /* CLK_MUX_STAT_x */
        uint32_t src = s->regs[(off - 0x200) >> 2], st = 0;
        for (int i = 0; i < 8; i++) {
            st |= (((src >> (4 * i)) & 1) + 1) << (4 * i);
        }
        return st;
    }
    case 0x600:                 /* CLK_DIV_STAT_x */
        if ((off & 0xff) < 0x40) {
            return 0;
        }
        break;
    }
    return v;
}

static void cmu_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    E4412CmuState *s = opaque;
    s->regs[off >> 2] = val;
}

static const MemoryRegionOps cmu_ops = {
    .read = cmu_read,
    .write = cmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void cmu_init(Object *obj)
{
    E4412CmuState *s = EXYNOS4412_CMU(obj);
    memory_region_init_io(&s->iomem, obj, &cmu_ops, s, "exynos4412.cmu",
                          CMU_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static void cmu_reset(DeviceState *dev)
{
    E4412CmuState *s = EXYNOS4412_CMU(dev);

    memset(s->regs, 0, sizeof(s->regs));
    for (int i = 0; i < ARRAY_SIZE(cmu_reset_values); i++) {
        s->regs[cmu_reset_values[i].off >> 2] = cmu_reset_values[i].val;
    }
}

static void cmu_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), cmu_reset);
}

/* ------------------------------------------------------------------------
 * Power management unit (0x10020000, 64 KiB)
 *
 *   SWRESET            0x0400  bit 0 -> system reset
 *   PS_HOLD_CONTROL    0x330C  bit 8 cleared (with bit 9 set) -> power off
 *   ARM_COREn_CONFIG   0x2000 + 0x80n, STATUS (+4) mirrors LOCAL_PWR_EN
 *   x_CONFIGURATION/STATUS pairs for power domains (0x3xx0/0x3xx4) ditto
 * ---------------------------------------------------------------------- */

#define PMU_SIZE    0x10000

OBJECT_DECLARE_SIMPLE_TYPE(E4412PmuState, EXYNOS4412_PMU)

struct E4412PmuState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[PMU_SIZE / 4];
};

static uint64_t pmu_read(void *opaque, hwaddr off, unsigned size)
{
    E4412PmuState *s = opaque;

    off &= ~3;
    /* Core and power-domain STATUS registers track CONFIGURATION */
    if ((off >= 0x2000 && off < 0x2200 && (off & 0x7f) == 0x04) ||
        (off >= 0x3c00 && off < 0x4000 && (off & 0x1f) == 0x04)) {
        return s->regs[(off - 4) >> 2] & 0x3;
    }
    return s->regs[off >> 2];
}

static void pmu_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    E4412PmuState *s = opaque;

    off &= ~3;
    s->regs[off >> 2] = val;
    if (off == 0x0400 && (val & 1)) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    } else if (off == 0x330c && (val & (1 << 9)) && !(val & (1 << 8))) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
    }
}

static const MemoryRegionOps pmu_ops = {
    .read = pmu_read,
    .write = pmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void pmu_init(Object *obj)
{
    E4412PmuState *s = EXYNOS4412_PMU(obj);
    memory_region_init_io(&s->iomem, obj, &pmu_ops, s, "exynos4412.pmu",
                          PMU_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static void pmu_reset(DeviceState *dev)
{
    E4412PmuState *s = EXYNOS4412_PMU(dev);

    memset(s->regs, 0, sizeof(s->regs));
    /* CPU0 is powered; secondaries come up on demand */
    s->regs[0x2000 >> 2] = 0x3;
    for (int i = 1; i < EXYNOS4412_NCPUS; i++) {
        s->regs[(0x2000 + 0x80 * i) >> 2] = 0x3;
    }
    /* All power domains (CAM, TV, MFC, G3D, LCD0, ISP, MAUDIO, GPS) on */
    for (hwaddr o = 0x3c00; o < 0x4000; o += 0x20) {
        s->regs[o >> 2] = 0x7;
    }
    s->regs[0x330c >> 2] = 0x5300;   /* PS_HOLD: output high, enabled */
}

static void pmu_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), pmu_reset);
}

/* ------------------------------------------------------------------------
 * GPIO block
 *
 * Banks are 0x20 apart: CON (4 bits/pin), DAT, PUD, DRV, CONPDN, PUDPDN.
 * DAT returns the written value for output pins and the external level for
 * input / EINT pins (default: pulled high).  When "eint" is set the block
 * also models the GPX EINT controller (EXT_INT40..43 CON/FLTCON/MASK/PEND
 * at 0xE00/0xE80/0xF00/0xF40) for banks at 0xC00..0xC60:
 *   GPX0 pins -> outputs 0..7  (EINT0..7,  SPI 16..23)
 *   GPX1 pins -> outputs 8..15 (EINT8..15, SPI 24..31)
 *   GPX2/GPX3 -> output 16     (EINT16..31 shared, SPI 32)
 * External levels are driven through GPIO inputs 0..31 (GPX0.0..GPX3.7).
 * ---------------------------------------------------------------------- */

#define GPIO_SIZE   0x1000
#define GPX_BANK0   0xc00

OBJECT_DECLARE_SIMPLE_TYPE(E4412GpioState, EXYNOS4412_GPIO)

struct E4412GpioState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    bool eint;
    uint32_t regs[GPIO_SIZE / 4];
    uint8_t input[GPIO_SIZE / 0x20];    /* external level per bank */
    uint8_t driven[GPIO_SIZE / 0x20];   /* pins with an external driver */
    uint32_t eint_con[4], eint_flt[8], eint_mask[4], eint_pend[4];
    qemu_irq out[17];

    /* Optional open-drain bit-bang I2C (i2c-gpio) buses, each on one bank */
    struct {
        uint32_t bank;          /* bank offset, 0 = disabled */
        uint32_t scl, sda;      /* pin numbers within the bank */
        I2CBus *bus;
        bitbang_i2c_interface bb;
        int sda_in;             /* level driven back by the slaves */
    } bb[2];
};

static void gpio_eint_update(E4412GpioState *s)
{
    for (int i = 0; i < 16; i++) {
        int reg = i / 8, bit = i % 8;
        qemu_set_irq(s->out[i],
                     (s->eint_pend[reg] & ~s->eint_mask[reg] & (1 << bit)) != 0);
    }
    qemu_set_irq(s->out[16],
                 ((s->eint_pend[2] & ~s->eint_mask[2]) |
                  (s->eint_pend[3] & ~s->eint_mask[3])) != 0);
}

static int gpio_pin_mode(E4412GpioState *s, int bank, int pin)
{
    return (s->regs[(bank * 0x20) >> 2] >> (pin * 4)) & 0xf;
}

static void gpio_eint_check_level(E4412GpioState *s, int reg, int bit)
{
    int bank = (GPX_BANK0 >> 5) + reg;
    bool level = (s->input[bank] >> bit) & 1;
    int mode = (s->eint_con[reg] >> (bit * 4)) & 7;

    if (gpio_pin_mode(s, bank, bit) != 0xf) {
        return;
    }
    if ((mode == 0 && !level) || (mode == 1 && level)) {
        s->eint_pend[reg] |= 1 << bit;
    }
}

static void gpio_set_input(void *opaque, int n, int level)
{
    E4412GpioState *s = opaque;
    int reg = n / 8, bit = n % 8;
    int bank = (GPX_BANK0 >> 5) + reg;
    bool old = (s->input[bank] >> bit) & 1;

    s->driven[bank] |= 1 << bit;
    if (level) {
        s->input[bank] |= 1 << bit;
    } else {
        s->input[bank] &= ~(1 << bit);
    }
    if (!s->eint || old == !!level) {
        return;
    }
    if (gpio_pin_mode(s, bank, bit) == 0xf) {
        int mode = (s->eint_con[reg] >> (bit * 4)) & 7;
        bool fire = false;
        switch (mode) {
        case 0: fire = !level; break;        /* low level  */
        case 1: fire = level; break;         /* high level */
        case 2: fire = old && !level; break; /* falling    */
        case 3: fire = !old && level; break; /* rising     */
        default: fire = true; break;         /* both edges */
        }
        if (fire) {
            s->eint_pend[reg] |= 1 << bit;
        }
    }
    gpio_eint_update(s);
}

static int gpio_line_level(E4412GpioState *s, uint32_t bank, int pin);

static uint64_t gpio_read(void *opaque, hwaddr off, unsigned size)
{
    E4412GpioState *s = opaque;

    off &= ~3;
    if (s->eint && off >= 0xe00) {
        int i;
        if (off < 0xe10) {
            return s->eint_con[(off - 0xe00) >> 2];
        } else if (off >= 0xe80 && off < 0xea0) {
            return s->eint_flt[(off - 0xe80) >> 2];
        } else if (off >= 0xf00 && off < 0xf10) {
            return s->eint_mask[(off - 0xf00) >> 2];
        } else if (off >= 0xf40 && off < 0xf50) {
            i = (off - 0xf40) >> 2;
            return s->eint_pend[i];
        }
    }
    if ((off & 0x1f) == 0x04 && off < 0xe00) {   /* DAT */
        int bank = off >> 5;
        uint32_t con = s->regs[(off - 4) >> 2];
        uint32_t out_mask = 0;
        for (int pin = 0; pin < 8; pin++) {
            if (((con >> (pin * 4)) & 0xf) == 1) {
                out_mask |= 1 << pin;
            }
        }
        /* Undriven inputs follow the pull resistor: PUD 1 = pull-down */
        uint32_t pud = s->regs[(off + 4) >> 2];
        uint32_t in = 0;
        for (int pin = 0; pin < 8; pin++) {
            bool level;
            if (s->driven[bank] & (1 << pin)) {
                level = (s->input[bank] >> pin) & 1;
            } else {
                level = ((pud >> (pin * 2)) & 3) != 1;
            }
            in |= level << pin;
        }
        uint32_t v = (s->regs[off >> 2] & out_mask) | (in & ~out_mask);
        for (int i = 0; i < ARRAY_SIZE(s->bb); i++) {
            if (s->bb[i].bus && (off - 4) == s->bb[i].bank) {
                /* Open drain: the line is low if anyone pulls it low */
                int sda = s->bb[i].sda;
                v &= ~(1u << sda);
                if (s->bb[i].sda_in && gpio_line_level(s, off - 4, sda)) {
                    v |= 1u << sda;
                }
            }
        }
        return v;
    }
    return s->regs[off >> 2];
}

static int gpio_line_level(E4412GpioState *s, uint32_t bank, int pin)
{
    uint32_t con = s->regs[bank >> 2];
    uint32_t dat = s->regs[(bank + 4) >> 2];
    bool output = ((con >> (pin * 4)) & 0xf) == 1;

    /* i2c-gpio drives low as output-0 and releases the line as input */
    return (output && !((dat >> pin) & 1)) ? 0 : 1;
}

static void gpio_bitbang_update(E4412GpioState *s, int i)
{
    uint32_t bank = s->bb[i].bank;

    s->bb[i].sda_in = bitbang_i2c_set(&s->bb[i].bb, BITBANG_I2C_SDA,
                                      gpio_line_level(s, bank, s->bb[i].sda));
    s->bb[i].sda_in = bitbang_i2c_set(&s->bb[i].bb, BITBANG_I2C_SCL,
                                      gpio_line_level(s, bank, s->bb[i].scl));
}

static void gpio_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    E4412GpioState *s = opaque;

    off &= ~3;
    if (s->eint && off >= 0xe00) {
        if (off < 0xe10) {
            int reg = (off - 0xe00) >> 2;
            s->eint_con[reg] = val;
            for (int bit = 0; bit < 8; bit++) {
                gpio_eint_check_level(s, reg, bit);
            }
        } else if (off >= 0xe80 && off < 0xea0) {
            s->eint_flt[(off - 0xe80) >> 2] = val;
        } else if (off >= 0xf00 && off < 0xf10) {
            s->eint_mask[(off - 0xf00) >> 2] = val & 0xff;
        } else if (off >= 0xf40 && off < 0xf50) {
            int reg = (off - 0xf40) >> 2;
            s->eint_pend[reg] &= ~val;
            /* Level-triggered sources re-assert while still active */
            for (int bit = 0; bit < 8; bit++) {
                if (val & (1 << bit)) {
                    gpio_eint_check_level(s, reg, bit);
                }
            }
        }
        gpio_eint_update(s);
        return;
    }
    s->regs[off >> 2] = val;
    for (int i = 0; i < ARRAY_SIZE(s->bb); i++) {
        if (s->bb[i].bus && (off == s->bb[i].bank || off == s->bb[i].bank + 4)) {
            gpio_bitbang_update(s, i);
        }
    }
}

static const MemoryRegionOps gpio_ops = {
    .read = gpio_read,
    .write = gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void gpio_init(Object *obj)
{
    E4412GpioState *s = EXYNOS4412_GPIO(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &gpio_ops, s, "exynos4412.gpio",
                          GPIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    for (int i = 0; i < ARRAY_SIZE(s->out); i++) {
        sysbus_init_irq(sbd, &s->out[i]);
    }
    qdev_init_gpio_in(DEVICE(obj), gpio_set_input, 32);
    memset(s->input, 0xff, sizeof(s->input));
}

static void gpio_realize(DeviceState *dev, Error **errp)
{
    E4412GpioState *s = EXYNOS4412_GPIO(dev);

    static const char *const names[] = { "i2c", "i2c.1" };

    for (int i = 0; i < ARRAY_SIZE(s->bb); i++) {
        if (s->bb[i].bank) {
            s->bb[i].bus = i2c_init_bus(dev, names[i]);
            bitbang_i2c_init(&s->bb[i].bb, s->bb[i].bus);
            s->bb[i].sda_in = 1;
        }
    }
}

static void gpio_reset(DeviceState *dev)
{
    E4412GpioState *s = EXYNOS4412_GPIO(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->eint_con, 0, sizeof(s->eint_con));
    memset(s->eint_flt, 0, sizeof(s->eint_flt));
    memset(s->eint_pend, 0, sizeof(s->eint_pend));
    for (int i = 0; i < 4; i++) {
        s->eint_mask[i] = 0xff;
    }
}

static const Property gpio_props[] = {
    DEFINE_PROP_BOOL("eint", E4412GpioState, eint, false),
    DEFINE_PROP_UINT32("bitbang-bank", E4412GpioState, bb[0].bank, 0),
    DEFINE_PROP_UINT32("bitbang-scl", E4412GpioState, bb[0].scl, 0),
    DEFINE_PROP_UINT32("bitbang-sda", E4412GpioState, bb[0].sda, 1),
    DEFINE_PROP_UINT32("bitbang2-bank", E4412GpioState, bb[1].bank, 0),
    DEFINE_PROP_UINT32("bitbang2-scl", E4412GpioState, bb[1].scl, 0),
    DEFINE_PROP_UINT32("bitbang2-sda", E4412GpioState, bb[1].sda, 1),
};

static void gpio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = gpio_realize;
    device_class_set_legacy_reset(dc, gpio_reset);
    device_class_set_props(dc, gpio_props);
}

/* ------------------------------------------------------------------------
 * MIPI-DSI master (s5p_mipi_dsi / setup-dsim.c)
 *
 * The panel itself (S6E8AA0) is not emulated; the controller reports a
 * stable PLL, all lanes in stop state and empty FIFOs so that s3cfb can
 * bring up FIMD.  Panel reads return zeroes.
 * ---------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(E4412DsimState, EXYNOS4412_DSIM)

struct E4412DsimState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[0x100 / 4];
    uint32_t intsrc;
    qemu_irq irq;
};

#define DSIM_STATUS     0x00
#define DSIM_SWRST      0x04
#define DSIM_INTSRC     0x2c
#define DSIM_INTMSK     0x30
#define DSIM_PKTHDR     0x34
#define DSIM_RXFIFO     0x3c
#define DSIM_FIFOCTRL   0x44

static void dsim_update(E4412DsimState *s)
{
    qemu_set_irq(s->irq, (s->intsrc & ~s->regs[DSIM_INTMSK >> 2]) != 0);
}

static uint64_t dsim_read(void *opaque, hwaddr off, unsigned size)
{
    E4412DsimState *s = opaque;

    switch (off) {
    case DSIM_STATUS:
        /* PLL stable, TX ready HS clk, stop state clock + 4 data lanes */
        return (1u << 31) | (1 << 20) | (1 << 10) | (1 << 8) | 0xf;
    case DSIM_SWRST:
        return 0;
    case DSIM_INTSRC:
        return s->intsrc;
    case DSIM_RXFIFO:
        return 0;
    case DSIM_FIFOCTRL:
        /* all FIFOs empty */
        return 0x01555555 | (1 << 22);
    default:
        return s->regs[(off & 0xff) >> 2];
    }
}

static void dsim_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    E4412DsimState *s = opaque;

    switch (off) {
    case DSIM_INTSRC:
        s->intsrc &= ~val;
        break;
    case DSIM_PKTHDR:
        /* Packet sent: SFR FIFO empty + (for reads) RX data done */
        s->intsrc |= (1u << 29) | (1 << 18);
        break;
    default:
        s->regs[(off & 0xff) >> 2] = val;
        break;
    }
    dsim_update(s);
}

static const MemoryRegionOps dsim_ops = {
    .read = dsim_read,
    .write = dsim_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void dsim_init(Object *obj)
{
    E4412DsimState *s = EXYNOS4412_DSIM(obj);
    memory_region_init_io(&s->iomem, obj, &dsim_ops, s, "exynos4412.dsim",
                          0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

/* ------------------------------------------------------------------------
 * Synopsys DesignWare MMC ("mshci", 0x12550000) with an empty slot.
 *
 * Every command completes immediately with a response timeout so the MMC
 * core gives up on this host quickly instead of blocking kmmcd.  Reset
 * bits self-clear and clock-update commands complete synchronously.
 * ---------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(E4412DwmmcState, EXYNOS4412_DWMMC)

struct E4412DwmmcState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[0x200 / 4];
    qemu_irq irq;
};

#define DW_CTRL     0x00
#define DW_INTMASK  0x24
#define DW_CMD      0x2c
#define DW_MINTSTS  0x40
#define DW_RINTSTS  0x44
#define DW_STATUS   0x48
#define DW_CDETECT  0x50
#define DW_VERID    0x6c
#define DW_HCON     0x70

static void dwmmc_update(E4412DwmmcState *s)
{
    bool en = s->regs[DW_CTRL >> 2] & (1 << 4);
    qemu_set_irq(s->irq, en && (s->regs[DW_RINTSTS >> 2] &
                                s->regs[DW_INTMASK >> 2]));
}

static uint64_t dwmmc_read(void *opaque, hwaddr off, unsigned size)
{
    E4412DwmmcState *s = opaque;

    switch (off) {
    case DW_MINTSTS:
        return s->regs[DW_RINTSTS >> 2] & s->regs[DW_INTMASK >> 2];
    case DW_STATUS:
        return (1 << 2);            /* FIFO empty, data idle */
    case DW_CDETECT:
        return 1;                   /* card absent (active low) */
    case DW_VERID:
        return 0x5342240a;          /* 2.40a */
    case DW_HCON:
        return (1 << 7) | (1 << 1); /* 32-bit data, 1 slot */
    default:
        return s->regs[(off & 0x1ff) >> 2];
    }
}

static void dwmmc_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    E4412DwmmcState *s = opaque;

    switch (off) {
    case DW_CTRL:
        s->regs[DW_CTRL >> 2] = val & ~0x7;    /* resets self-clear */
        break;
    case DW_RINTSTS:
        s->regs[DW_RINTSTS >> 2] &= ~val;
        break;
    case DW_CMD:
        if (val & (1u << 31)) {
            val &= ~(1u << 31);
            if (!(val & (1 << 21))) {          /* not update-clock-only */
                /* CMD_DONE | RESP_TIMEOUT */
                s->regs[DW_RINTSTS >> 2] |= (1 << 2) | (1 << 8);
            }
        }
        s->regs[DW_CMD >> 2] = val;
        break;
    default:
        s->regs[(off & 0x1ff) >> 2] = val;
        break;
    }
    dwmmc_update(s);
}

static const MemoryRegionOps dwmmc_ops = {
    .read = dwmmc_read,
    .write = dwmmc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void dwmmc_init(Object *obj)
{
    E4412DwmmcState *s = EXYNOS4412_DWMMC(obj);
    memory_region_init_io(&s->iomem, obj, &dwmmc_ops, s, "exynos4412.dwmmc",
                          0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

/* ------------------------------------------------------------------------
 * Thermal management unit (tmu_exynos.c): TRIMINFO te1 = 55, CURRENT_TEMP
 * = 75 -> 45 C after calibration.  Other registers read back.
 * ---------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(E4412TmuState, EXYNOS4412_TMU)

struct E4412TmuState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[0x100 / 4];
};

static uint64_t tmu_read(void *opaque, hwaddr off, unsigned size)
{
    E4412TmuState *s = opaque;

    switch (off) {
    case 0x00: return 55;           /* TRIMINFO */
    case 0x28: return 1;            /* TMU_STATUS: idle/sense done */
    case 0x40: return 75;           /* CURRENT_TEMP */
    case 0x44: return 0;            /* INTSTAT */
    default:   return s->regs[(off & 0xff) >> 2];
    }
}

static void tmu_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    E4412TmuState *s = opaque;
    s->regs[(off & 0xff) >> 2] = val;
}

static const MemoryRegionOps tmu_ops = {
    .read = tmu_read,
    .write = tmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void tmu_init(Object *obj)
{
    E4412TmuState *s = EXYNOS4412_TMU(obj);
    memory_region_init_io(&s->iomem, obj, &tmu_ops, s, "exynos4412.tmu",
                          0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

/* ------------------------------------------------------------------------
 * 12-bit ADC (0x13910000, plat-samsung/adc.c TYPE_ADCV4)
 *
 *   ADCCON  0x00  bit 0 ENABLE_START -> conversion completes at once,
 *                 bit 15 ECFLG set, interrupt raised
 *   ADCDAT0 0x0C  sample of the channel selected in ADCMUX (0x1C)
 *   ADCCLRINT 0x18 write clears the interrupt
 *
 * Channel values (12-bit): ch2 = battery thermistor, 992 = 25.0 C in the
 * M0 table (midas-thermistor.c); other channels read mid-scale.
 * ---------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(E4412AdcState, EXYNOS4412_ADC)

struct E4412AdcState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t con, tsc, dly, mux;
    uint16_t value[16];
    qemu_irq irq;
};

static uint64_t adc_read(void *opaque, hwaddr off, unsigned size)
{
    E4412AdcState *s = opaque;

    switch (off) {
    case 0x00: return s->con;
    case 0x04: return s->tsc;
    case 0x08: return s->dly;
    case 0x0c: return s->value[s->mux & 0xf];
    case 0x10: return 0;
    case 0x1c: return s->mux;
    default:   return 0;
    }
}

static void adc_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    E4412AdcState *s = opaque;

    switch (off) {
    case 0x00:
        s->con = val & ~1u;             /* ENABLE_START self-clears */
        if (val & 1) {
            s->con |= 1u << 15;         /* ECFLG: conversion done */
            qemu_irq_raise(s->irq);
        }
        break;
    case 0x04: s->tsc = val; break;
    case 0x08: s->dly = val; break;
    case 0x18:                          /* ADCCLRINT */
    case 0x20:                          /* ADCCLRINTPNDNUP */
        s->con &= ~(1u << 15);
        qemu_irq_lower(s->irq);
        break;
    case 0x1c: s->mux = val; break;
    }
}

static const MemoryRegionOps adc_ops = {
    .read = adc_read,
    .write = adc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void adc_init(Object *obj)
{
    E4412AdcState *s = EXYNOS4412_ADC(obj);

    memory_region_init_io(&s->iomem, obj, &adc_ops, s, "exynos4412.adc",
                          0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static void adc_reset(DeviceState *dev)
{
    E4412AdcState *s = EXYNOS4412_ADC(dev);

    s->con = 0x3fc4;
    s->tsc = s->dly = s->mux = 0;
    for (int i = 0; i < 16; i++) {
        s->value[i] = 2048;
    }
    s->value[2] = 992;      /* battery thermistor: 25.0 C */
}

static void adc_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), adc_reset);
}

/* ------------------------------------------------------------------------
 * HDMI PHY private I2C controller (0x138E0000)
 *
 * The tvout driver (hw_if/hdmi.c) busy-waits on I2CCON.PEND and
 * I2CSTAT.START with no timeout.  No HDMI PHY is emulated: every transfer
 * step completes immediately (PEND set, bus never busy).
 * ---------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(E4412HdmiPhyI2cState, EXYNOS4412_HDMIPHY_I2C)

struct E4412HdmiPhyI2cState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint8_t regs[0x20];
};

static uint64_t hdmiphy_i2c_read(void *opaque, hwaddr off, unsigned size)
{
    E4412HdmiPhyI2cState *s = opaque;

    switch (off) {
    case 0x00: return s->regs[0] | 0x10;        /* I2CCON: PEND */
    case 0x04: return s->regs[4] & ~0x20;       /* I2CSTAT: not busy */
    default:   return off < sizeof(s->regs) ? s->regs[off] : 0;
    }
}

static void hdmiphy_i2c_write(void *opaque, hwaddr off, uint64_t val,
                              unsigned size)
{
    E4412HdmiPhyI2cState *s = opaque;
    if (off < sizeof(s->regs)) {
        s->regs[off] = val;
    }
}

static const MemoryRegionOps hdmiphy_i2c_ops = {
    .read = hdmiphy_i2c_read,
    .write = hdmiphy_i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void hdmiphy_i2c_init(Object *obj)
{
    E4412HdmiPhyI2cState *s = EXYNOS4412_HDMIPHY_I2C(obj);
    memory_region_init_io(&s->iomem, obj, &hdmiphy_i2c_ops, s,
                          "exynos4412.hdmiphy-i2c", 0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

/* ---------------------------------------------------------------------- */

static const TypeInfo exynos4412_device_types[] = {
    {
        .name = TYPE_EXYNOS4412_HDMIPHY_I2C,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(E4412HdmiPhyI2cState),
        .instance_init = hdmiphy_i2c_init,
    },
    {
        .name = TYPE_EXYNOS4412_ADC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(E4412AdcState),
        .instance_init = adc_init,
        .class_init = adc_class_init,
    },
    {
        .name = TYPE_EXYNOS4412_COMBINER,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(E4412CombinerState),
        .instance_init = combiner_init,
        .class_init = combiner_class_init,
    }, {
        .name = TYPE_EXYNOS4412_MCT,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(E4412MctState),
        .instance_init = mct_init,
        .class_init = mct_class_init,
    }, {
        .name = TYPE_EXYNOS4412_REGFILE,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(E4412RegfileState),
        .class_init = regfile_class_init,
    }, {
        .name = TYPE_EXYNOS4412_CMU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(E4412CmuState),
        .instance_init = cmu_init,
        .class_init = cmu_class_init,
    }, {
        .name = TYPE_EXYNOS4412_PMU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(E4412PmuState),
        .instance_init = pmu_init,
        .class_init = pmu_class_init,
    }, {
        .name = TYPE_EXYNOS4412_GPIO,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(E4412GpioState),
        .instance_init = gpio_init,
        .class_init = gpio_class_init,
    }, {
        .name = TYPE_EXYNOS4412_DSIM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(E4412DsimState),
        .instance_init = dsim_init,
    }, {
        .name = TYPE_EXYNOS4412_DWMMC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(E4412DwmmcState),
        .instance_init = dwmmc_init,
    }, {
        .name = TYPE_EXYNOS4412_TMU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(E4412TmuState),
        .instance_init = tmu_init,
    },
};

DEFINE_TYPES(exynos4412_device_types)
