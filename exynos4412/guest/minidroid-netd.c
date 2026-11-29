/*
 * minidroid-netd: guest side of the MiniDroid Galaxy S3 network link.
 *
 * Bridges a TUN/TAP interface to a QEMU "usb-netserial" device (a PL2303
 * seen as /dev/ttyUSBn) using SLIP framing (RFC 1055).  The stock GT-I9300
 * kernel has TUN and the PL2303 driver but no async PPP or USB-Ethernet, so
 * this is the smallest path to IP networking.
 *
 *   minidroid-netd <tty>               tun0 10.0.2.15/24 + default route
 *   minidroid-netd <tty> mgmt          tun0 10.0.3.15/24, no default route
 *                                      (always-on link for adb)
 *   minidroid-netd <tty> tap <ifname>  TAP Ethernet interface, left down and
 *                                      unconfigured: the emulated Wi-Fi
 *                                      adapter (wlan0), which Android brings
 *                                      up and configures with DHCP.  The
 *                                      device needs ethernet=on.
 *
 * <tty> is a path, or @<serial> for the ttyUSB whose USB device has that
 * serial number (QEMU: -device usb-netserial,serial=<serial>).
 *
 * Freestanding (no libc) so it runs on the 3.0 kernel; see nolibc-arm.h.
 * Started by /init.minidroid.rc, which s3-firmware.py adds to the ramdisk.
 *
 *   arm-linux-gnueabi-gcc -Os -static -nostdlib -ffreestanding -march=armv7-a \
 *       -fno-stack-protector -o minidroid-netd minidroid-netd.c -lgcc
 */
#include "nolibc-arm.h"

#define SLIP_END     0xc0
#define SLIP_ESC     0xdb
#define SLIP_ESC_END 0xdc
#define SLIP_ESC_ESC 0xdd
#define MTU          1500

/* --- kernel ABI (ARM EABI) ------------------------------------------- */
#define AF_INET         2
#define SOCK_DGRAM      2
#define TUNSETIFF       0x400454ca
#define IFF_TUN         0x0001
#define IFF_TAP         0x0002
#define SIOCSIFHWADDR   0x8924
#define ARPHRD_ETHER    1
#define O_RDONLY        0
#define IFF_NO_PI       0x1000
#define IFF_UP          0x1
#define IFF_RUNNING     0x40
#define SIOCADDRT       0x890b
#define SIOCGIFFLAGS    0x8913
#define SIOCSIFFLAGS    0x8914
#define SIOCSIFADDR     0x8916
#define SIOCSIFNETMASK  0x891c
#define SIOCSIFMTU      0x8922
#define RTF_UP          0x1
#define TCGETS          0x5401
#define TCSETS          0x5402

struct sockaddr_k { unsigned short family; char data[14]; };
struct sockaddr_in_k {
    unsigned short family;
    unsigned short port;
    unsigned int addr;          /* network byte order */
    unsigned char zero[8];
};
struct ifreq_k {
    char name[16];
    union {
        struct sockaddr_k addr;
        short flags;
        int mtu;
        char pad[16];
    } u;
};
struct rtentry_k {
    unsigned long pad1;
    struct sockaddr_k dst, gateway, genmask;
    unsigned short flags;
    short pad2;
    unsigned long pad3;
    void *pad4;
    short metric;
    char *dev;
    unsigned long mtu, window;
    unsigned short irtt;
};
struct termios_k {
    unsigned int iflag, oflag, cflag, lflag;
    unsigned char line;
    unsigned char cc[19];
};

/* 10.0.x.15 / 255.255.255.0 in network byte order (little-endian CPU) */
#define IP_GUEST    (10u | (0u << 8) | (2u << 16) | (15u << 24))
#define IP_MGMT     (10u | (0u << 8) | (3u << 16) | (15u << 24))
#define IP_NETMASK  (255u | (255u << 8) | (255u << 16) | (0u << 24))

static const char *tty_path = "/dev/ttyUSB0";
static char tty_buf[32];
static const char *ifname = "tun0";
static int tap_mode;
/* Locally administered, fixed: Android keeps Wi-Fi settings per MAC */
static const unsigned char tap_mac[6] = { 0x02, 0x00, 0x53, 0x33, 0x00, 0x15 };

static void die(const char *msg)
{
    puts_err("minidroid-netd: ");
    puts_err(msg);
    puts_err("\n");
    exit(1);
}

static void set_name(char *dst, const char *src)
{
    memset(dst, 0, 16);
    for (int i = 0; i < 15 && src[i]; i++) {
        dst[i] = src[i];
    }
}

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++, b++;
    }
    return *a == *b;
}

/* "@serial" -> /dev/ttyUSBn whose USB device reports that serial number */
static const char *find_tty(const char *serial)
{
    static const char digits[] = "0123456789";
    for (int tries = 0; tries < 60; tries++) {
        for (int n = 0; n < 10; n++) {
            char path[64];
            char got[32];
            int len = 21;
            memcpy(path, "/sys/class/tty/ttyUSB", len);
            path[len++] = digits[n];
            memcpy(path + len, "/device/../../serial", 21);
            int fd = open(path, O_RDONLY);
            if (fd < 0) {
                continue;
            }
            ssize_t r = read(fd, got, sizeof(got) - 1);
            close(fd);
            if (r <= 0) {
                continue;
            }
            got[r] = 0;
            if (got[r - 1] == '\n') {
                got[r - 1] = 0;
            }
            if (streq(got, serial)) {
                memcpy(tty_buf, "/dev/ttyUSB", 11);
                tty_buf[11] = digits[n];
                tty_buf[12] = 0;
                return tty_buf;
            }
        }
        sleep(1);                   /* USB still enumerating */
    }
    die("no ttyUSB with that USB serial");
    return 0;
}

static int open_tun(void)
{
    struct ifreq_k ifr;
    int fd = open("/dev/tun", O_RDWR);

    if (fd < 0) {
        fd = open("/dev/net/tun", O_RDWR);
    }
    if (fd < 0) {
        return -1;
    }
    memset(&ifr, 0, sizeof(ifr));
    set_name(ifr.name, ifname);
    ifr.u.flags = (tap_mode ? IFF_TAP : IFF_TUN) | IFF_NO_PI;
    if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void set_addr(int s, unsigned long req, unsigned int addr)
{
    struct ifreq_k ifr;
    struct sockaddr_in_k *sin = (struct sockaddr_in_k *)&ifr.u.addr;

    memset(&ifr, 0, sizeof(ifr));
    set_name(ifr.name, ifname);
    sin->family = AF_INET;
    sin->addr = addr;
    if (ioctl(s, req, &ifr) < 0) {
        puts_err("minidroid-netd: address ioctl failed\n");
    }
}

static void configure_tap(void)
{
    struct ifreq_k ifr;
    int s = socket(AF_INET, SOCK_DGRAM, 0);

    if (s < 0) {
        die("socket");
    }
    memset(&ifr, 0, sizeof(ifr));
    set_name(ifr.name, ifname);
    ifr.u.addr.family = ARPHRD_ETHER;
    memcpy(ifr.u.addr.data, tap_mac, 6);
    if (ioctl(s, SIOCSIFHWADDR, &ifr) < 0) {
        puts_err("minidroid-netd: set MAC failed\n");
    }
    memset(&ifr, 0, sizeof(ifr));
    set_name(ifr.name, ifname);
    ifr.u.mtu = MTU;
    ioctl(s, SIOCSIFMTU, &ifr);
    close(s);
}

static void configure_if(int mgmt)
{
    struct ifreq_k ifr;
    struct rtentry_k rt;
    int s = socket(AF_INET, SOCK_DGRAM, 0);

    if (s < 0) {
        die("socket");
    }
    set_addr(s, SIOCSIFADDR, mgmt ? IP_MGMT : IP_GUEST);
    set_addr(s, SIOCSIFNETMASK, IP_NETMASK);

    memset(&ifr, 0, sizeof(ifr));
    set_name(ifr.name, ifname);
    ifr.u.mtu = MTU;
    ioctl(s, SIOCSIFMTU, &ifr);
    ioctl(s, SIOCGIFFLAGS, &ifr);
    ifr.u.flags |= IFF_UP | IFF_RUNNING;
    if (ioctl(s, SIOCSIFFLAGS, &ifr) < 0) {
        puts_err("minidroid-netd: ifup failed\n");
    }
    if (mgmt) {
        close(s);
        return;
    }

    memset(&rt, 0, sizeof(rt));
    rt.dst.family = AF_INET;
    rt.genmask.family = AF_INET;
    rt.flags = RTF_UP;
    rt.dev = (char *)ifname;
    if (ioctl(s, SIOCADDRT, &rt) < 0 && errno_v != EEXIST) {
        puts_err("minidroid-netd: default route failed\n");
    }
    close(s);
}

static int open_tty(void)
{
    struct termios_k t;
    int fd;

    while ((fd = open(tty_path, O_RDWR | O_NOCTTY)) < 0) {
        sleep(1);                   /* USB enumeration may still be running */
    }
    if (ioctl(fd, TCGETS, &t) == 0) {
        /* cfmakeraw + 115200 8N1 */
        t.iflag &= ~(01 | 02 | 010 | 040 | 0100 | 0200 | 0400 | 02000);
        t.oflag &= ~01;
        t.lflag &= ~(010 | 0100 | 02 | 01 | 0100000);
        t.cflag &= ~(060 | 0400 | 0010017);
        t.cflag |= 060 | 04000 | 0200 | 0010002;   /* CS8 CLOCAL CREAD B115200 */
        t.cc[6] = 1;                                /* VMIN */
        t.cc[5] = 0;                                /* VTIME */
        ioctl(fd, TCSETS, &t);
    }
    return fd;
}

static int write_all(int fd, const unsigned char *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno_v == EINTR || errno_v == EAGAIN) {
                continue;
            }
            return -1;
        }
        p += w;
        n -= w;
    }
    return 0;
}

static int slip_send(int fd, const unsigned char *p, size_t n)
{
    static unsigned char out[2 * 4096 + 2];
    size_t o = 0;

    out[o++] = SLIP_END;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == SLIP_END) {
            out[o++] = SLIP_ESC;
            out[o++] = SLIP_ESC_END;
        } else if (p[i] == SLIP_ESC) {
            out[o++] = SLIP_ESC;
            out[o++] = SLIP_ESC_ESC;
        } else {
            out[o++] = p[i];
        }
    }
    out[o++] = SLIP_END;
    return write_all(fd, out, o);
}

int main(int argc, char **argv)
{
    static unsigned char frame[MTU + 64], buf[4096];
    size_t flen = 0;
    int esc = 0, overflow = 0;
    int tun, tty;

    int mgmt = 0;

    if (argc > 1) {
        tty_path = argv[1][0] == '@' ? find_tty(argv[1] + 1) : argv[1];
    }
    if (argc > 2 && streq(argv[2], "mgmt")) {
        mgmt = 1;
    } else if (argc > 3 && streq(argv[2], "tap")) {
        tap_mode = 1;
        ifname = argv[3];
    }
    tun = open_tun();
    if (tun < 0) {
        die("cannot create the TUN/TAP interface");
    }
    if (tap_mode) {
        configure_tap();
    } else {
        configure_if(mgmt);
    }
    tty = open_tty();
    puts_err("minidroid-netd: ");
    puts_err(ifname);
    puts_err(tap_mode ? " (TAP)" : mgmt ? " (10.0.3.15)" : " (10.0.2.15)");
    puts_err(" <-> ");
    puts_err(tty_path);
    puts_err(" up\n");

    for (;;) {
        struct pollfd pfd[2] = {
            { tun, POLLIN, 0 },
            { tty, POLLIN, 0 },
        };
        if (poll(pfd, 2, -1) < 0) {
            continue;
        }
        if (pfd[0].revents & POLLIN) {
            ssize_t n = read(tun, buf, sizeof(buf));
            if (n > 0 && slip_send(tty, buf, n) < 0) {
                close(tty);
                tty = open_tty();
            }
        }
        if (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(tty, buf, sizeof(buf));
            if (n <= 0) {
                close(tty);
                tty = open_tty();       /* device re-enumerated */
                continue;
            }
            for (ssize_t i = 0; i < n; i++) {
                unsigned char c = buf[i];
                if (c == SLIP_END) {
                    if (flen && !overflow) {
                        write(tun, frame, flen);
                    }
                    flen = 0;
                    esc = overflow = 0;
                    continue;
                }
                if (esc) {
                    c = c == SLIP_ESC_END ? SLIP_END :
                        c == SLIP_ESC_ESC ? SLIP_ESC : c;
                    esc = 0;
                } else if (c == SLIP_ESC) {
                    esc = 1;
                    continue;
                }
                if (flen < sizeof(frame)) {
                    frame[flen++] = c;
                } else {
                    overflow = 1;
                }
            }
        }
    }
}
