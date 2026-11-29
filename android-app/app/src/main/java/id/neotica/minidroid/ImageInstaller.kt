package id.neotica.minidroid

import android.content.Context
import java.io.File
import java.io.RandomAccessFile
import java.util.zip.GZIPInputStream

/**
 * Galaxy S3 (GT-I9300) firmware images for the QEMU `-M galaxys3` board.
 *
 * The images are produced from the user's own stock firmware by
 * scripts/s3-firmware.py and packed into the APK by scripts/build-apk.sh:
 *   images/zImage            stock kernel from boot.img
 *   images/ramdisk.cpio.z    patched ramdisk (gzip; .z so AAPT2 keeps it as is)
 *   images/cmdline           kernel command line
 *   images/emmc.img.z        gzip of the sparse 16 GiB GPT eMMC image
 *
 * emmc.img is expanded as a *sparse* file (runs of zeroes are skipped with
 * seek), so it only occupies the space of the real partition contents.
 */
object ImageInstaller {
    private const val ASSET_DIR = "images"
    private const val KEYMAP_DIR = "keymaps"
    private const val PREFS = "minidroid_prefs"
    private const val KEY_SDCARD_MB = "sdcard_size_mb"

    // Bump whenever the packed firmware changes (v4 = Galaxy S3 stock 4.1)
    private const val ROM_VERSION = 6

    fun imagesDir(context: Context): File = File(context.filesDir, "images").apply { mkdirs() }
    fun keymapsDir(context: Context): File = File(context.filesDir, "keymaps").apply { mkdirs() }
    private fun romVersionFile(context: Context) = File(imagesDir(context), ".rom_version")

    fun getConfiguredSdCardMb(context: Context): Int {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .getInt(KEY_SDCARD_MB, Fat32Formatter.DEFAULT_SIZE_MB)
            .coerceIn(256, 2048)
    }

    fun getCurrentSdCardSizeMb(context: Context): Int {
        val sd = sdcardFile(context)
        if (sd.exists() && sd.length() > 0L) {
            return ((sd.length() + (512L * 1024L)) / (1024L * 1024L)).toInt().coerceAtLeast(1)
        }
        return getConfiguredSdCardMb(context)
    }

    fun recreateSdCard(context: Context, sizeMb: Int) {
        val clamped = sizeMb.coerceIn(256, 2048)
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putInt(KEY_SDCARD_MB, clamped)
            .apply()
        Fat32Formatter.createFat32Image(sdcardFile(context), clamped)
    }

    fun defaultSharedDir(context: Context): File {
        val base = context.getExternalFilesDir(null) ?: context.filesDir
        return File(base, "Shared").apply { mkdirs() }
    }

    fun kernelFile(context: Context) = File(imagesDir(context), "zImage")
    fun ramdiskFile(context: Context) = File(imagesDir(context), "ramdisk.cpio.gz")
    fun cmdlineFile(context: Context) = File(imagesDir(context), "cmdline")
    fun emmcFile(context: Context) = File(imagesDir(context), "emmc.img")
    fun sdcardFile(context: Context) = File(imagesDir(context), "sdcard.img")
    fun enUsKeymapFile(context: Context) = File(keymapsDir(context), "en-us")
    fun bootLogFile(context: Context) = File(context.filesDir, "boot.log")

    fun kernelCmdline(context: Context): String {
        val f = cmdlineFile(context)
        return if (f.exists()) f.readText().trim() else "console=ttySAC2,115200 lcdtype=8 vmalloc=144m"
    }

    fun ensureImagesExtracted(context: Context, onProgress: (String) -> Unit) {
        imagesDir(context)
        keymapsDir(context)

        val storedRomVersion = try {
            romVersionFile(context).takeIf { it.exists() }?.readText()?.trim()?.toIntOrNull() ?: 0
        } catch (_: Exception) {
            0
        }
        if (storedRomVersion < ROM_VERSION) {
            // Older Android 1.6 images or a different firmware: start clean
            imagesDir(context).listFiles()?.forEach { if (it.name != "sdcard.img") it.delete() }
        }

        copyAssetIfMissing(context, "$KEYMAP_DIR/en-us", enUsKeymapFile(context)) {
            onProgress("Extracting QEMU keymap...")
        }
        copyAssetIfMissing(context, "$ASSET_DIR/zImage", kernelFile(context)) {
            onProgress("Extracting Galaxy S3 kernel...")
        }
        // Packed as .z: AAPT2 strips (and decompresses) a .gz suffix
        copyAssetIfMissing(context, "$ASSET_DIR/ramdisk.cpio.z", ramdiskFile(context)) {
            onProgress("Extracting ramdisk...")
        }
        copyAssetIfMissing(context, "$ASSET_DIR/cmdline", cmdlineFile(context)) {}
        sparseGunzipAssetIfMissing(context, "$ASSET_DIR/emmc.img.z", emmcFile(context)) {
            onProgress("Expanding 16 GB eMMC (stock firmware partitions)...")
        }
        try {
            romVersionFile(context).writeText(ROM_VERSION.toString())
        } catch (_: Exception) {
        }
        defaultSharedDir(context)
    }

    /** Factory reset: re-expand the pristine eMMC image (wipes /data). */
    fun resetUserdata(context: Context) {
        emmcFile(context).delete()
        sparseGunzipAssetIfMissing(context, "$ASSET_DIR/emmc.img.z", emmcFile(context)) {}
    }

    private fun copyAssetIfMissing(
        context: Context,
        assetPath: String,
        target: File,
        onStart: () -> Unit
    ) {
        if (target.exists() && target.length() > 0) return
        onStart()
        val tmp = File(target.parentFile, "${target.name}.tmp")
        context.assets.open(assetPath).use { input ->
            tmp.outputStream().use { output -> input.copyTo(output, bufferSize = 64 * 1024) }
        }
        if (!tmp.renameTo(target)) {
            tmp.copyTo(target, overwrite = true)
            tmp.delete()
        }
    }

    private fun sparseGunzipAssetIfMissing(
        context: Context,
        assetPath: String,
        target: File,
        onStart: () -> Unit
    ) {
        if (target.exists() && target.length() > 0) return
        onStart()
        val tmp = File(target.parentFile, "${target.name}.tmp")
        tmp.delete()
        val block = ByteArray(64 * 1024)
        GZIPInputStream(context.assets.open(assetPath), 256 * 1024).use { input ->
            RandomAccessFile(tmp, "rw").use { out ->
                var pos = 0L
                while (true) {
                    var n = 0
                    while (n < block.size) {
                        val r = input.read(block, n, block.size - n)
                        if (r < 0) break
                        n += r
                    }
                    if (n == 0) break
                    if (isZero(block, n)) {
                        pos += n            // leave a hole
                    } else {
                        out.seek(pos)
                        out.write(block, 0, n)
                        pos += n
                    }
                    if (n < block.size) break
                }
                out.setLength(pos)
            }
        }
        if (!tmp.renameTo(target)) {
            tmp.copyTo(target, overwrite = true)
            tmp.delete()
        }
    }

    private fun isZero(buf: ByteArray, len: Int): Boolean {
        for (i in 0 until len) if (buf[i].toInt() != 0) return false
        return true
    }
}
