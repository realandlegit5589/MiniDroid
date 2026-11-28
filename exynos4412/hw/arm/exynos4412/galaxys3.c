/*
 * Samsung Galaxy S3 (GT-I9300, "m0"/"midas") machine: -M galaxys3
 *
 * Boots the stock Samsung kernel from the firmware's boot.img:
 *   qemu-system-arm -M galaxys3 -m 1G -smp 4 \
 *       -kernel zImage -initrd ramdisk.cpio.gz \
 *       -append "console=ttySAC2,115200 ..." \
 *       -drive if=sd,index=0,format=raw,file=emmc.img \
 *       -serial null -serial null -serial stdio
 *
 *   - 1 GiB LPDDR2 at 0x40000000 (up to 2 GiB accepted)
 *   - machine id 3765 (MACH_SMDK4412, "SMDK4x12")
 *   - eMMC image (GPT, Samsung partition layout) on SDHCI2.  The real
 *     phone has eMMC on the DesignWare host; mmc_blk assigns mmcblk0 to the
 *     first card found, so the stock fstab (/dev/block/mmcblk0pN) works.
 *     Card detect is GPX3(4), active low.
 *   - Hardware keys on GPX (active low): Home GPX0(1), Volume up GPX2(2),
 *     Power GPX2(7), Volume down GPX3(3).  Host keys: Home, F7 (Power),
 *     F9 / PageUp (Volume up), F8 / PageDown (Volume down).
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "system/reset.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/sd/sd.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "system/address-spaces.h"
#include "ui/input.h"
#include "standard-headers/linux/input.h"
#include "target/arm/cpu-qom.h"
#include "exynos4412.h"
#include "exynos4412_irom.h"
#include "s3_power.h"

#define GALAXYS3_BOARD_ID   3765    /* MACH_SMDK4412 */
#define GALAXYS3_EMMC_SDHCI 2
#define GALAXYS3_EMMC_CD    EXYNOS4412_GPX_PIN(3, 4)

#define TYPE_GALAXYS3_MACHINE MACHINE_TYPE_NAME("galaxys3")
OBJECT_DECLARE_SIMPLE_TYPE(GalaxyS3MachineState, GALAXYS3_MACHINE)

struct GalaxyS3MachineState {
    MachineState parent_obj;
    Exynos4412State soc;
    QemuInputHandlerState *keys;
    uint32_t board_rev;
};

#define GALAXYS3_ATAG_OFFSET    0x100       /* arm/boot.c KERNEL_ARGS_ADDR */
#define ATAG_NONE               0x00000000
#define ATAG_REVISION           0x54410007

/*
 * QEMU passes no ATAG_REVISION, so the kernel would see system_rev 0 (an
 * early M0 prototype): wrong button table (GPIO keys without interrupts),
 * legacy GPIO/sleep tables, etc.  Append the revision after QEMU has
 * written the boot tags (this handler is registered after arm_load_kernel).
 */
static void galaxys3_atag_reset(void *opaque)
{
    GalaxyS3MachineState *gms = opaque;
    hwaddr p = EXYNOS4412_DRAM_BASE + GALAXYS3_ATAG_OFFSET;
    uint32_t hdr[2];

    for (int i = 0; i < 64; i++) {
        address_space_read(&address_space_memory, p, MEMTXATTRS_UNSPECIFIED,
                           hdr, sizeof(hdr));
        hdr[0] = le32_to_cpu(hdr[0]);
        hdr[1] = le32_to_cpu(hdr[1]);
        if (hdr[1] == ATAG_NONE || hdr[0] == 0) {
            uint32_t tags[5] = {
                cpu_to_le32(3), cpu_to_le32(ATAG_REVISION),
                cpu_to_le32(gms->board_rev),
                0, cpu_to_le32(ATAG_NONE),
            };
            address_space_write(&address_space_memory, p,
                                MEMTXATTRS_UNSPECIFIED, tags, sizeof(tags));
            return;
        }
        if (hdr[1] == ATAG_REVISION) {
            return;
        }
        p += hdr[0] * 4;
    }
}

static struct arm_boot_info galaxys3_binfo;

static void galaxys3_write_secondary(ARMCPU *cpu,
                                     const struct arm_boot_info *info)
{
    /* The secondary holding pen is part of the iROM image */
}

static void galaxys3_reset_secondary(ARMCPU *cpu,
                                     const struct arm_boot_info *info)
{
    cpu_set_pc(CPU(cpu), info->smp_loader_start);
}

static const struct {
    unsigned int code;  /* Linux keycode */
    int pin;
} galaxys3_keymap[] = {
    { KEY_HOME,  EXYNOS4412_GPX_PIN(0, 1) },
    { KEY_F7,    EXYNOS4412_GPX_PIN(2, 7) },
    { KEY_F9,    EXYNOS4412_GPX_PIN(2, 2) },
    { KEY_PAGEUP,  EXYNOS4412_GPX_PIN(2, 2) },
    { KEY_F8,    EXYNOS4412_GPX_PIN(3, 3) },
    { KEY_PAGEDOWN,  EXYNOS4412_GPX_PIN(3, 3) },
};

static void galaxys3_key_event(DeviceState *dev, QemuConsole *src,
                               QemuInputEvent *evt)
{
    Exynos4412State *soc = EXYNOS4412_SOC(dev);

    for (int i = 0; i < ARRAY_SIZE(galaxys3_keymap); i++) {
        if (galaxys3_keymap[i].code == evt->key.key) {
            exynos4412_set_gpx_input(soc, galaxys3_keymap[i].pin,
                                     !evt->key.down);
        }
    }
}

static const QemuInputHandler galaxys3_key_handler = {
    .name  = "Galaxy S3 hardware keys",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = galaxys3_key_event,
};

static void galaxys3_attach_emmc(GalaxyS3MachineState *gms)
{
    DriveInfo *di = drive_get(IF_SD, 0, 0);
    BlockBackend *blk = di ? blk_by_legacy_dinfo(di) : NULL;
    DeviceState *card;

    card = qdev_new(TYPE_SD_CARD);
    qdev_prop_set_drive_err(card, "drive", blk, &error_fatal);
    qdev_realize_and_unref(card,
                           qdev_get_child_bus(gms->soc.sdhci[GALAXYS3_EMMC_SDHCI],
                                              "sd-bus"),
                           &error_fatal);
    exynos4412_set_gpx_input(&gms->soc, GALAXYS3_EMMC_CD, blk == NULL);
    if (!blk) {
        warn_report("galaxys3: no eMMC image (-drive if=sd,index=0,...); "
                    "Android will not find its partitions");
    }
}

static void galaxys3_init(MachineState *machine)
{
    GalaxyS3MachineState *gms = GALAXYS3_MACHINE(machine);

    if (machine->ram_size > EXYNOS4412_DRAM_MAX) {
        error_report("galaxys3: at most 2 GiB of RAM is supported");
        exit(1);
    }
    memory_region_add_subregion(get_system_memory(), EXYNOS4412_DRAM_BASE,
                                machine->ram);

    object_initialize_child(OBJECT(machine), "soc", &gms->soc,
                            TYPE_EXYNOS4412_SOC);
    qdev_prop_set_uint32(DEVICE(&gms->soc), "num-cpus", machine->smp.cpus);
    sysbus_realize(SYS_BUS_DEVICE(&gms->soc), &error_fatal);

    galaxys3_attach_emmc(gms);

    /* PMIC (I2C7), charger/MUIC MFD (GPIO I2C 17), fuel gauge (GPIO I2C 14),
     * as registered by mach-midas.c for the M0 board */
    s3_power_attach(gms->soc.i2c[7], gms->soc.i2c_if_pmic, gms->soc.i2c_fuel,
                    gms->soc.i2c_touchkey, OBJECT(machine));

    gms->keys = qemu_input_handler_register(DEVICE(&gms->soc),
                                            &galaxys3_key_handler);
    qemu_input_handler_activate(gms->keys);

    memset(&galaxys3_binfo, 0, sizeof(galaxys3_binfo));
    galaxys3_binfo.ram_size = machine->ram_size;
    galaxys3_binfo.board_id = GALAXYS3_BOARD_ID;
    galaxys3_binfo.loader_start = EXYNOS4412_DRAM_BASE;
    galaxys3_binfo.smp_loader_start = EXYNOS4412_IROM_SMP_PEN;
    galaxys3_binfo.write_secondary_boot = galaxys3_write_secondary;
    galaxys3_binfo.secondary_cpu_reset_hook = galaxys3_reset_secondary;
    arm_load_kernel(gms->soc.cpu[0], machine, &galaxys3_binfo);
    if (!galaxys3_binfo.dtb_filename) {
        qemu_register_reset(galaxys3_atag_reset, gms);
    }
}

static const char * const valid_cpu_types[] = {
    ARM_CPU_TYPE_NAME("cortex-a9"),
    NULL
};

static void galaxys3_get_rev(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &GALAXYS3_MACHINE(obj)->board_rev, errp);
}

static void galaxys3_set_rev(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &GALAXYS3_MACHINE(obj)->board_rev, errp);
}

static void galaxys3_instance_init(Object *obj)
{
    GALAXYS3_MACHINE(obj)->board_rev = 12;     /* retail GT-I9300 */
}

static void galaxys3_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Samsung Galaxy S3 GT-I9300 (Exynos4412)";
    mc->init = galaxys3_init;
    mc->valid_cpu_types = valid_cpu_types;
    mc->max_cpus = EXYNOS4412_NCPUS;
    mc->min_cpus = 1;
    mc->default_cpus = EXYNOS4412_NCPUS;
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "galaxys3.dram";
    object_class_property_add(oc, "board-rev", "uint32", galaxys3_get_rev,
                              galaxys3_set_rev, NULL, NULL);
    object_class_property_set_description(oc, "board-rev",
        "Board revision passed as ATAG_REVISION (kernel system_rev)");
    mc->ignore_memory_transaction_failures = true;
    mc->block_default_type = IF_SD;
}

static const TypeInfo galaxys3_type = {
    .name = TYPE_GALAXYS3_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(GalaxyS3MachineState),
    .instance_init = galaxys3_instance_init,
    .class_init = galaxys3_class_init,
    .interfaces = arm_machine_interfaces,
};

static void galaxys3_machine_register(void)
{
    type_register_static(&galaxys3_type);
}

type_init(galaxys3_machine_register)
