# MiniDroid — Samsung Galaxy S3 (GT-I9300) Emulator

MiniDroid runs the **stock Samsung Galaxy S3 Android 4.1 firmware** on a new
**Exynos4412 board for QEMU 11.1.3** (`-M galaxys3`). The board boots
Samsung's own kernel from the firmware's `boot.img` and mounts the firmware's
own partitions from an emulated eMMC. It is packaged as an Android app
(`id.neotica.minidroid`) and also runs on desktop QEMU.

This replaces the previous Android 1.6 Goldfish port; that version is still in
the git history (tag/commit `137de79`).

> The firmware is not included. Download the GT-I9300 Android 4.1 package for
> your own device and convert it locally with `scripts/s3-firmware.py`.
> An APK built with those images contains Samsung's proprietary code, so keep
> it for personal use.

## Architecture

### QEMU board: `exynos4412/hw/arm/exynos4412/`

| File | Contents |
|---|---|
| `exynos4412.c` | Exynos4412 SoC: 4× Cortex-A9 (MPIDR cluster 0xA, EL3 on), SCU, PL310 L2, PL390 GIC with the 4412's per-CPU register banking (0x4000 stride), iROM/iRAM, chip ID `0xE4412211`, and the stock QEMU Exynos models (UART, I2C, SDHCI, FIMD, PWM, RTC, PL330, EHCI) rewired to the 4412 interrupt map |
| `exynos4412_devices.c` | 4412-only blocks: 20-group interrupt combiner, MCT with four per-core local timers on PPI 28, CMU (PLL lock and mux/div status), PMU (core power-up, reset, power-off), GPIO with readback and GPX EINT, MIPI-DSI master stub, DesignWare "mshci" stub with an empty slot, TMU, and generic register files |
| `galaxys3.c` | `-M galaxys3` machine: 1 GiB at 0x40000000, machine id 3765 (SMDK4412), eMMC on SDHCI2 with card detect on GPX3(4), and hardware keys on the real GPX lines (Home GPX0.1, Vol+ GPX2.2, Power GPX2.7, Vol− GPX3.3) |
| `usb_touchscreen.c` | `usb-touchscreen`: a USB HID digitizer, so the stock kernel's EHCI + USB HID stack delivers `BTN_TOUCH`/`ABS_X`/`ABS_Y` touch input to Android |
| `../firmware/irom.S` | Boot ROM, assembled into `exynos4412_irom.h` by `scripts/gen-irom.sh`. It acts as the **TrustZone monitor** for the stock kernel's `smc` calls (CPU1BOOT, L2X0 setup, secure SFR read/write) and holds the **secondary-CPU pen** that polls `SYSRAM_NS + 0x1C + 4·cpu` |

All addresses, IRQs and boot ABI details come from Samsung's GT-I9300 kernel
sources (`arch/arm/mach-exynos`, "midas"/"m0").

### Firmware tooling: `scripts/s3-firmware.py`

`prepare <I9300 .tar.md5…>` does the following:
- Verifies the Odin md5.
- Unpacks `boot.img` into `zImage` and `ramdisk.cpio.gz`.
- Converts the sparse images.
- Writes a 16 GiB sparse **GPT eMMC** with the I9300 PIT layout: p3 EFS, p5 BOOT, p8 CACHE, p9 SYSTEM, p10 HIDDEN, p12 USERDATA, …
- Checks the ramdisk's `mount` lines against that layout.
- Applies **emulator fixes** to SYSTEM with `debugfs`, with no root needed (`exynos4412/firmware/s3-fixes.txt`):
  - `egl.cfg` points to Android's software GLES renderer.
  - Mali EGL, the FIMG2D hwcomposer, camera and GPS HALs are disabled.
  - hwui is turned off.
  - The overlay in `exynos4412/firmware/overlay/` is copied in (an IDC file for the USB touchscreen and a keyboard layout that maps Esc to Back and Menu to Menu).

### Android app: `android-app/`

The app runs `libqemu.so -M galaxys3 -smp 4 -m 1G` in a foreground service:
- The stock kernel and ramdisk are passed as `-kernel` and `-initrd`.
- The eMMC image is expanded sparsely on first start.
- Display goes through VNC, which resizes itself to the FIMD framebuffer.
- Touch input goes to `usb-touchscreen`.
- Keys go to `usb-kbd` and the GPX keys.

## Status

| Area | State |
|---|---|
| QEMU board builds (Linux host, QEMU 11.1.3) | ✅ |
| Samsung I9300 3.0 kernel: decompress, clocks (APLL 1.4 GHz), CMA, L2 via SMC, all 4 cores via the TrustZone monitor and pen | ✅ verified with a kernel built from LineageOS `cm-10.1` sources |
| Further boot | ⚠️ That test kernel was built with gcc 9 and corrupts its own memory in core code during `driver_init`, before any Samsung driver runs. This looks like a miscompile of a 2013 kernel, not a board fault, but it needs confirming with the stock `zImage` (Samsung built it with gcc 4.4) |
| eMMC/SDHCI, display (FIMD/s3cfb), USB HID input | Wired up, but not yet exercised by a kernel that gets that far |
| Firmware tool (tar.md5, boot.img, sparse images, GPT, debugfs fixes) | ✅ tested on a synthetic I9300-style package |
| Android app | Updated for the new board, but not built here (no Android SDK/NDK in this environment) |
| Not emulated yet | Melfas touch IC and Cypress touch keys (replaced by USB input), MAX77686/77693 PMIC and fuel gauge (Android may report 0 % battery), WM1811 audio, Mali-400 (software GL), XMM6262 modem, Wi-Fi. There is **no network**, so the old ADB-over-TCP APK installer and the shared-folder browser do not work on this board yet |

## Building

### 1. QEMU with the Galaxy S3 board (desktop)
```bash
git clone --depth 1 --branch v11.1.3 https://github.com/qemu/qemu qemu-11.1.3
./scripts/apply-exynos4412.sh ./qemu-11.1.3
mkdir -p build-linux && cd build-linux
../qemu-11.1.3/configure --target-list=arm-softmmu --enable-fdt=system --enable-slirp
ninja qemu-system-arm
```
(On macOS use `build-mac/` and add `--enable-cocoa`.)

### 2. Convert your firmware and run it
```bash
# needs e2fsprogs (mke2fs, debugfs): apt install e2fsprogs / brew install e2fsprogs
python3 scripts/s3-firmware.py prepare ~/Downloads/I9300XXDLJ4_*.tar.md5 --out images/
scripts/run-galaxys3.sh images/          # HEADLESS=1 for VNC on :5900
```
The kernel console (`ttySAC2`) is printed on stdio. Host keys: Home, F7 for
Power, F9 and F8 for volume, Esc for Back, Menu for Menu. The mouse acts as the
touchscreen.

To debug a kernel that dies before its console is up:
```bash
python3 scripts/s3-debug-boot.py --qemu build-linux/qemu-system-arm \
    --kernel images/zImage --system-map System.map \
    --append "console=ttySAC2,115200 log_buf_len=1M"
```
This dumps every CPU's registers and the kernel log ring buffer from guest RAM.

### 3. Android arm64 binary and APK
```bash
./scripts/fetch-android-deps.sh
./scripts/build-android-deps.sh
./scripts/build-android-qemu.sh      # only the galaxys3 board is enabled
./scripts/build-apk.sh               # packs images/ from step 2
```

### Changing the boot ROM
Edit `exynos4412/firmware/irom.S` and run `scripts/gen-irom.sh`. This needs
`arm-linux-gnueabi-as`.
