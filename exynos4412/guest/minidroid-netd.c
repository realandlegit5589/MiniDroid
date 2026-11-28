/*
 * minidroid-netd: guest side of the MiniDroid Galaxy S3 network link.
 *
 * Bridges a TUN interface (tun0, 10.0.2.15/24, default route) to the QEMU
 * "usb-netserial" device (a PL2303 seen as /dev/ttyUSB0) using SLIP framing
 * (RFC 1055).  The stock GT-I9300 kernel has TUN and the PL2303 driver but no
 * async PPP or USB-Ethernet, so this is the smallest path to IP networking.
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

/* 10.0.2.15 / 255.255.255.0 in network byte order (little-endian CPU) */
#define IP_GUEST    (10u | (0u << 8) | (2u << 16) | (15u << 24))
#define IP_NETMASK  (255u | (255u << 8) | (255u << 16) | (0u << 24))

static const char *tty_path = "/dev/ttyUSB0";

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
    set_name(ifr.name, "tun0");
    ifr.u.flags = IFF_TUN | IFF_NO_PI;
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
    set_name(ifr.name, "tun0");
    sin->family = AF_INET;
    sin->addr = addr;
    if (ioctl(s, req, &ifr) < 0) {
        puts_err("minidroid-netd: address ioctl failed\n");
    }
}

static void configure_if(void)
{
    struct ifreq_k ifr;
    struct rtentry_k rt;
    int s = socket(AF_INET, SOCK_DGRAM, 0);

    if (s < 0) {
        die("socket");
    }
    set_addr(s, SIOCSIFADDR, IP_GUEST);
    set_addr(s, SIOCSIFNETMASK, IP_NETMASK);

    memset(&ifr, 0, sizeof(ifr));
    set_name(ifr.name, "tun0");
    ifr.u.mtu = MTU;
    ioctl(s, SIOCSIFMTU, &ifr);
    ioctl(s, SIOCGIFFLAGS, &ifr);
    ifr.u.flags |= IFF_UP | IFF_RUNNING;
    if (ioctl(s, SIOCSIFFLAGS, &ifr) < 0) {
        puts_err("minidroid-netd: ifup failed\n");
    }

    memset(&rt, 0, sizeof(rt));
    rt.dst.family = AF_INET;
    rt.genmask.family = AF_INET;
    rt.flags = RTF_UP;
    rt.dev = "tun0";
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

    if (argc > 1) {
        tty_path = argv[1];
    }
    tun = open_tun();
    if (tun < 0) {
        die("cannot create tun0");
    }
    configure_if();
    tty = open_tty();
    puts_err("minidroid-netd: tun0 (10.0.2.15) <-> ");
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
