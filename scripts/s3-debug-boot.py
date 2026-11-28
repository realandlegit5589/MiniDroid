#!/usr/bin/env python3
"""
Boot a kernel on -M galaxys3 headless, then dump the kernel log buffer and
CPU state through the QEMU monitor.  Useful when the kernel dies before the
serial console is registered.

    python3 scripts/s3-debug-boot.py --qemu build/qemu-system-arm \
        --kernel zImage --system-map System.map [--seconds 30] [-- extra qemu args]
"""
import argparse
import os
import socket
import subprocess
import sys
import tempfile
import time


def monitor(sock_path, cmd):
    s = socket.socket(socket.AF_UNIX)
    s.connect(sock_path)
    s.settimeout(5)
    buf = b""
    try:
        while not buf.endswith(b"(qemu) "):
            buf += s.recv(65536)
        s.sendall(cmd.encode() + b"\n")
        buf = b""
        time.sleep(0.5)
        while True:
            try:
                chunk = s.recv(65536)
            except socket.timeout:
                break
            if not chunk:
                break
            buf += chunk
            if buf.endswith(b"(qemu) "):
                break
    finally:
        s.close()
    return buf.decode(errors="replace")


def symbol(system_map, name):
    for line in open(system_map):
        addr, _t, sym = line.split()[:3]
        if sym == name:
            return int(addr, 16)
    raise SystemExit(f"{name} not in {system_map}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--qemu", required=True)
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--system-map", required=True)
    ap.add_argument("--initrd")
    ap.add_argument("--append", default="console=ttySAC2,115200 loglevel=8")
    ap.add_argument("--seconds", type=float, default=30)
    ap.add_argument("--smp", default="4")
    ap.add_argument("extra", nargs="*")
    a = ap.parse_args()

    tmp = tempfile.mkdtemp(prefix="s3dbg-")
    mon = os.path.join(tmp, "mon.sock")
    serial = os.path.join(tmp, "serial.log")
    cmd = [a.qemu, "-M", "galaxys3", "-m", "1G", "-smp", a.smp,
           "-kernel", a.kernel, "-append", a.append, "-display", "none",
           "-serial", "null", "-serial", "null", "-serial", f"file:{serial}",
           "-monitor", f"unix:{mon},server,nowait"]
    if a.initrd:
        cmd += ["-initrd", a.initrd]
    cmd += a.extra
    proc = subprocess.Popen(cmd)
    time.sleep(a.seconds)

    print("==== CPU state ====")
    print(monitor(mon, "info registers -a"))
    # With log_buf_len= the buffer is reallocated; follow the log_buf pointer
    ptr_phys = symbol(a.system_map, "log_buf") - 0xC0000000 + 0x40000000
    ptr_dump = os.path.join(tmp, "ptr.bin")
    monitor(mon, f'pmemsave 0x{ptr_phys:x} 4 "{ptr_dump}"')
    time.sleep(0.5)
    log_buf = int.from_bytes(open(ptr_dump, "rb").read(4), "little")
    phys = log_buf - 0xC0000000 + 0x40000000
    meta = {}
    for name in ("log_buf_len", "log_end"):
        p = symbol(a.system_map, name) - 0xC0000000 + 0x40000000
        f = os.path.join(tmp, name)
        monitor(mon, f'pmemsave 0x{p:x} 4 "{f}"')
        time.sleep(0.3)
        meta[name] = int.from_bytes(open(f, "rb").read(4), "little")
    print(f"log_buf=0x{log_buf:x} len={meta['log_buf_len']} end={meta['log_end']}")
    dump = os.path.join(tmp, "logbuf.bin")
    reply = monitor(mon, f'pmemsave 0x{phys:x} 0x{meta["log_buf_len"]:x} "{dump}"')
    time.sleep(1)
    if not os.path.exists(dump):
        print("pmemsave failed:", reply[-300:])
        proc.kill()
        return
    monitor(mon, "quit")
    proc.wait(timeout=10)

    print("==== serial (ttySAC2) ====")
    print(open(serial, errors="replace").read()[-4000:])
    print("==== kernel log buffer ====")
    data = open(dump, "rb").read()
    n, end = meta["log_buf_len"], meta["log_end"]
    if end > n:     # ring wrapped: oldest bytes start at end % n
        data = data[end % n:] + data[:end % n]
    else:
        data = data[:end]
    sys.stdout.write(data.decode(errors="replace"))


if __name__ == "__main__":
    main()
