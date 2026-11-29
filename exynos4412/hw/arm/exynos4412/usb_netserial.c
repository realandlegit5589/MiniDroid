/*
 * "usb-netserial": IP networking for the stock Galaxy S3 kernel.
 *
 * The GT-I9300 kernel has no USB-Ethernet or async-PPP support, but it does
 * build in the PL2303 USB-serial driver and TUN.  This device presents a
 * Prolific PL2303 (067b:2303) on the EHCI bus; the guest-side helper
 * (exynos4412/guest/minidroid-netd.c) bridges /dev/tun <-> /dev/ttyUSB0
 * with SLIP framing (RFC 1055).  On the host side every SLIP frame is an
 * IPv4 packet that is wrapped in Ethernet and handed to a QEMU netdev
 * (normally -netdev user, i.e. slirp with its NAT, DNS and hostfwd), and
 * vice versa.  ARP for the guest address is answered here.
 *
 *   -netdev user,id=n0,hostfwd=tcp:127.0.0.1:15555-10.0.2.15:5555
 *   -device usb-netserial,netdev=n0
 *
 * With ethernet=on each SLIP frame is a whole Ethernet frame instead, for a
 * guest TAP interface (the emulated Wi-Fi adapter wlan0): the guest does its
 * own ARP and DHCP against the netdev.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 or later.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/usb/usb.h"
#include "hw/usb/desc.h"
#include "hw/core/qdev-properties.h"
#include "net/net.h"
#include "net/eth.h"
#include "qom/object.h"

#define TYPE_USB_NETSERIAL "usb-netserial"
OBJECT_DECLARE_SIMPLE_TYPE(USBNetSerialState, USB_NETSERIAL)

#define SLIP_END        0xc0
#define SLIP_ESC        0xdb
#define SLIP_ESC_END    0xdc
#define SLIP_ESC_ESC    0xdd

#define FRAME_MAX       2048
#define TXQ_SIZE        (256 * 1024)


struct USBNetSerialState {
    USBDevice dev;
    NICConf conf;
    NICState *nic;

    uint8_t line[7];            /* PL2303 line coding */

    /* guest -> host SLIP decoder */
    uint8_t rx[FRAME_MAX];
    int rx_len;
    bool rx_esc;
    bool rx_overflow;

    /* host -> guest SLIP byte queue (ring) */
    uint8_t *txq;
    uint32_t txq_head, txq_tail;

    uint8_t peer_mac[6];        /* slirp's virtual gateway MAC */
    bool peer_known;
    bool ethernet;              /* SLIP carries Ethernet frames (TAP) */
};

/* ---------------------------------------------------------------------- */

enum {
    STR_MANUFACTURER = 1,
    STR_PRODUCT,
    STR_SERIAL,
};

static const USBDescStrings ns_strings = {
    [STR_MANUFACTURER] = "Prolific Technology Inc.",
    [STR_PRODUCT]      = "USB-Serial Controller (MiniDroid net)",
    [STR_SERIAL]       = "19300",
};

#define NS_IFACE(bulk_mps)                                                  \
    {                                                                       \
        .bInterfaceNumber   = 0,                                            \
        .bNumEndpoints      = 3,                                            \
        .bInterfaceClass    = 0xff,                                         \
        .eps = (USBDescEndpoint[]) {                                        \
            { .bEndpointAddress = USB_DIR_IN | 0x01,                        \
              .bmAttributes = USB_ENDPOINT_XFER_INT,                        \
              .wMaxPacketSize = 10, .bInterval = 1 },                       \
            { .bEndpointAddress = USB_DIR_OUT | 0x02,                       \
              .bmAttributes = USB_ENDPOINT_XFER_BULK,                       \
              .wMaxPacketSize = bulk_mps },                                 \
            { .bEndpointAddress = USB_DIR_IN | 0x03,                        \
              .bmAttributes = USB_ENDPOINT_XFER_BULK,                       \
              .wMaxPacketSize = bulk_mps },                                 \
        },                                                                  \
    }

static const USBDescIface ns_iface_fs = NS_IFACE(64);
static const USBDescIface ns_iface_hs = NS_IFACE(512);

static const USBDescDevice ns_device_fs = {
    .bcdUSB = 0x0110, .bMaxPacketSize0 = 64, .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) { {
        .bNumInterfaces = 1, .bConfigurationValue = 1,
        .bmAttributes = USB_CFG_ATT_ONE, .bMaxPower = 50,
        .nif = 1, .ifs = &ns_iface_fs,
    } },
};

static const USBDescDevice ns_device_hs = {
    .bcdUSB = 0x0200, .bMaxPacketSize0 = 64, .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) { {
        .bNumInterfaces = 1, .bConfigurationValue = 1,
        .bmAttributes = USB_CFG_ATT_ONE, .bMaxPower = 50,
        .nif = 1, .ifs = &ns_iface_hs,
    } },
};

static const USBDesc ns_desc = {
    .id = {
        .idVendor = 0x067b, .idProduct = 0x2303,
        .bcdDevice = 0x0300,                    /* PL2303 HX */
        .iManufacturer = STR_MANUFACTURER,
        .iProduct = STR_PRODUCT,
        .iSerialNumber = STR_SERIAL,
    },
    .full = &ns_device_fs,
    .high = &ns_device_hs,
    .str = ns_strings,
};

/* ---------------------------------------------------------------------- */
/* host -> guest                                                           */

static uint32_t txq_used(USBNetSerialState *s)
{
    return s->txq_head - s->txq_tail;
}

static void txq_put(USBNetSerialState *s, uint8_t b)
{
    s->txq[s->txq_head++ % TXQ_SIZE] = b;
}

static bool slip_queue_packet(USBNetSerialState *s, const uint8_t *p,
                              size_t len)
{
    /* worst case every byte escaped + two END markers */
    if (txq_used(s) + 2 * len + 2 > TXQ_SIZE) {
        return false;
    }
    txq_put(s, SLIP_END);
    for (size_t i = 0; i < len; i++) {
        if (p[i] == SLIP_END) {
            txq_put(s, SLIP_ESC);
            txq_put(s, SLIP_ESC_END);
        } else if (p[i] == SLIP_ESC) {
            txq_put(s, SLIP_ESC);
            txq_put(s, SLIP_ESC_ESC);
        } else {
            txq_put(s, p[i]);
        }
    }
    txq_put(s, SLIP_END);
    return true;
}

static void ns_send_arp_reply(USBNetSerialState *s, const uint8_t *req)
{
    uint8_t f[42];

    memcpy(f, req + 6, 6);                  /* dst = requester */
    memcpy(f + 6, s->conf.macaddr.a, 6);    /* src = guest */
    f[12] = 0x08; f[13] = 0x06;
    f[14] = 0x00; f[15] = 0x01;             /* Ethernet */
    f[16] = 0x08; f[17] = 0x00;             /* IPv4 */
    f[18] = 6; f[19] = 4;
    f[20] = 0x00; f[21] = 0x02;             /* reply */
    memcpy(f + 22, s->conf.macaddr.a, 6);   /* sender MAC */
    memcpy(f + 28, req + 38, 4);            /* sender IP = asked target */
    memcpy(f + 32, req + 22, 6);            /* target MAC */
    memcpy(f + 38, req + 28, 4);            /* target IP */
    qemu_send_packet(qemu_get_queue(s->nic), f, sizeof(f));
}

static bool ns_can_receive(NetClientState *nc)
{
    USBNetSerialState *s = qemu_get_nic_opaque(nc);
    return txq_used(s) < TXQ_SIZE / 2;
}

static ssize_t ns_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    USBNetSerialState *s = qemu_get_nic_opaque(nc);
    uint16_t type;

    if (size < 14) {
        return size;
    }
    if (s->ethernet) {
        return slip_queue_packet(s, buf, size) ? size : 0;
    }
    type = (buf[12] << 8) | buf[13];
    memcpy(s->peer_mac, buf + 6, 6);
    s->peer_known = true;

    /*
     * The guest end is a point-to-point TUN with no ARP of its own.  Slirp
     * only ever asks for the guest's address (10.0.2.15, or 10.0.3.15 on
     * the minidroid-netd "mgmt" link), so answer every request.
     */
    if (type == ETH_P_ARP && size >= 42 &&
        buf[20] == 0 && buf[21] == 1) {                 /* request */
        ns_send_arp_reply(s, buf);
    } else if (type == ETH_P_IP) {
        if (!slip_queue_packet(s, buf + 14, size - 14)) {
            return 0;                                   /* retry later */
        }
    }
    return size;
}

static NetClientInfo ns_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = ns_can_receive,
    .receive = ns_receive,
};

/* ---------------------------------------------------------------------- */
/* guest -> host                                                           */

static void ns_emit_frame(USBNetSerialState *s)
{
    uint8_t f[14 + FRAME_MAX];

    if (s->ethernet) {
        if (s->rx_len >= 14) {
            qemu_send_packet(qemu_get_queue(s->nic), s->rx, s->rx_len);
        }
        return;
    }
    if (s->rx_len < 20 || (s->rx[0] >> 4) != 4) {
        return;                     /* only IPv4 is bridged */
    }
    if (s->peer_known) {
        memcpy(f, s->peer_mac, 6);
    } else {
        memset(f, 0xff, 6);
    }
    memcpy(f + 6, s->conf.macaddr.a, 6);
    f[12] = 0x08;
    f[13] = 0x00;
    memcpy(f + 14, s->rx, s->rx_len);
    qemu_send_packet(qemu_get_queue(s->nic), f, 14 + s->rx_len);
}

static void slip_input(USBNetSerialState *s, const uint8_t *p, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        uint8_t c = p[i];

        if (c == SLIP_END) {
            if (s->rx_len && !s->rx_overflow) {
                ns_emit_frame(s);
            }
            s->rx_len = 0;
            s->rx_esc = false;
            s->rx_overflow = false;
            continue;
        }
        if (s->rx_esc) {
            c = (c == SLIP_ESC_END) ? SLIP_END :
                (c == SLIP_ESC_ESC) ? SLIP_ESC : c;
            s->rx_esc = false;
        } else if (c == SLIP_ESC) {
            s->rx_esc = true;
            continue;
        }
        if (s->rx_len < FRAME_MAX) {
            s->rx[s->rx_len++] = c;
        } else {
            s->rx_overflow = true;
        }
    }
}

/* ---------------------------------------------------------------------- */
/* USB                                                                     */

static void ns_handle_reset(USBDevice *dev)
{
    USBNetSerialState *s = USB_NETSERIAL(dev);

    s->rx_len = 0;
    s->rx_esc = false;
    s->txq_head = s->txq_tail = 0;
    /* 115200 8N1 */
    s->line[0] = 0x00; s->line[1] = 0xc2; s->line[2] = 0x01; s->line[3] = 0;
    s->line[4] = 0; s->line[5] = 0; s->line[6] = 8;
}

static void ns_handle_control(USBDevice *dev, USBPacket *p, int request,
                              int value, int index, int length, uint8_t *data)
{
    USBNetSerialState *s = USB_NETSERIAL(dev);

    if (usb_desc_handle_control(dev, p, request, value, index, length,
                                data) >= 0) {
        return;
    }
    switch (request) {
    case 0x2120:                            /* SET_LINE_REQUEST */
        memcpy(s->line, data, MIN(length, 7));
        return;
    case 0xa121:                            /* GET_LINE_REQUEST */
        memcpy(data, s->line, 7);
        p->actual_length = 7;
        return;
    case 0x2122:                            /* SET_CONTROL (DTR/RTS) */
    case 0x2123:                            /* BREAK */
        return;
    case 0xc001:                            /* vendor read */
        data[0] = (value == 0x8484 || value == 0x8383) ? 0x00 : 0x02;
        p->actual_length = 1;
        return;
    case 0x4001:                            /* vendor write */
        return;
    }
    p->status = USB_RET_STALL;
}

static void ns_handle_data(USBDevice *dev, USBPacket *p)
{
    USBNetSerialState *s = USB_NETSERIAL(dev);
    uint8_t buf[512];
    size_t n;

    switch (p->pid) {
    case USB_TOKEN_OUT:
        if (p->ep->nr != 2) {
            break;
        }
        while ((n = MIN(p->iov.size - p->actual_length, sizeof(buf)))) {
            usb_packet_copy(p, buf, n);
            slip_input(s, buf, n);
        }
        return;
    case USB_TOKEN_IN:
        if (p->ep->nr == 1) {               /* modem status: nothing new */
            p->status = USB_RET_NAK;
            return;
        }
        if (p->ep->nr != 3) {
            break;
        }
        n = MIN(MIN(txq_used(s), p->iov.size), sizeof(buf));
        if (!n) {
            p->status = USB_RET_NAK;
            return;
        }
        for (size_t i = 0; i < n; i++) {
            buf[i] = s->txq[s->txq_tail++ % TXQ_SIZE];
        }
        usb_packet_copy(p, buf, n);
        if (txq_used(s) < TXQ_SIZE / 2) {
            qemu_flush_queued_packets(qemu_get_queue(s->nic));
        }
        return;
    default:
        break;
    }
    p->status = USB_RET_STALL;
}

static void ns_realize(USBDevice *dev, Error **errp)
{
    USBNetSerialState *s = USB_NETSERIAL(dev);

    dev->usb_desc = &ns_desc;
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    s->txq = g_malloc(TXQ_SIZE);

    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&ns_net_info, &s->conf,
                          object_get_typename(OBJECT(s)), dev->qdev.id,
                          &dev->qdev.mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
    ns_handle_reset(dev);
}

static void ns_unrealize(USBDevice *dev)
{
    USBNetSerialState *s = USB_NETSERIAL(dev);

    qemu_del_nic(s->nic);
    g_free(s->txq);
}

static const Property ns_props[] = {
    DEFINE_NIC_PROPERTIES(USBNetSerialState, conf),
    DEFINE_PROP_BOOL("ethernet", USBNetSerialState, ethernet, false),
};

static void ns_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->realize        = ns_realize;
    uc->unrealize      = ns_unrealize;
    uc->handle_reset   = ns_handle_reset;
    uc->handle_control = ns_handle_control;
    uc->handle_data    = ns_handle_data;
    uc->handle_attach  = usb_desc_attach;
    uc->product_desc   = "MiniDroid USB serial network (PL2303)";
    device_class_set_props(dc, ns_props);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo ns_info = {
    .name          = TYPE_USB_NETSERIAL,
    .parent        = TYPE_USB_DEVICE,
    .instance_size = sizeof(USBNetSerialState),
    .class_init    = ns_class_init,
};

static void ns_register_types(void)
{
    type_register_static(&ns_info);
}

type_init(ns_register_types)
