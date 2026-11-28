/*
 * Galaxy S3 (GT-I9300) power-management chips on I2C:
 *
 *   max77686      PMIC (I2C7 @0x09) - regulators read back as written
 *   max77686-rtc  PMIC RTC (I2C7 @0x06) - reports host time
 *   max77693      charger/MUIC MFD (GPIO I2C 17 @0x66), with its MUIC (@0x25) and
 *                 haptic (@0x48) companions: battery present, no cable
 *   max17047      fuel gauge (GPIO bit-bang I2C 14 @0x36): 16-bit registers,
 *                 VCELL 4.1 V, SOC 100 %
 *
 * Values are what Samsung's drivers need to report a healthy, present
 * battery to Android (otherwise BatteryService shuts the system down at
 * "0 %").  Register maps: include/linux/mfd/max77693-private.h,
 * drivers/battery/max17047_fuelgauge.c, drivers/mfd/max77686.c.
 *
 * The battery level can be changed at run time with
 *   qom-set /machine/s3-fuelgauge soc <0..100>
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/i2c/i2c.h"
#include "hw/core/qdev-properties.h"
#include "system/rtc.h"
#include "qom/object.h"
#include "s3_power.h"

/* ---------------------------------------------------------------------- */
/* 8-bit register chips                                                    */

OBJECT_DECLARE_SIMPLE_TYPE(S3RegChip, S3_REGCHIP)

struct S3RegChip {
    I2CSlave parent_obj;
    char *chip;
    uint8_t regs[256];
    uint8_t ptr;
    bool have_ptr;
    bool rtc;
};

static void regchip_load_defaults(S3RegChip *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    s->rtc = false;
    if (!s->chip) {
        return;
    }
    if (!strcmp(s->chip, "max77686")) {
        s->regs[0x00] = 0x91;           /* DEVICE_ID */
    } else if (!strcmp(s->chip, "max77686-rtc")) {
        s->rtc = true;
        s->regs[0x03] = 0x02;           /* RTC_CONTROL: 24h, binary */
    } else if (!strcmp(s->chip, "max77693")) {
        s->regs[0x20] = 0x93;           /* PMIC_ID1 */
        s->regs[0x21] = 0x1a;           /* PMIC_ID2: ver 3, rev 2 */
        s->regs[0xb2] = 0x0d;           /* CHG_INT_OK: BYP_OK, THM_OK,
                                           BAT_OK; CHGIN_OK=0 (no cable),
                                           DETBAT=0 (battery present) */
        s->regs[0xb3] = 0x00;           /* CHG_DTLS_00: CHGIN invalid */
        s->regs[0xb4] = 0x38;           /* CHG_DTLS_01: BAT okay,
                                           CHG_DTLS = 0x8 (off) */
        s->regs[0xb5] = 0x00;
    } else if (!strcmp(s->chip, "max77693-muic")) {
        s->regs[0x00] = 0x1a;           /* ID */
        s->regs[0x04] = 0x1f;           /* STATUS1: ADC open (no cable) */
        s->regs[0x05] = 0x00;           /* STATUS2: no charger type */
    }
}

static uint8_t bcd_or_bin(int v)
{
    return v;   /* RTC_CONTROL BCD bit is clear: binary format */
}

static void regchip_rtc_refresh(S3RegChip *s)
{
    struct tm tm;

    qemu_get_timedate(&tm, 0);
    s->regs[0x07] = bcd_or_bin(tm.tm_sec);
    s->regs[0x08] = bcd_or_bin(tm.tm_min);
    s->regs[0x09] = bcd_or_bin(tm.tm_hour);
    s->regs[0x0a] = 1 << tm.tm_wday;
    s->regs[0x0b] = bcd_or_bin(tm.tm_mon + 1);
    s->regs[0x0c] = bcd_or_bin(tm.tm_year - 100);
    s->regs[0x0d] = bcd_or_bin(tm.tm_mday);
}

static int regchip_event(I2CSlave *i2c, enum i2c_event ev)
{
    S3RegChip *s = S3_REGCHIP(i2c);

    if (ev == I2C_START_SEND) {
        s->have_ptr = false;
    } else if (ev == I2C_START_RECV && s->rtc) {
        regchip_rtc_refresh(s);
    }
    return 0;
}

static int regchip_send(I2CSlave *i2c, uint8_t data)
{
    S3RegChip *s = S3_REGCHIP(i2c);

    if (!s->have_ptr) {
        s->ptr = data;
        s->have_ptr = true;
        return 0;
    }
    s->regs[s->ptr] = data;
    if (s->rtc && s->ptr == 0x04) {
        s->regs[0x04] = 0;              /* RTC_UPDATE0: UDR self-clears */
        s->regs[0x05] |= 0x01;          /* RTC_UPDATE1: done */
    }
    s->ptr++;
    return 0;
}

static uint8_t regchip_recv(I2CSlave *i2c)
{
    S3RegChip *s = S3_REGCHIP(i2c);
    return s->regs[s->ptr++];
}

static void regchip_reset(DeviceState *dev)
{
    regchip_load_defaults(S3_REGCHIP(dev));
}

static const Property regchip_props[] = {
    DEFINE_PROP_STRING("chip", S3RegChip, chip),
};

static void regchip_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = regchip_event;
    k->send = regchip_send;
    k->recv = regchip_recv;
    device_class_set_legacy_reset(dc, regchip_reset);
    device_class_set_props(dc, regchip_props);
}

/* ---------------------------------------------------------------------- */
/* MAX17047 fuel gauge: 16-bit little-endian registers                     */

OBJECT_DECLARE_SIMPLE_TYPE(S3FuelGauge, S3_FUELGAUGE)

struct S3FuelGauge {
    I2CSlave parent_obj;
    uint16_t regs[256];
    uint8_t ptr;
    bool have_ptr;
    bool low_byte_done;
    uint8_t pending_lo;
    uint32_t soc;           /* percent */
};

/* Voltage registers: uV = (raw >> 3) * 625 */
static uint16_t fg_volt(uint32_t uv)
{
    return (uv / 625) << 3;
}

static void fg_update(S3FuelGauge *s)
{
    uint32_t uv = 3500000 + (700000 * s->soc) / 100;   /* 3.5 .. 4.2 V */

    s->regs[0x09] = fg_volt(uv);    /* VCELL */
    s->regs[0x19] = fg_volt(uv);    /* AVGVCELL */
    s->regs[0xfb] = fg_volt(uv);    /* VFOCV */
    s->regs[0xff] = s->soc << 8;    /* SOC_VF: percent in high byte */
    s->regs[0x06] = s->soc << 8;    /* RepSOC */
    s->regs[0x0d] = s->soc << 8;    /* AvSOC */
}

static void fg_reset(DeviceState *dev)
{
    S3FuelGauge *s = S3_FUELGAUGE(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[0x00] = 0x0000;         /* STATUS */
    s->regs[0x08] = 25 << 8;        /* TEMP: 25 C */
    s->regs[0x10] = 0x2100;         /* FullCAP */
    s->regs[0x1d] = 0x2210;         /* CONFIG */
    s->regs[0x21] = 0x00ac;         /* VERSION */
    s->regs[0x2b] = 0x0810;         /* MISCCFG */
    fg_update(s);
}

static int fg_event(I2CSlave *i2c, enum i2c_event ev)
{
    S3FuelGauge *s = S3_FUELGAUGE(i2c);

    if (ev == I2C_START_SEND) {
        s->have_ptr = false;
    }
    s->low_byte_done = false;
    return 0;
}

static int fg_send(I2CSlave *i2c, uint8_t data)
{
    S3FuelGauge *s = S3_FUELGAUGE(i2c);

    if (!s->have_ptr) {
        s->ptr = data;
        s->have_ptr = true;
        s->low_byte_done = false;
        return 0;
    }
    if (!s->low_byte_done) {
        s->pending_lo = data;
        s->low_byte_done = true;
    } else {
        /* Measurement registers stay driven by the model */
        if (s->ptr != 0x09 && s->ptr != 0x19 && s->ptr != 0xfb &&
            s->ptr != 0xff && s->ptr != 0x06 && s->ptr != 0x0d) {
            s->regs[s->ptr] = s->pending_lo | (data << 8);
        }
        s->ptr++;
        s->low_byte_done = false;
    }
    return 0;
}

static uint8_t fg_recv(I2CSlave *i2c)
{
    S3FuelGauge *s = S3_FUELGAUGE(i2c);
    uint8_t v;

    if (!s->low_byte_done) {
        v = s->regs[s->ptr] & 0xff;
        s->low_byte_done = true;
    } else {
        v = s->regs[s->ptr] >> 8;
        s->ptr++;
        s->low_byte_done = false;
    }
    return v;
}

static void fg_get_soc(Object *obj, Visitor *v, const char *name,
                       void *opaque, Error **errp)
{
    uint32_t soc = S3_FUELGAUGE(obj)->soc;
    visit_type_uint32(v, name, &soc, errp);
}

static void fg_set_soc(Object *obj, Visitor *v, const char *name,
                       void *opaque, Error **errp)
{
    S3FuelGauge *s = S3_FUELGAUGE(obj);
    uint32_t soc;

    if (!visit_type_uint32(v, name, &soc, errp)) {
        return;
    }
    s->soc = MIN(soc, 100);
    fg_update(s);
}

static void fg_init(Object *obj)
{
    S3_FUELGAUGE(obj)->soc = 100;
    object_property_add(obj, "soc", "uint32", fg_get_soc, fg_set_soc,
                        NULL, NULL);
}

static void fg_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = fg_event;
    k->send = fg_send;
    k->recv = fg_recv;
    device_class_set_legacy_reset(dc, fg_reset);
}

/* ----------------------------------------------------------------------
 * Cypress touch-key controller (cypress-touchkey, i2c-gpio bus 8 at 0x20).
 *
 * The driver reads raw bytes with no register pointer: [0] key code,
 * [1] firmware version, [2] module version, ... [5] bit 7 = calibration
 * done.  If the firmware version reads as 5 or older (or the bus NAKs)
 * the probe re-flashes the chip over ISSP by bit-banging the same pins,
 * which stalls boot for about ten minutes before giving up.  Report an
 * up-to-date, calibrated chip with no keys pressed.
 * ---------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(S3TouchKey, S3_TOUCHKEY)

struct S3TouchKey {
    I2CSlave parent_obj;
    uint8_t idx;
};

static const uint8_t touchkey_data[8] = {
    0x00,       /* key code: none */
    0x06,       /* firmware version (newer than the driver's 0x05) */
    0x05,       /* module version */
    0x00, 0x00,
    0x80,       /* auto-calibration complete */
    0x00, 0x00,
};

static int touchkey_event(I2CSlave *i2c, enum i2c_event ev)
{
    if (ev == I2C_START_RECV) {
        S3_TOUCHKEY(i2c)->idx = 0;
    }
    return 0;
}

static int touchkey_send(I2CSlave *i2c, uint8_t data)
{
    return 0;   /* LED, sensitivity and calibration commands: accepted */
}

static uint8_t touchkey_recv(I2CSlave *i2c)
{
    S3TouchKey *s = S3_TOUCHKEY(i2c);
    uint8_t v = s->idx < sizeof(touchkey_data) ? touchkey_data[s->idx] : 0;

    s->idx++;
    return v;
}

static void touchkey_class_init(ObjectClass *klass, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = touchkey_event;
    k->send = touchkey_send;
    k->recv = touchkey_recv;
}

/* ---------------------------------------------------------------------- */

void s3_power_attach(I2CBus *pmic_bus, I2CBus *mfd_bus, I2CBus *fg_bus,
                     I2CBus *touchkey_bus, Object *machine)
{
    static const struct { int bus; uint8_t addr; const char *chip; } chips[] = {
        { 0, 0x09, "max77686" },
        { 0, 0x06, "max77686-rtc" },
        { 1, 0x66, "max77693" },
        { 1, 0x25, "max77693-muic" },
        { 1, 0x48, "max77693-haptic" },
    };
    I2CBus *buses[2] = { pmic_bus, mfd_bus };
    DeviceState *dev;

    for (int i = 0; i < ARRAY_SIZE(chips); i++) {
        dev = qdev_new(TYPE_S3_REGCHIP);
        qdev_prop_set_uint8(dev, "address", chips[i].addr);
        qdev_prop_set_string(dev, "chip", chips[i].chip);
        qdev_realize_and_unref(dev, BUS(buses[chips[i].bus]), &error_fatal);
    }

    dev = qdev_new(TYPE_S3_FUELGAUGE);
    qdev_prop_set_uint8(dev, "address", 0x36);
    object_property_add_child(machine, "s3-fuelgauge", OBJECT(dev));
    qdev_realize_and_unref(dev, BUS(fg_bus), &error_fatal);

    i2c_slave_create_simple(touchkey_bus, TYPE_S3_TOUCHKEY, 0x20);
}

static const TypeInfo s3_power_types[] = {
    {
        .name = TYPE_S3_REGCHIP,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(S3RegChip),
        .class_init = regchip_class_init,
    }, {
        .name = TYPE_S3_FUELGAUGE,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(S3FuelGauge),
        .instance_init = fg_init,
        .class_init = fg_class_init,
    }, {
        .name = TYPE_S3_TOUCHKEY,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(S3TouchKey),
        .class_init = touchkey_class_init,
    },
};

DEFINE_TYPES(s3_power_types)
