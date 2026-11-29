#!/usr/bin/env python3
"""
Prepare stock Samsung Galaxy S3 (GT-I9300) Android 4.1 firmware for the
MiniDroid `-M galaxys3` QEMU board.

    python3 scripts/s3-firmware.py prepare I9300XXDLJ4_*.tar.md5 [more.tar.md5] \
        --out images/ [--emmc-size 16G] [--no-fixes] [--lite]

Produces in --out:
    zImage            stock kernel, extracted from boot.img
    ramdisk.cpio.gz   stock ramdisk, extracted from boot.img
    cmdline           kernel command line to use with QEMU
    emmc.img          sparse GPT disk with the I9300 partition layout:
                        p1 BOTA0  p2 BOTA1  p3 EFS     p4 PARAM  p5 BOOT
                        p6 RECOVERY p7 RADIO p8 CACHE  p9 SYSTEM p10 HIDDEN
                        p11 OTA   p12 USERDATA
    report.txt        what was found / changed

The firmware itself is never redistributed: you supply the .tar.md5 you
downloaded for your own device.

Emulator compatibility fixes ("--fixes", on by default) are applied to the
SYSTEM partition with e2fsprogs' debugfs (no root / loop mounts needed),
driven by exynos4412/firmware/s3-fixes.txt.  They replace hardware-specific
blobs that cannot work under QEMU (Mali GPU, FIMG2D hwcomposer, ...) with
Android's software paths.  Requires: mke2fs, debugfs (e2fsprogs).
"""
import argparse
import gzip
import hashlib
import io
import os
import shutil
import struct
import subprocess
import sys
import tarfile
import uuid
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FIXES = os.path.join(ROOT, "exynos4412", "firmware", "s3-fixes.txt")
SECTOR = 512
MiB = 1024 * 1024

# GT-I9300 16 GB PIT, in partition order (name, size in MiB, filesystem, image)
# Sizes follow the stock PIT closely; USERDATA takes the rest of the disk.
I9300_LAYOUT = [
    ("BOTA0",    4,    None,   None),
    ("BOTA1",    4,    None,   None),
    ("EFS",      20,   "ext4", None),
    ("PARAM",    8,    None,   "param.bin"),
    ("BOOT",     8,    None,   "boot.img"),
    ("RECOVERY", 8,    None,   "recovery.img"),
    ("RADIO",    16,   None,   "modem.bin"),
    ("CACHE",    1024, "ext4", "cache.img"),
    ("SYSTEM",   1536, "ext4", "system.img"),
    ("HIDDEN",   512,  "ext4", "hidden.img"),
    ("OTA",      8,    None,   None),
    ("USERDATA", 0,    "ext4", None),
]
FIRST_LBA = 8192          # 4 MiB: the real eMMC keeps the boot loader here
LINUX_DATA_GUID = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4")


def log(report, msg):
    print(msg)
    report.append(msg)


def parse_size(s):
    mult = {"K": 1 << 10, "M": 1 << 20, "G": 1 << 30}
    s = s.strip().upper()
    if s[-1] in mult:
        return int(float(s[:-1]) * mult[s[-1]])
    return int(s)


# --------------------------------------------------------------------------
# Samsung .tar.md5 / Android boot.img / sparse images
# --------------------------------------------------------------------------

def extract_tar_md5(path, dest, report):
    with open(path, "rb") as f:
        data = f.read()
    # Odin packages are a tar followed by "<md5>  <name>\n"
    tail = data[-512:].split(b"\n")
    for line in tail:
        parts = line.strip().split()
        if len(parts) == 2 and len(parts[0]) == 32:
            body_len = data.rfind(parts[0])
            md5 = hashlib.md5(data[:body_len]).hexdigest()
            ok = md5 == parts[0].decode()
            log(report, f"{os.path.basename(path)}: md5 {'OK' if ok else 'MISMATCH'}")
            break
    found = []
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:") as tar:
        for m in tar:
            if not m.isfile():
                continue
            name = os.path.basename(m.name)
            if os.sep in name or name.startswith("."):
                continue
            with tar.extractfile(m) as src, open(os.path.join(dest, name), "wb") as out:
                shutil.copyfileobj(src, out)
            found.append(name)
    log(report, f"  contents: {', '.join(found)}")
    return found


def unpack_bootimg(path, out_dir, report):
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"ANDROID!":
        raise SystemExit(f"{path}: not an Android boot image")
    (kernel_size, kernel_addr, ramdisk_size, ramdisk_addr, second_size,
     second_addr, tags_addr, page_size) = struct.unpack_from("<8I", data, 8)
    name = data[48:64].split(b"\0")[0].decode("latin1")
    cmdline = data[64:576].split(b"\0")[0].decode("latin1")

    def pages(n):
        return (n + page_size - 1) // page_size

    k_off = page_size
    r_off = k_off + pages(kernel_size) * page_size
    with open(os.path.join(out_dir, "zImage"), "wb") as f:
        f.write(data[k_off:k_off + kernel_size])
    with open(os.path.join(out_dir, "ramdisk.cpio.gz"), "wb") as f:
        f.write(data[r_off:r_off + ramdisk_size])
    log(report, f"boot.img: kernel {kernel_size} B @0x{kernel_addr:08x}, "
                f"ramdisk {ramdisk_size} B @0x{ramdisk_addr:08x}, page {page_size}, "
                f"name '{name}', cmdline '{cmdline}'")
    return cmdline


SPARSE_MAGIC = 0xED26FF3A


def is_sparse(path):
    with open(path, "rb") as f:
        hdr = f.read(4)
    return len(hdr) == 4 and struct.unpack("<I", hdr)[0] == SPARSE_MAGIC


def sparse_to_raw(src, dst):
    """Android sparse image -> raw image (simg2img)."""
    with open(src, "rb") as f, open(dst, "wb") as out:
        (magic, major, minor, file_hdr_sz, chunk_hdr_sz, blk_sz, total_blks,
         total_chunks, _crc) = struct.unpack("<IHHHHIIII", f.read(28))
        assert magic == SPARSE_MAGIC and major == 1
        f.seek(file_hdr_sz)
        for _ in range(total_chunks):
            ctype, _r, chunk_sz, total_sz = struct.unpack("<HHII", f.read(12))
            f.seek(chunk_hdr_sz - 12, 1)
            payload = total_sz - chunk_hdr_sz
            length = chunk_sz * blk_sz
            if ctype == 0xCAC1:       # raw
                remaining = length
                while remaining:
                    buf = f.read(min(remaining, 4 * MiB))
                    out.write(buf)
                    remaining -= len(buf)
            elif ctype == 0xCAC2:     # fill
                fill = f.read(4) * (blk_sz // 4)
                if fill == b"\0" * blk_sz:
                    out.seek(length, 1)
                else:
                    for _b in range(chunk_sz):
                        out.write(fill)
            elif ctype == 0xCAC3:     # don't care
                out.seek(length, 1)
            elif ctype == 0xCAC4:     # crc32
                f.seek(payload, 1)
            else:
                raise SystemExit(f"{src}: unknown sparse chunk 0x{ctype:x}")
        out.truncate(total_blks * blk_sz)


def raw_image(path, workdir):
    if not is_sparse(path):
        return path
    raw = os.path.join(workdir, os.path.basename(path) + ".raw")
    sparse_to_raw(path, raw)
    return raw


# --------------------------------------------------------------------------
# Ramdisk inspection: confirm which mmcblk0pN the firmware mounts where
# --------------------------------------------------------------------------

def cpio_files(gz_path):
    with open(gz_path, "rb") as f:
        raw = f.read()
    try:
        data = gzip.decompress(raw)
    except OSError:
        return {}
    files, off = {}, 0
    while off + 110 <= len(data) and data[off:off + 6] in (b"070701", b"070702"):
        fields = [int(data[off + 6 + 8 * i: off + 14 + 8 * i], 16) for i in range(13)]
        filesize, namesize = fields[6], fields[11]
        name_off = off + 110
        name = data[name_off:name_off + namesize - 1].decode("latin1")
        data_off = (name_off + namesize + 3) & ~3
        if name == "TRAILER!!!":
            break
        files[name] = data[data_off:data_off + filesize]
        off = (data_off + filesize + 3) & ~3
    return files


def cpio_entries(data):
    """Parse a newc cpio archive into [(name, fields, body)]."""
    entries, off = [], 0
    while off + 110 <= len(data) and data[off:off + 6] in (b"070701", b"070702"):
        fields = [int(data[off + 6 + 8 * i: off + 14 + 8 * i], 16) for i in range(13)]
        filesize, namesize = fields[6], fields[11]
        name_off = off + 110
        name = data[name_off:name_off + namesize - 1].decode("latin1")
        data_off = (name_off + namesize + 3) & ~3
        if name == "TRAILER!!!":
            break
        entries.append((name, fields, data[data_off:data_off + filesize]))
        off = (data_off + filesize + 3) & ~3
    return entries


def cpio_build(entries):
    out = bytearray()
    for ino, (name, fields, body) in enumerate(entries + [("TRAILER!!!", None, b"")], 1):
        if fields is None:
            fields = [0] * 13
        fields = list(fields)
        fields[0] = ino
        fields[6] = len(body)
        fields[11] = len(name) + 1
        out += b"070701" + b"".join(b"%08X" % v for v in fields)
        out += name.encode("latin1") + b"\0"
        out += b"\0" * ((-len(out)) % 4)
        out += body
        out += b"\0" * ((-len(out)) % 4)
    return bytes(out)


MINIDROID_RC = """# MiniDroid galaxys3: emulator services (added by scripts/s3-firmware.py)
on post-fs-data
    # usb-netserial link: QEMU user networking (slirp) DNS and ADB over TCP
    setprop net.dns1 10.0.2.3
    setprop net.dns2 8.8.8.8
    setprop service.adb.tcp.port 5555

on boot
    # Never suspend to RAM: the S3 kernel halts the CPU and expects the PMU
    # to power it down until a wake-up.  The emulated PMU does not, so the
    # kernel panics ("sleep resumed to originator?") with its console
    # already suspended, and Samsung's handler reboots the phone a few
    # minutes after the screen goes off.  Screen-off (early suspend) and CPU
    # idle are unaffected.
    write /sys/power/wake_lock minidroid-nosuspend
    # Shell on the emulated UART console (ttySAC2), independent of adbd
    start console
    # FIMG2D (2D blitter) is not emulated: blits would time out and nothing
    # reaches the screen.  Without access, Samsung's Skia/gralloc paths fall
    # back to software drawing.
    chmod 0000 /dev/fimg2d
    # pegasusq hotplugs cores from run-queue statistics that never ask for
    # more than CPU0 under QEMU, leaving the software renderer and the whole
    # framework on one core.  Keep all four online.
    write /sys/devices/system/cpu/cpufreq/pegasusq/hotplug_lock 4

on property:sys.boot_completed=1
    start md-firstboot

# Once per /data: shorter UI animations (overlay/system/bin/minidroid-firstboot).
# Jelly Bean's init limits service names to 16 characters.
service md-firstboot /system/bin/sh /system/bin/minidroid-firstboot
    disabled
    oneshot
    user root

# Re-enable / disable the apps minidroid-firstboot turned off; the MiniDroid
# app sets the property over adb (overlay/system/bin/minidroid-apps).
on property:debug.minidroid.apps=enable
    start md-apps
on property:debug.minidroid.apps=disable
    start md-apps

service md-apps /system/bin/sh /system/bin/minidroid-apps
    disabled
    oneshot
    user root

# Two usb-netserial links (see scripts/run-galaxys3.sh):
#  - serial "mgmt": tun0 10.0.3.15, always up, no default route (adb, app)
#  - serial "wlan": the emulated Wi-Fi adapter wlan0 (TAP), configured by
#    Android's Wi-Fi stack (minidroid-wifid stands in for wpa_supplicant)
service minidroid-netd /system/bin/logwrapper /system/bin/minidroid-netd @mgmt mgmt
    class main
    user root

service md-wlan /system/bin/logwrapper /system/bin/minidroid-netd @wlan tap wlan0
    class main
    user root
"""


# Ramdisk files patched in place: (path, offset, original bytes, new bytes).
# dhd.ko (Broadcom BCM4334 driver): its init and exit functions only return
# 0 ("mov r0, #0; bx lr"), so Samsung's Wi-Fi HAL can load the module (and
# set its firmware_path parameter) with no SDIO Wi-Fi chip present.
RAMDISK_BYTE_PATCHES = (
    ("lib/modules/dhd.ko", 0x4bda4, "0dc0a0e1f0dd2de9", "0000a0e31eff2fe1"),
    ("lib/modules/dhd.ko", 0x4bd58, "0dc0a0e100d82de9", "0000a0e31eff2fe1"),
)

# init services whose binary is replaced (stock files stay in /system)
SERVICE_BINARIES = {
    "/system/bin/wpa_supplicant": "/system/bin/minidroid-wifid",
    "/system/bin/p2p_supplicant": "/system/bin/minidroid-wifid",
}


# Services that drive hardware with no emulated counterpart.  cbd keeps
# power-cycling the HSIC link to boot the XMM6262 modem, which resets the
# EHCI PHY and re-enumerates every USB device (touch, network, audio).
DISABLE_SERVICES = ("cpboot-daemon", "gpsd", "mcDriverDaemon")


def disable_services(rc_text, report):
    out = []
    for line in rc_text.splitlines():
        w = line.split()
        if len(w) >= 2 and w[0] == "service" and w[1] in DISABLE_SERVICES:
            # "disabled" alone still allows an explicit "start <name>"
            # (cbd is started that way), so also neuter the command.
            out.append(f"service {w[1]} /system/bin/sleep 2147483647")
            out.append("    disabled    # MiniDroid: no such hardware in the emulator")
            out.append(f"    # was: {' '.join(w[2:])}")
            log(report, f"Ramdisk: disabled service {w[1]}")
            continue
        out.append(line)
    return "\n".join(out) + "\n"


def patch_ramdisk(path, report):
    """Add /init.minidroid.rc to the stock ramdisk and import it."""
    data = gzip.decompress(open(path, "rb").read())
    entries = cpio_entries(data)
    names = [e[0] for e in entries]
    if "init.minidroid.rc" in names:
        return
    shutil.copy(path, path.replace(".cpio.gz", "-stock.cpio.gz"))
    patched = []
    for name, fields, body in entries:
        if name == "init.rc":
            body = b"import /init.minidroid.rc\n" + body
        if name.endswith(".rc"):
            text = disable_services(body.decode("latin1"), report)
            for old, new in SERVICE_BINARIES.items():
                if old + " " in text or old + "\n" in text:
                    text = text.replace(old + " ", new + " ").replace(old + "\n", new + "\n")
                    log(report, f"Ramdisk: {name}: {old} -> {new}")
            body = text.encode("latin1")
        for fpath, off, old, new in RAMDISK_BYTE_PATCHES:
            if name == fpath:
                old_b, new_b = bytes.fromhex(old), bytes.fromhex(new)
                if body[off:off + len(old_b)] == old_b:
                    body = body[:off] + new_b + body[off + len(new_b):]
                    log(report, f"Ramdisk: patched {fpath} @{off:#x}")
                else:
                    log(report, f"Ramdisk: {fpath} @{off:#x} differs, not patched")
        patched.append((name, fields, body))
    tmpl = next(e[1] for e in entries if e[0] == "init.rc")
    rc_fields = list(tmpl)
    rc_fields[1] = 0o100750         # mode
    patched.append(("init.minidroid.rc", rc_fields, MINIDROID_RC.encode()))
    with open(path, "wb") as f:
        f.write(gzip.compress(cpio_build(patched), 9))
    log(report, "Ramdisk: added /init.minidroid.rc (network helper, DNS, ADB over TCP)")


def check_mounts(ramdisk, report):
    files = cpio_files(ramdisk)
    mounts = []
    for name, body in files.items():
        if name.endswith(".rc") or name.startswith("fstab"):
            for line in body.decode("latin1").splitlines():
                w = line.split()
                if "mmcblk0p" in line and w and (w[0] == "mount" or name.startswith("fstab")):
                    mounts.append(f"  {name}: {line.strip()}")
    if mounts:
        log(report, "Ramdisk mounts:")
        for m in mounts:
            log(report, m)
    names = [p[0] for p in I9300_LAYOUT]
    expect = {"/system": names.index("SYSTEM") + 1, "/data": names.index("USERDATA") + 1,
              "/cache": names.index("CACHE") + 1, "/efs": names.index("EFS") + 1}
    for mnt, idx in expect.items():
        dev = f"mmcblk0p{idx} "
        if mounts and not any(dev in m + " " and f" {mnt}" in m for m in mounts):
            log(report, f"  WARNING: {mnt} is not mounted from {dev.strip()} by this "
                        f"ramdisk; adjust I9300_LAYOUT")


# --------------------------------------------------------------------------
# Filesystems and SYSTEM fixes
# --------------------------------------------------------------------------

def need(tool):
    path = shutil.which(tool) or shutil.which(tool, path="/sbin:/usr/sbin:/usr/local/sbin:"
                                              "/opt/homebrew/opt/e2fsprogs/sbin:"
                                              "/usr/local/opt/e2fsprogs/sbin")
    if not path:
        raise SystemExit(f"'{tool}' not found: install e2fsprogs "
                         f"(apt install e2fsprogs / brew install e2fsprogs)")
    return path


# Files a retail phone keeps on /efs.  Without factorymode/keystr = "ON",
# Samsung's FactoryTestApp believes the phone is on the production line and
# paints its hardware-info overlay over every screen.  The app also rewrites
# them to "OFF" when it sees no SIM, so they are made immutable (chattr +i).
EFS_FILES = {
    "FactoryApp/factorymode": "ON",
    "FactoryApp/keystr": "ON",
}


def make_ext4(path, size, label, files=None, workdir=None):
    with open(path, "wb") as f:
        f.truncate(size)
    cmd = [need("mke2fs"), "-q", "-F", "-t", "ext4", "-L", label,
           "-O", "^metadata_csum,^64bit,^huge_file,^dir_nlink,^extra_isize",
           "-I", "256", "-b", "4096"]
    if files:
        root = os.path.join(workdir, label + "-root")
        for rel, text in files.items():
            p = os.path.join(root, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "w") as f:
                f.write(text)
        cmd += ["-d", root]
    subprocess.run(cmd + [path], check=True)
    if files:
        sif = []
        for rel in files:
            sif += [f"sif /{rel} uid 1000", f"sif /{rel} gid 1000",
                    f"sif /{rel} mode 0100644",
                    # extents (0x80000) + immutable (0x10)
                    f"sif /{rel} flags 0x80010"]
        for d in sorted({os.path.dirname(rel) for rel in files} - {""}):
            sif += [f"sif /{d} uid 1000", f"sif /{d} gid 1000"]
        script = os.path.join(workdir, label + ".debugfs")
        with open(script, "w") as f:
            f.write("\n".join(sif) + "\n")
        subprocess.run([need("debugfs"), "-w", "-f", script, path],
                       check=True, capture_output=True)


OVERLAY = os.path.join(ROOT, "exynos4412", "firmware", "overlay")


def have_gles():
    """True when scripts/build-gles.sh has filled the overlay."""
    egl = os.path.join(OVERLAY, "system", "lib", "egl")
    return all(os.path.exists(os.path.join(egl, f"lib{api}_{drv}.so"))
               for api in ("EGL", "GLESv1_CM", "GLESv2")
               for drv in ("minidroid", "swiftshader"))


def apply_fixes(system_raw, workdir, report, lite=False):
    """Apply exynos4412/firmware/s3-fixes.txt to SYSTEM with debugfs."""
    debugfs = need("debugfs")
    cmds = []
    overlay = OVERLAY
    gles = have_gles()
    log(report, "GLES: SwiftShader GLES 2.0 + pixelflinger composition" if gles else
        "GLES: scripts/build-gles.sh not run; software GLES 1.x only, hwui disabled")
    for line in open(FIXES):
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        op, *args = line.split()
        if op in ("gles", "nogles"):
            if (op == "gles") != gles:
                continue
            op, *args = args
        if op in ("lite", "full"):
            if (op == "lite") != lite:
                continue
            op, *args = args
        if op == "disable":                 # rename blob so the HAL loader skips it
            for p in args:
                cmds += [f"ln {p} {p}.minidroid-disabled", f"unlink {p}"]
        elif op == "remove":
            for p in args:
                cmds.append(f"rm {p}")
        elif op == "write":                 # write <guest path> <inline text>
            path, text = args[0], " ".join(args[1:]).encode().decode("unicode_escape")
            tmp = os.path.join(workdir, "fix-" + os.path.basename(path))
            with open(tmp, "w") as f:
                f.write(text)
            cmds += [f"rm {path}", f"write {tmp} {path}",
                     f"sif {path} mode 0100644", f"sif {path} uid 0", f"sif {path} gid 0"]
        elif op == "symlink":               # symlink <guest path> <target>
            cmds += [f"rm {args[0]}", f"symlink {args[0]} {args[1]}"]
        elif op == "prop":                  # prop key=value (build.prop)
            cmds.append(("prop", args[0]))
        else:
            raise SystemExit(f"s3-fixes.txt: unknown op '{op}'")

    # build.prop edits need a read-modify-write
    props = [c[1] for c in cmds if isinstance(c, tuple)]
    cmds = [c for c in cmds if not isinstance(c, tuple)]
    if props:
        bp = os.path.join(workdir, "build.prop")
        subprocess.run([debugfs, "-R", f"dump /build.prop {bp}", system_raw],
                       check=True, capture_output=True)
        lines = open(bp, encoding="latin1").read().splitlines()
        for kv in props:
            k = kv.split("=", 1)[0]
            lines = [l for l in lines if not l.startswith(k + "=")]
            lines.append(kv)
        with open(bp, "w", encoding="latin1") as f:
            f.write("\n".join(lines) + "\n# MiniDroid galaxys3 fixes applied\n")
        cmds += ["rm /build.prop", f"write {bp} /build.prop",
                 "sif /build.prop mode 0100644"]

    # Optional user-provided overlay (e.g. AOSP gralloc.default.so)
    if os.path.isdir(overlay):
        for dirpath, _dirs, fnames in os.walk(overlay):
            for fn in fnames:
                if fn.startswith("."):
                    continue
                host = os.path.join(dirpath, fn)
                guest = "/" + os.path.relpath(host, os.path.join(overlay, "system"))
                mode = "0100755" if guest.startswith(("/bin/", "/xbin/")) else "0100644"
                cmds += [f"rm {guest}", f"write {host} {guest}",
                         f"sif {guest} mode {mode}", f"sif {guest} uid 0",
                         f"sif {guest} gid {2000 if mode == '0100755' else 0}"]

    script = os.path.join(workdir, "fixes.debugfs")
    with open(script, "w") as f:
        f.write("\n".join(cmds) + "\n")
    res = subprocess.run([debugfs, "-w", "-f", script, system_raw],
                         capture_output=True, text=True)
    for line in (res.stdout + res.stderr).splitlines():
        line = line.strip()
        if (not line or line.startswith("debugfs ") or line.startswith("debugfs: ")
                or line.startswith("Allocated inode") or "unlink_file_by_name" in line):
            continue
        if "File not found by ext2_lookup" in line:
            if not line.startswith("rm:"):      # removing a not-yet-present overlay file
                log(report, f"  not in this firmware: {line.split(':')[0]}")
            continue
        log(report, f"  debugfs: {line}")
    if res.returncode:
        raise SystemExit("debugfs failed while applying fixes")
    log(report, f"Applied {len(cmds)} debugfs operations from s3-fixes.txt")


# --------------------------------------------------------------------------
# GPT disk image
# --------------------------------------------------------------------------

def write_gpt(disk, size_bytes, parts):
    """parts: list of (name, first_lba, last_lba)."""
    nsect = size_bytes // SECTOR
    entries = bytearray(128 * 128)
    disk_guid = uuid.uuid4()
    for i, (name, first, last) in enumerate(parts):
        e = struct.pack("<16s16sQQQ72s", LINUX_DATA_GUID.bytes_le, uuid.uuid4().bytes_le,
                        first, last, 0, name.encode("utf-16-le"))
        entries[i * 128:(i + 1) * 128] = e
    ent_crc = zlib.crc32(entries) & 0xffffffff

    def header(my_lba, alt_lba, ent_lba):
        h = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0,
                        my_lba, alt_lba, 34, nsect - 34, disk_guid.bytes_le,
                        ent_lba, 128, 128, ent_crc)
        crc = zlib.crc32(h) & 0xffffffff
        h = h[:16] + struct.pack("<I", crc) + h[20:]
        return h + b"\0" * (SECTOR - len(h))

    mbr = bytearray(SECTOR)
    struct.pack_into("<B3sB3sII", mbr, 446, 0, b"\x00\x02\x00", 0xEE, b"\xff\xff\xff",
                     1, min(nsect - 1, 0xffffffff))
    mbr[510:512] = b"\x55\xaa"
    disk.seek(0)
    disk.write(mbr)
    disk.write(header(1, nsect - 1, 2))
    disk.write(entries)
    disk.seek((nsect - 33) * SECTOR)
    disk.write(entries)
    disk.write(header(nsect - 1, 1, nsect - 33))


def copy_into(disk, offset, src, limit):
    size = os.path.getsize(src)
    if size > limit:
        raise SystemExit(f"{src} ({size} B) does not fit its partition ({limit} B)")
    disk.seek(offset)
    with open(src, "rb") as f:
        while True:
            buf = f.read(4 * MiB)
            if not buf:
                break
            if buf.count(0) == len(buf):
                disk.seek(len(buf), 1)     # keep the image sparse
            else:
                disk.write(buf)


def cmd_prepare(args):
    out = os.path.abspath(args.out)
    work = os.path.join(out, "work")
    os.makedirs(work, exist_ok=True)
    report = []

    for pkg in args.firmware:
        extract_tar_md5(pkg, work, report)

    def have(name):
        p = os.path.join(work, name)
        return p if os.path.exists(p) else None

    if not have("boot.img") or not have("system.img"):
        raise SystemExit("firmware must contain at least boot.img and system.img "
                         "(use the full 'CODE'/single-file I9300 package)")

    stock_cmdline = unpack_bootimg(have("boot.img"), out, report)
    shutil.move(os.path.join(out, "zImage"), os.path.join(out, "zImage"))
    check_mounts(os.path.join(out, "ramdisk.cpio.gz"), report)
    if not args.no_fixes:
        patch_ramdisk(os.path.join(out, "ramdisk.cpio.gz"), report)

    # GLES 2.0 (hwui, TouchWiz effects) comes from the SwiftShader driver
    # in SYSTEM.  Without it, qemu=1 qemu.gles=0 (ro.kernel.qemu*) make
    # Android 4.1's GLES20Canvas.isAvailable() report no hwui, so apps draw
    # in software instead of failing with "eglConfig not initialized".
    cmdline = ("console=ttySAC2,115200 loglevel=4 androidboot.console=ttySAC2 "
               + ("" if have_gles() or args.no_fixes else "qemu=1 qemu.gles=0 ") +
               "lcdtype=8 vmalloc=144m consoleblank=0 "
               "androidboot.serialno=MINIDROIDS3 androidboot.bootloader=I9300MINIDROID "
               "androidboot.emmc_checksum=3 androidboot.odin_download=1 "
               "pmic_info=67 sec_debug.level=0 sec_log=0x100000@0x46000000 "
               + stock_cmdline).strip()
    with open(os.path.join(out, "cmdline"), "w") as f:
        f.write(cmdline + "\n")

    emmc_size = parse_size(args.emmc_size)
    if emmc_size & (emmc_size - 1):
        raise SystemExit("--emmc-size must be a power of two (QEMU SD card rule)")

    nsect = emmc_size // SECTOR
    # Convert sparse images first so partitions can grow to fit them
    raw_imgs = {}
    for name, mib, _fs, img in I9300_LAYOUT:
        if img and have(img):
            raw_imgs[name] = raw_image(have(img), work)

    parts, lba = [], FIRST_LBA
    for name, mib, _fs, _img in I9300_LAYOUT:
        if name in raw_imgs and mib:
            need_mib = -(-os.path.getsize(raw_imgs[name]) // MiB)
            if need_mib > mib:
                log(report, f"{name}: growing partition {mib} -> {need_mib} MiB to fit image")
                mib = need_mib
        sectors = mib * MiB // SECTOR if mib else (nsect - 34 - lba)
        parts.append((name, lba, lba + sectors - 1))
        lba += sectors
    if parts[-1][2] <= parts[-1][1]:
        raise SystemExit("eMMC too small for the I9300 layout")

    disk_path = os.path.join(out, "emmc.img")
    with open(disk_path, "wb") as disk:
        disk.truncate(emmc_size)
        write_gpt(disk, emmc_size, parts)
        for (name, mib, fs, img), (_n, first, last) in zip(I9300_LAYOUT, parts):
            limit = (last - first + 1) * SECTOR
            src = raw_imgs.get(name)
            if src:
                raw = src
                if name == "SYSTEM" and not args.no_fixes:
                    apply_fixes(raw, work, report, lite=args.lite)
                copy_into(disk, first * SECTOR, raw, limit)
                log(report, f"p{parts.index((_n, first, last)) + 1:<2} {name:<9} <- {img}")
            elif fs == "ext4":
                tmp = os.path.join(work, f"{name.lower()}.ext4")
                # USERDATA: keep a modest filesystem inside the big partition
                make_ext4(tmp, min(limit, 4 << 30), name.lower(),
                          EFS_FILES if name == "EFS" else None, work)
                copy_into(disk, first * SECTOR, tmp, limit)
                os.unlink(tmp)
                log(report, f"p{parts.index((_n, first, last)) + 1:<2} {name:<9} <- new ext4")
            else:
                log(report, f"p{parts.index((_n, first, last)) + 1:<2} {name:<9} (empty)")

    with open(os.path.join(out, "report.txt"), "w") as f:
        f.write("\n".join(report) + "\n")
    if not args.keep_work:
        shutil.rmtree(work)
    print(f"\nReady: {out}/zImage, ramdisk.cpio.gz, cmdline, emmc.img")
    print(f"Run:   scripts/run-galaxys3.sh {out}")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("prepare", help="build QEMU images from stock firmware")
    p.add_argument("firmware", nargs="+", help="I9300 .tar.md5 package(s)")
    p.add_argument("--out", default=os.path.join(ROOT, "images"))
    p.add_argument("--emmc-size", default="16G")
    p.add_argument("--no-fixes", action="store_true",
                   help="leave SYSTEM byte-identical to the firmware")
    p.add_argument("--keep-work", action="store_true")
    p.add_argument("--lite", action="store_true",
                   help="for slow hosts (phones): no boot animation; on the first "
                        "boot skip the setup wizard, disable background apps "
                        "(minidroid-disable.txt) and halve UI animations")
    p = sub.add_parser("bootimg", help="unpack a boot.img")
    p.add_argument("bootimg")
    p.add_argument("--out", default=".")
    p = sub.add_parser("simg2img", help="convert an Android sparse image")
    p.add_argument("src")
    p.add_argument("dst")
    args = ap.parse_args()

    if args.cmd == "prepare":
        cmd_prepare(args)
    elif args.cmd == "bootimg":
        unpack_bootimg(args.bootimg, args.out, [])
    elif args.cmd == "simg2img":
        sparse_to_raw(args.src, args.dst)


if __name__ == "__main__":
    main()
