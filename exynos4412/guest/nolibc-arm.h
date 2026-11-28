/*
 * Minimal freestanding runtime for ARM EABI Linux (no libc).
 *
 * Static glibc refuses to run on kernels older than its configured minimum
 * (3.2 on current toolchains) and the stock GT-I9300 kernel is 3.0.31, so
 * the guest helpers are built with -nostdlib against these few syscalls.
 */
#ifndef NOLIBC_ARM_H
#define NOLIBC_ARM_H

typedef unsigned long size_t;
typedef long ssize_t;

#define NR_exit         1
#define NR_read         3
#define NR_write        4
#define NR_open         5
#define NR_close        6
#define NR_ioctl        54
#define NR_poll         168
#define NR_nanosleep    162
#define NR_socket       281

#define O_RDWR      02
#define O_NOCTTY    0400
#define EINTR       4
#define EAGAIN      11
#define EEXIST      17

static long sys3(long nr, long a, long b, long c)
{
    register long r7 __asm__("r7") = nr;
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2) : "memory");
    return r0;
}

static int errno_v;
#define SYS_RET(x) ({ long _r = (x); if (_r < 0 && _r > -4096) { errno_v = -_r; _r = -1; } _r; })

static ssize_t read(int fd, void *b, size_t n) { return SYS_RET(sys3(NR_read, fd, (long)b, n)); }
static ssize_t write(int fd, const void *b, size_t n) { return SYS_RET(sys3(NR_write, fd, (long)b, n)); }
static int open(const char *p, int f) { return SYS_RET(sys3(NR_open, (long)p, f, 0)); }
static int close(int fd) { return SYS_RET(sys3(NR_close, fd, 0, 0)); }
static int ioctl(int fd, unsigned long req, void *arg) { return SYS_RET(sys3(NR_ioctl, fd, req, (long)arg)); }
static int socket(int d, int t, int p) { return SYS_RET(sys3(NR_socket, d, t, p)); }

struct pollfd { int fd; short events; short revents; };
#define POLLIN  0x001
#define POLLERR 0x008
#define POLLHUP 0x010
static int poll(struct pollfd *p, unsigned long n, int t) { return SYS_RET(sys3(NR_poll, (long)p, n, t)); }

struct timespec_k { long tv_sec; long tv_nsec; };
static void sleep(int s)
{
    struct timespec_k ts = { s, 0 };
    sys3(NR_nanosleep, (long)&ts, 0, 0);
}

static __attribute__((noreturn)) void exit(int code)
{
    for (;;) {
        sys3(NR_exit, code, 0, 0);
    }
}

static void *memset(void *d, int c, size_t n)
{
    unsigned char *p = d;
    while (n--) *p++ = c;
    return d;
}

static void *memcpy(void *d, const void *s, size_t n)
{
    unsigned char *p = d;
    const unsigned char *q = s;
    while (n--) *p++ = *q++;
    return d;
}

static size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static void puts_err(const char *s)
{
    write(2, s, strlen(s));
}

/* gcc may emit calls to these for struct copies/zeroing */
void *__aeabi_memset(void *d, size_t n, int c) { return memset(d, c, n); }
void __aeabi_memclr(void *d, size_t n) { memset(d, 0, n); }
void __aeabi_memclr4(void *d, size_t n) { memset(d, 0, n); }
void __aeabi_memcpy(void *d, const void *s, size_t n) { memcpy(d, s, n); }
void __aeabi_memcpy4(void *d, const void *s, size_t n) { memcpy(d, s, n); }

int main(int argc, char **argv);

__attribute__((naked, noreturn)) void _start(void)
{
    __asm__ volatile(
        "ldr r0, [sp]\n"        /* argc */
        "add r1, sp, #4\n"      /* argv */
        "bl  __start_c\n");
}

__attribute__((used, noreturn)) void __start_c(int argc, char **argv)
{
    exit(main(argc, argv));
}

#endif
