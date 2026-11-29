package id.neotica.minidroid

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.net.ConnectivityManager
import android.net.LinkProperties
import android.net.Network
import android.os.Build
import android.os.IBinder
import java.io.File
import java.net.Inet4Address
import kotlin.concurrent.thread

class EmulatorService : Service() {

    /**
     * One emulated CPU per fast host core (2..4).  Each guest CPU is a host
     * thread running flat out under TCG; on big.LITTLE phones such as the
     * Helio G99 (2x Cortex-A76 + 6x A55) the extra threads would land on
     * the slow cores, so the guest gets as many CPUs as there are big cores.
     */
    private fun guestCpuCount(): Int {
        val n = Runtime.getRuntime().availableProcessors()
        fun readNum(path: String): Long? =
            try { File(path).readText().trim().toLong() } catch (_: Exception) { null }
        var perCore = (0 until n).map { readNum("/sys/devices/system/cpu/cpu$it/cpu_capacity") }
        if (perCore.any { it == null }) {
            perCore = (0 until n).map { readNum("/sys/devices/system/cpu/cpu$it/cpufreq/cpuinfo_max_freq") }
        }
        val known = perCore.filterNotNull()
        val big = if (known.size == n && n > 0) {
            val top = known.max()
            known.count { it * 10 >= top * 8 }     // within 80 % of the fastest core
        } else {
            n
        }
        return big.coerceIn(2, 4).coerceAtMost(maxOf(n, 1))
    }

    companion object {
        const val VNC_PORT = 5901
        const val ADB_PORT = 15555
        const val QEMUD_PORT = 15556
        const val MODEM_PORT = QEMUD_PORT
        const val AUDIO_PORT = 15558

        const val ACTION_START = "id.neotica.minidroid.START"
        const val ACTION_STOP = "id.neotica.minidroid.STOP"
        const val ACTION_RESTART = "id.neotica.minidroid.RESTART"

        private const val CHANNEL_ID = "minidroid_vm"
        private const val NOTIF_ID = 1001

        @Volatile
        var currentState: String = "Stopped"
            private set

        @Volatile
        var isRunning: Boolean = false
            private set

        @Volatile
        var lastError: String? = null
            private set

        private val listeners = mutableSetOf<(String, Boolean) -> Unit>()

        fun addStateListener(listener: (String, Boolean) -> Unit) {
            synchronized(listeners) {
                listeners.add(listener)
            }
            listener(currentState, isRunning)
        }

        fun removeStateListener(listener: (String, Boolean) -> Unit) {
            synchronized(listeners) {
                listeners.remove(listener)
            }
        }

        private fun updateState(state: String, running: Boolean, error: String? = null) {
            currentState = state
            isRunning = running
            if (error != null) lastError = error
            val copy = synchronized(listeners) { listeners.toList() }
            copy.forEach { it(state, running) }
        }

        fun startVm(context: Context) {
            val intent = Intent(context, EmulatorService::class.java).setAction(ACTION_START)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                context.startForegroundService(intent)
            } else {
                context.startService(intent)
            }
        }

        fun restartVm(context: Context) {
            val intent = Intent(context, EmulatorService::class.java).setAction(ACTION_RESTART)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                context.startForegroundService(intent)
            } else {
                context.startService(intent)
            }
        }

        fun stopVm(context: Context) {
            val intent = Intent(context, EmulatorService::class.java).setAction(ACTION_STOP)
            context.startService(intent)
        }
    }

    private var qemuProcess: Process? = null
    private var httpServer: SharedHttpServer? = null
    private var qemudServer: QemudServer? = null
    private var audioServer: AudioPlaybackServer? = null
    private var networkCallback: ConnectivityManager.NetworkCallback? = null
    private val procLock = Any()

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        ensureNotificationChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_STOP -> {
                stopQemuProcess()
                stopForeground(STOP_FOREGROUND_REMOVE)
                stopSelf()
                return START_NOT_STICKY
            }
            ACTION_RESTART -> {
                beginForeground("Restarting Galaxy S3 (Android 4.1)...")
                thread(name = "MiniDroidRestart") {
                    stopQemuProcess()
                    launchQemu()
                }
            }
            else -> {
                beginForeground("Starting Galaxy S3 (Android 4.1)...")
                synchronized(procLock) {
                    if (qemuProcess?.isAlive == true) {
                        return START_STICKY
                    }
                }
                thread(name = "MiniDroidLaunch") {
                    launchQemu()
                }
            }
        }
        return START_STICKY
    }

    override fun onDestroy() {
        stopQemuProcess()
        super.onDestroy()
    }

    private fun launchQemu() {
        try {
            lastError = null
            updateState("Preparing Galaxy S3 (Android 4.1) images...", false)
            ImageInstaller.ensureImagesExtracted(this) { msg ->
                updateState(msg, false)
            }

            val qemuBin = File(applicationInfo.nativeLibraryDir, "libqemu.so")
            if (!qemuBin.exists()) {
                val err = "Missing libqemu.so in ${applicationInfo.nativeLibraryDir}"
                updateState("Error: $err", false, err)
                return
            }

            val bootLog = ImageInstaller.bootLogFile(this)
            bootLog.delete()

            // Host DNS servers for slirp (guest uses 10.0.2.3 via minidroid-netd)
            val resolvFile = File(filesDir, "resolv.conf")
            writeHostResolvConf(resolvFile, null)
            registerHostDnsSync(resolvFile)

            // Galaxy S3 GT-I9300 on the Exynos4412 board: stock kernel + ramdisk,
            // eMMC on SDHCI2, console on UART2 (ttySAC2), touch + keyboard on USB,
            // IP networking over usb-netserial (SLIP -> slirp), USB audio card.
            val cpus = guestCpuCount()
            val cmd = listOf(
                qemuBin.absolutePath,
                "-L", filesDir.absolutePath,
                "-M", "galaxys3",
                "-m", "1G",
                "-smp", cpus.toString(),
                "-kernel", ImageInstaller.kernelFile(this).absolutePath,
                "-initrd", ImageInstaller.ramdiskFile(this).absolutePath,
                "-append", ImageInstaller.kernelCmdline(this),
                "-drive", "if=sd,index=0,format=raw,file=${ImageInstaller.emmcFile(this).absolutePath}",
                "-device", "usb-touchscreen",
                "-device", "usb-kbd",
                // Always-on management link (adb) and the emulated Wi-Fi
                // adapter (Android: Wi-Fi > "MiniDroid"), see run-galaxys3.sh
                "-netdev", "user,id=mgmt,net=10.0.3.0/24,hostfwd=tcp:127.0.0.1:$ADB_PORT-10.0.3.15:5555",
                "-device", "usb-netserial,netdev=mgmt,serial=mgmt",
                "-netdev", "user,id=wlan",
                "-device", "usb-netserial,netdev=wlan,serial=wlan,ethernet=on",
                "-audiodev", "none,id=snd0",
                "-device", "usb-audio,audiodev=snd0",
                "-serial", "null",
                "-serial", "null",
                "-serial", "file:${bootLog.absolutePath}",
                "-vnc", "127.0.0.1:1",
                "-display", "none"
            )

            val pb = ProcessBuilder(cmd)
            pb.directory(filesDir)
            pb.environment()["TMPDIR"] = cacheDir.absolutePath
            pb.environment()["SLIRP_RESOLV_CONF"] = resolvFile.absolutePath
            pb.redirectErrorStream(true)

            if (httpServer == null) {
                httpServer = SharedHttpServer(applicationContext).apply { start() }
            }

            updateState("Booting Galaxy S3 (Android 4.1)...", true)
            val proc = pb.start()
            synchronized(procLock) {
                qemuProcess = proc
            }

            // Capture QEMU stderr/stdout into a log file for easy debugging
            val qemuLog = File(filesDir, "qemu.log")
            val logThread = thread(name = "QemuLogReader", isDaemon = true) {
                try {
                    proc.inputStream.use { input ->
                        qemuLog.outputStream().use { out ->
                            input.copyTo(out)
                        }
                    }
                } catch (_: Exception) {
                }
            }

            val exitCode = proc.waitFor()
            try {
                logThread.join(1000)
            } catch (_: InterruptedException) {
            }
            synchronized(procLock) {
                if (qemuProcess === proc) {
                    qemuProcess = null
                }
            }
            if (isRunning) {
                val errTail = try {
                    qemuLog.takeIf { it.exists() }?.readText()?.takeLast(300) ?: ""
                } catch (_: Exception) {
                    ""
                }
                val msg = if (exitCode == 0) "Stopped" else "QEMU exited ($exitCode): $errTail"
                updateState(msg, false, if (exitCode != 0) msg else null)
            }
        } catch (e: Exception) {
            val msg = "Launch failed: ${e.message}"
            updateState(msg, false, msg)
        }
    }

    private fun stopQemuProcess() {
        unregisterHostDnsSync()
        audioServer?.stop()
        audioServer = null
        qemudServer?.stop()
        qemudServer = null
        httpServer?.stop()
        httpServer = null
        synchronized(procLock) {
            val p = qemuProcess
            qemuProcess = null
            if (p != null) {
                try {
                    p.destroy()
                    if (!p.waitFor(1500, java.util.concurrent.TimeUnit.MILLISECONDS)) {
                        p.destroyForcibly()
                    }
                } catch (_: Exception) {
                }
            }
        }
        updateState("Stopped", false)
    }

    private fun writeHostResolvConf(resolvFile: File, linkProps: LinkProperties?) {
        try {
            val cm = getSystemService(ConnectivityManager::class.java)
            val props = linkProps ?: cm?.activeNetwork?.let { cm.getLinkProperties(it) }
            val ipv4Dns = props?.dnsServers
                ?.filterIsInstance<Inet4Address>()
                ?.mapNotNull { it.hostAddress }
                ?.filter { it.isNotBlank() && !it.startsWith("127.") }
                ?: emptyList()

            val servers = LinkedHashSet<String>()
            servers.addAll(ipv4Dns)
            // Always keep public fallbacks in case the host network is IPv6-only or offline at boot
            servers.add("8.8.8.8")
            servers.add("1.1.1.1")

            val content = servers.joinToString(separator = "\n", postfix = "\n") { "nameserver $it" }
            val tmp = File(resolvFile.parentFile, "${resolvFile.name}.tmp")
            tmp.writeText(content)
            if (!tmp.renameTo(resolvFile)) {
                resolvFile.writeText(content)
                tmp.delete()
            }
        } catch (_: Exception) {
        }
    }

    private fun registerHostDnsSync(resolvFile: File) {
        unregisterHostDnsSync()
        try {
            val cm = getSystemService(ConnectivityManager::class.java) ?: return
            val cb = object : ConnectivityManager.NetworkCallback() {
                override fun onAvailable(network: Network) {
                    writeHostResolvConf(resolvFile, cm.getLinkProperties(network))
                }

                override fun onLinkPropertiesChanged(network: Network, linkProperties: LinkProperties) {
                    writeHostResolvConf(resolvFile, linkProperties)
                }
            }
            cm.registerDefaultNetworkCallback(cb)
            networkCallback = cb
        } catch (_: Exception) {
        }
    }

    private fun unregisterHostDnsSync() {
        val cb = networkCallback ?: return
        networkCallback = null
        try {
            val cm = getSystemService(ConnectivityManager::class.java)
            cm?.unregisterNetworkCallback(cb)
        } catch (_: Exception) {
        }
    }

    private fun ensureNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val nm = getSystemService(NotificationManager::class.java)
            val ch = NotificationChannel(
                CHANNEL_ID,
                "MiniDroid Emulator",
                NotificationManager.IMPORTANCE_LOW
            )
            nm.createNotificationChannel(ch)
        }
    }

    private fun beginForeground(text: String) {
        val notif = buildNotification(text)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            startForeground(NOTIF_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE)
        } else {
            startForeground(NOTIF_ID, notif)
        }
    }

    private fun buildNotification(text: String): Notification {
        val openIntent = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        val builder = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            Notification.Builder(this, CHANNEL_ID)
        } else {
            @Suppress("DEPRECATION")
            Notification.Builder(this)
        }
        return builder
            .setContentTitle("MiniDroid (Galaxy S3 (Android 4.1))")
            .setContentText(text)
            .setSmallIcon(R.drawable.ic_launcher)
            .setContentIntent(openIntent)
            .setOngoing(true)
            .build()
    }
}
