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
| `exynos4412_devices.c` | 4412-only blocks: 20-group interrupt combiner, MCT with four per-core local timers on PPI 28, CMU (PLL lock and mux/div status), PMU (core power-up, reset, power-off), GPIO with readback, GPX EINT and up to two bit-banged I2C buses per block (i2c-gpio 8, 14, 17), MIPI-DSI master stub, DesignWare "mshci" stub with an empty slot, TMU, ADC, HDMI PHY I2C stub, and generic register files |
| `galaxys3.c` | `-M galaxys3` machine: 1 GiB at 0x40000000, machine id 3765 (SMDK4412), eMMC on SDHCI2 with card detect on GPX3(4), and hardware keys on the real GPX lines (Home GPX0.1, Vol+ GPX2.2, Power GPX2.7, Vol− GPX3.3) |
| `usb_touchscreen.c` | `usb-touchscreen`: a USB HID digitizer, so the stock kernel's EHCI + USB HID stack delivers `BTN_TOUCH`/`ABS_X`/`ABS_Y` touch input to Android |
| `usb_netserial.c` | `usb-netserial`: a PL2303 USB-serial adapter carrying SLIP to a QEMU netdev; the guest's `minidroid-netd` bridges it to `tun0` (10.0.2.15) |
| `s3_power.c` | I2C chips the kernel probes: MAX77686 PMIC + RTC, MAX77693 MFD (charger, MUIC, haptic), MAX17047 fuel gauge (QOM property `soc`), and the Cypress touch-key controller (reports current firmware, so the driver skips its 10-minute ISSP re-flash) |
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
  - `egl.cfg` selects the `minidroid` GL driver (see *Graphics*), or Android's software GLES 1.x renderer with hwui off if `scripts/build-gles.sh` has not been run.
  - Mali EGL, the FIMG2D hwcomposer, camera and GPS HALs are disabled.
  - The overlay in `exynos4412/firmware/overlay/` is copied in (GL libraries, an IDC file for the USB touchscreen, a keyboard layout that maps Esc to Back and Menu to Menu, `minidroid-netd`).
- Patches the ramdisk: adds `init.minidroid.rc` (network helper, DNS, ADB over TCP, root console on ttySAC2, all four cores kept online) and disables the modem, GPS and MobiCore daemons.
- Creates EFS with `FactoryApp/factorymode` and `keystr` set to `ON` (immutable), so the factory hardware-info overlay stays off.

### Graphics: `exynos4412/gles/`

The S3's Mali-400 is not emulated; OpenGL ES runs in the guest, in software:
- **SwiftShader** (revision `77edad29`, the last with its GLES front end) provides EGL 1.4, GLES 1.1 and **GLES 2.0**, JIT-compiled for ARMv7 NEON by Subzero. `swiftshader-armv7-android16.patch` makes it work on a Cortex-A9 (no hardware divide), and `compat/` maps its newer Android APIs onto Jelly Bean's.
- **`shim/`** is the `minidroid` driver that `egl.cfg` names. Android 4.1 loads one GL driver for every process, so this library's exports are trampolines bound per process: SurfaceFlinger and the boot animation use Android's pixelflinger (`libGLES_android`, much faster at composition), everything else uses SwiftShader. Set the property `debug.minidroid.gl` to `android` or `swiftshader` to force one backend.

Apps therefore get hardware-accelerated drawing through hwui (GLES 2.0), and GLES 2.0 games and TouchWiz effects work, rendered by the emulated CPUs. There is no host GPU acceleration.

### Wi-Fi and sound: `exynos4412/guest/`

The S3's Broadcom Wi-Fi chip is not emulated; Android sees a working Wi-Fi
adapter anyway:
- QEMU has two `usb-netserial` links.  `serial=mgmt` is an always-on
  point-to-point link (`tun0`, 10.0.3.15, no default route) for adb and the
  app; `serial=wlan,ethernet=on` carries whole Ethernet frames to a TAP
  interface, `wlan0`, created by `minidroid-netd`.
- `minidroid-wifid` replaces `wpa_supplicant` and `p2p_supplicant` (same init
  services): it speaks the supplicant control protocol and reports one open
  network, **MiniDroid**.  Connecting is immediate; Android then runs its own
  DHCP client on `wlan0` and gets 10.0.2.15, gateway 10.0.2.2 and DNS
  10.0.2.3 from QEMU.
- The ramdisk's `dhd.ko` is patched so that its init/exit return 0, which
  lets Samsung's Wi-Fi HAL "load the driver" with no chip present.

Sound: `audio_hw.c` replaces Samsung's primary audio HAL (written for the
WM1811 codec) and plays 48 kHz stereo on QEMU's `usb-audio` card, which QEMU
sends to the host's audio (`-audiodev pa|pipewire|alsa|...`).

### Firmware profiles

`s3-firmware.py prepare` builds the **full** firmware by default: boot
animation, setup wizard, every app.  `--lite` is meant for slow hosts
(phones): no boot animation, and on the first boot the setup wizard is
skipped, the apps in `minidroid-disable.txt` are turned off and UI
animations are halved.  The app's controls menu can turn those apps back on.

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
| Stock I9300UBELL6 (Android 4.1.2, kernel 3.0.31) boots to the TouchWiz lock screen and home screen | ✅ about 3½ minutes to `sys.boot_completed` on a 4-core host |
| Display (FIMD/s3cfb), USB touchscreen and keyboard, GPX hardware keys | ✅ |
| OpenGL ES 2.0 in apps (hwui, wallpaper), GLES 1.x composition | ✅ software rendering, see *Graphics* |
| Wi-Fi: Settings > Wi-Fi > "MiniDroid" (open network) gives internet through QEMU user networking; works in the setup wizard | ✅ see *Wi-Fi* |
| Sound: Android audio plays on the host (PulseAudio / PipeWire / ALSA) | ✅ output only, the microphone records silence |
| ADB over an always-on management link (`adb connect 127.0.0.1:15555`), also with Wi-Fi off | ✅ |
| Battery (MAX17047/MAX77693), RTC, temperature ADC | ✅ reported as 100 %, 4.2 V, 25 °C |
| Desktop AppImage (x86-64 Linux) with window, sound and Wi-Fi | ✅ see *Building*, step 5 |
| Speed | ⚠️ Everything, GL included, runs on emulated Cortex-A9s. The first minutes after boot are slow, and Android may kill a background app or two for not responding |
| Not emulated | Mali-400 (software GL instead), Melfas touch IC (USB touch instead), WM1811 codec (USB audio instead), BCM4334 Wi-Fi chip (see *Wi-Fi*), XMM6262 modem, Bluetooth, NFC, camera, GPS |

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

### 2. Guest OpenGL ES driver (optional, recommended)
```bash
# needs git, cmake, ninja and Android NDK r23c (the last NDK with API 16)
GLES_NDK=~/android-ndk-r23c scripts/build-gles.sh
```
This fetches SwiftShader and the Jelly Bean headers into `build-gles/` and
puts the libraries into `exynos4412/firmware/overlay/system/lib/egl/`. Skip it
and the image falls back to software GLES 1.x with hwui off.

### 3. Convert your firmware and run it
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

### 4. Android arm64 binary and APK
Prepare the images with `--lite` for phones.
```bash
./scripts/fetch-android-deps.sh
./scripts/build-android-deps.sh
./scripts/build-android-qemu.sh      # only the galaxys3 board is enabled
./scripts/build-apk.sh               # packs images/ from step 2
```

### 5. Desktop AppImage (x86-64 Linux)
```bash
# QEMU with a GTK window and audio back-ends (Debian/Ubuntu packages:
# libgtk-3-dev libsdl2-dev libpulse-dev libpipewire-0.3-dev libasound2-dev libslirp-dev)
mkdir -p build-appimage && cd build-appimage
../qemu-11.1.3/configure --target-list=arm-softmmu --prefix=/usr --enable-gtk \
    --enable-sdl --enable-pa --enable-pipewire --enable-alsa \
    --audio-drv-list=pa,pipewire,alsa,sdl --enable-slirp --disable-docs \
    --disable-tools --disable-opengl --disable-qom-cast-debug
ninja qemu-system-arm && cd ..
python3 scripts/s3-firmware.py prepare <I9300 .tar.md5> --out images-full/
scripts/build-appimage.sh images-full/        # -> MiniDroid-GalaxyS3-x86_64.AppImage
```
Run the AppImage; the first run copies the phone's images to
`~/.local/share/minidroid-s3` (`--reset` starts over, `--help` lists the
options and keys).  View > Zoom To Fit scales the window.  The AppImage
contains your firmware: keep it for personal use.

### Changing the boot ROM
Edit `exynos4412/firmware/irom.S` and run `scripts/gen-irom.sh`. This needs
`arm-linux-gnueabi-as`.
