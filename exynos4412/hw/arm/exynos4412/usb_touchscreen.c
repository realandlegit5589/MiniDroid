/*
 * USB HID single-touch touchscreen ("usb-touchscreen").
 *
 * The Galaxy S3's own touch controller (Melfas MMS144 on I2C) is not
 * emulated.  The stock I9300 kernel does ship EHCI + USB HID, so touch input
 * is delivered as a USB digitizer instead: Linux maps the Tip Switch to
 * BTN_TOUCH and X/Y to ABS_X/ABS_Y, which Android 4.1 classifies as a touch
 * screen (with /system/usr/idc/QEMU_QEMU_USB_Touchscreen.idc from the
 * MiniDroid firmware overlay marking it internal).
 *
 * Reports reuse QEMU's HID core in tablet mode (buttons, X, Y, wheel), so
 * the left mouse button / VNC pointer press becomes the finger contact.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 or later.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/usb/usb.h"
#include "hw/usb/desc.h"
#include "hw/usb/hid.h"
#include "hw/input/hid.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "qom/object.h"

#define TYPE_USB_TOUCHSCREEN "usb-touchscreen"
OBJECT_DECLARE_SIMPLE_TYPE(USBTouchState, USB_TOUCHSCREEN)

struct USBTouchState {
    USBDevice dev;
    USBEndpoint *intr;
    HIDState hid;
    char *display;
    uint32_t head;
};

static const uint8_t touch_report_descriptor[] = {
    0x05, 0x0d,         /* Usage Page (Digitizer) */
    0x09, 0x04,         /* Usage (Touch Screen) */
    0xa1, 0x01,         /* Collection (Application) */
    0x09, 0x22,         /*   Usage (Finger) */
    0xa1, 0x00,         /*   Collection (Physical) */
    0x09, 0x42,         /*     Usage (Tip Switch) */
    0x15, 0x00,         /*     Logical Minimum (0) */
    0x25, 0x01,         /*     Logical Maximum (1) */
    0x75, 0x01,         /*     Report Size (1) */
    0x95, 0x01,         /*     Report Count (1) */
    0x81, 0x02,         /*     Input (Data, Variable, Absolute) */
    0x95, 0x07,         /*     Report Count (7) */
    0x81, 0x01,         /*     Input (Constant) */
    0x05, 0x01,         /*     Usage Page (Generic Desktop) */
    0x09, 0x30,         /*     Usage (X) */
    0x09, 0x31,         /*     Usage (Y) */
    0x15, 0x00,         /*     Logical Minimum (0) */
    0x26, 0xff, 0x7f,   /*     Logical Maximum (0x7fff) */
    0x35, 0x00,         /*     Physical Minimum (0) */
    0x46, 0xff, 0x7f,   /*     Physical Maximum (0x7fff) */
    0x75, 0x10,         /*     Report Size (16) */
    0x95, 0x02,         /*     Report Count (2) */
    0x81, 0x02,         /*     Input (Data, Variable, Absolute) */
    0x75, 0x08,         /*     Report Size (8) */
    0x95, 0x01,         /*     Report Count (1) */
    0x81, 0x01,         /*     Input (Constant): tablet wheel byte */
    0xc0,               /*   End Collection */
    0xc0,               /* End Collection */
};

enum {
    STR_MANUFACTURER = 1,
    STR_PRODUCT,
    STR_SERIAL,
    STR_CONFIG,
};

static const USBDescStrings touch_strings = {
    [STR_MANUFACTURER] = "QEMU",
    [STR_PRODUCT]      = "QEMU USB Touchscreen",
    [STR_SERIAL]       = "19300",
    [STR_CONFIG]       = "HID Touchscreen",
};

static const USBDescIface touch_iface = {
    .bInterfaceNumber   = 0,
    .bNumEndpoints      = 1,
    .bInterfaceClass    = USB_CLASS_HID,
    .bInterfaceProtocol = 0x00,
    .ndesc              = 1,
    .descs = (USBDescOther[]) {
        {
            .data = (uint8_t[]) {
                0x09, USB_DT_HID, 0x11, 0x01, 0x00, 0x01, USB_DT_REPORT,
                sizeof(touch_report_descriptor), 0,
            },
        },
    },
    .eps = (USBDescEndpoint[]) {
        {
            .bEndpointAddress = USB_DIR_IN | 0x01,
            .bmAttributes     = USB_ENDPOINT_XFER_INT,
            .wMaxPacketSize   = 8,
            .bInterval        = 4,  /* 1 ms at high speed */
        },
    },
};

static const USBDescDevice touch_device = {
    .bcdUSB             = 0x0200,
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 1,
            .bConfigurationValue = 1,
            .iConfiguration      = STR_CONFIG,
            .bmAttributes        = USB_CFG_ATT_ONE,
            .bMaxPower           = 50,
            .nif = 1,
            .ifs = &touch_iface,
        },
    },
};

static const USBDescDevice touch_device_fs = {
    .bcdUSB             = 0x0110,
    .bMaxPacketSize0    = 8,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 1,
            .bConfigurationValue = 1,
            .iConfiguration      = STR_CONFIG,
            .bmAttributes        = USB_CFG_ATT_ONE,
            .bMaxPower           = 50,
            .nif = 1,
            .ifs = &touch_iface,
        },
    },
};

static const USBDesc touch_desc = {
    .id = {
        .idVendor      = 0x0627,
        .idProduct     = 0x0003,
        .bcdDevice     = 0,
        .iManufacturer = STR_MANUFACTURER,
        .iProduct      = STR_PRODUCT,
        .iSerialNumber = STR_SERIAL,
    },
    .full = &touch_device_fs,
    .high = &touch_device,
    .str  = touch_strings,
};

static void touch_changed(HIDState *hs)
{
    USBTouchState *s = container_of(hs, USBTouchState, hid);
    usb_wakeup(s->intr, 0);
}

static void touch_handle_reset(USBDevice *dev)
{
    hid_reset(&USB_TOUCHSCREEN(dev)->hid);
}

static void touch_handle_control(USBDevice *dev, USBPacket *p, int request,
                                 int value, int index, int length,
                                 uint8_t *data)
{
    USBTouchState *s = USB_TOUCHSCREEN(dev);
    HIDState *hs = &s->hid;

    if (usb_desc_handle_control(dev, p, request, value, index, length,
                                data) >= 0) {
        return;
    }

    switch (request) {
    case InterfaceRequest | USB_REQ_GET_DESCRIPTOR:
        if ((value >> 8) == USB_DT_REPORT) {
            memcpy(data, touch_report_descriptor,
                   sizeof(touch_report_descriptor));
            p->actual_length = sizeof(touch_report_descriptor);
            return;
        }
        break;
    case HID_GET_REPORT:
        p->actual_length = hid_pointer_poll(hs, data, length);
        return;
    case HID_GET_IDLE:
        data[0] = hs->idle;
        p->actual_length = 1;
        return;
    case HID_SET_IDLE:
        hs->idle = (uint8_t)(value >> 8);
        hid_set_next_idle(hs);
        hid_pointer_activate(hs);
        return;
    }
    p->status = USB_RET_STALL;
}

static void touch_handle_data(USBDevice *dev, USBPacket *p)
{
    USBTouchState *s = USB_TOUCHSCREEN(dev);
    HIDState *hs = &s->hid;
    uint8_t buf[16];
    int len;

    if (p->pid != USB_TOKEN_IN || p->ep->nr != 1) {
        p->status = USB_RET_STALL;
        return;
    }
    hid_pointer_activate(hs);
    if (!hid_has_events(hs)) {
        p->status = USB_RET_NAK;
        return;
    }
    hid_set_next_idle(hs);
    len = hid_pointer_poll(hs, buf, MIN(p->iov.size, sizeof(buf)));
    if (len > 0) {
        buf[0] &= 1;            /* left button -> Tip Switch only */
    }
    usb_packet_copy(p, buf, len);
}

static void touch_realize(USBDevice *dev, Error **errp)
{
    USBTouchState *s = USB_TOUCHSCREEN(dev);

    dev->usb_desc = &touch_desc;
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    s->intr = usb_ep_get(dev, USB_TOKEN_IN, 1);
    hid_init(&s->hid, HID_TABLET, touch_changed);
    if (s->display && s->hid.s) {
        qemu_input_handler_bind(s->hid.s, s->display, s->head, NULL);
    }
}

static void touch_unrealize(USBDevice *dev)
{
    hid_free(&USB_TOUCHSCREEN(dev)->hid);
}

static const VMStateDescription vmstate_usb_touch = {
    .name = "usb-touchscreen",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_USB_DEVICE(dev, USBTouchState),
        VMSTATE_HID_POINTER_DEVICE(hid, USBTouchState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property touch_props[] = {
    DEFINE_PROP_STRING("display", USBTouchState, display),
    DEFINE_PROP_UINT32("head", USBTouchState, head, 0),
};

static void touch_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->realize        = touch_realize;
    uc->unrealize      = touch_unrealize;
    uc->handle_reset   = touch_handle_reset;
    uc->handle_control = touch_handle_control;
    uc->handle_data    = touch_handle_data;
    uc->handle_attach  = usb_desc_attach;
    uc->product_desc   = "QEMU USB Touchscreen";
    dc->vmsd = &vmstate_usb_touch;
    device_class_set_props(dc, touch_props);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo usb_touch_info = {
    .name          = TYPE_USB_TOUCHSCREEN,
    .parent        = TYPE_USB_DEVICE,
    .instance_size = sizeof(USBTouchState),
    .class_init    = touch_class_init,
};

static void usb_touch_register_types(void)
{
    type_register_static(&usb_touch_info);
}

type_init(usb_touch_register_types)
