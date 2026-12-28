package com.lar.runner.service

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import android.util.Log
import com.lar.runner.MainActivity
import com.lar.runner.runtime.ExecutionMode
import com.lar.runner.runtime.InputMode
import com.lar.runner.runtime.RuntimeLauncher
import com.lar.runner.runtime.StorageShareMode
import com.lar.runner.wayland.WaylandBridge
import java.io.File
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

data class ActiveSessionInfo(
    val id: Long,
    val label: String,
    val command: String,
    val mode: ExecutionMode,
    val inputMode: InputMode,
    val startedAtMs: Long,
    val rootfsPath: String
)

private data class ManagedSession(
    val info: ActiveSessionInfo,
    val process: Process,
    val rootfs: File
)

/**
 * Foreground Service keeping the embedded Wayland compositor, AAudio bridge,
 * and running Linux guest sessions alive, while providing per-session tracking,
 * targeted termination, and automatic idle shutdown so unused processes never linger.
 */
class LinuxSessionService : Service() {
    companion object {
        private const val TAG = "LinuxSessionService"
        private const val CHANNEL_ID = "lar_session_channel"
        private const val NOTIF_ID = 1001

        const val ACTION_LAUNCH = "com.lar.runner.action.LAUNCH"
        const val ACTION_STOP_SESSION = "com.lar.runner.action.STOP_SESSION"
        const val ACTION_STOP_ALL = "com.lar.runner.action.STOP_ALL"
        const val ACTION_PRUNE_ORPHANS = "com.lar.runner.action.PRUNE_ORPHANS"

        const val EXTRA_MODE = "mode"
        const val EXTRA_INPUT_MODE = "input_mode"
        const val EXTRA_STORAGE_MODE = "storage_mode"
        const val EXTRA_TURNIP = "turnip"
        const val EXTRA_ROOTFS = "rootfs"
        const val EXTRA_CMD = "cmd"
        const val EXTRA_LABEL = "label"
        const val EXTRA_WIDTH = "width"
        const val EXTRA_HEIGHT = "height"
        const val EXTRA_SESSION_ID = "session_id"

        private val nextSessionId = AtomicLong(1L)
        private val pendingLaunches = AtomicInteger(0)
        private val sessions = ConcurrentHashMap<Long, ManagedSession>()
        private val listeners = CopyOnWriteArrayList<() -> Unit>()
        // Process-wide single-threaded lifecycle queue so Service destruction never rejects
        // in-flight proc.waitFor() completion callbacks or races STOP_ALL against LAUNCH.
        private val lifecycleExecutor = Executors.newSingleThreadExecutor()

        fun getActiveSessions(): List<ActiveSessionInfo> =
            sessions.values.map { it.info }.sortedBy { it.id }

        fun addSessionListener(listener: () -> Unit) {
            listeners.add(listener)
        }

        fun removeSessionListener(listener: () -> Unit) {
            listeners.remove(listener)
        }

        private fun notifySessionListeners() {
            for (l in listeners) {
                try {
                    l()
                } catch (_: Throwable) {
                }
            }
        }

        fun launchApp(
            context: Context,
            mode: ExecutionMode,
            inputMode: InputMode,
            rootfs: File,
            command: List<String>,
            screenWidth: Int,
            screenHeight: Int,
            label: String? = null,
            storageShare: StorageShareMode = StorageShareMode.READ_ONLY,
            enableTurnip: Boolean = true
        ) {
            val intent = Intent(context, LinuxSessionService::class.java).apply {
                action = ACTION_LAUNCH
                putExtra(EXTRA_MODE, mode.cliValue)
                putExtra(EXTRA_INPUT_MODE, inputMode.cliValue)
                putExtra(EXTRA_STORAGE_MODE, storageShare.cliValue)
                putExtra(EXTRA_TURNIP, enableTurnip)
                putExtra(EXTRA_ROOTFS, rootfs.absolutePath)
                putStringArrayListExtra(EXTRA_CMD, ArrayList(command))
                putExtra(EXTRA_LABEL, label ?: deriveLabel(command))
                putExtra(EXTRA_WIDTH, screenWidth)
                putExtra(EXTRA_HEIGHT, screenHeight)
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                context.startForegroundService(intent)
            } else {
                context.startService(intent)
            }
        }

        fun stopSession(context: Context, sessionId: Long) {
            val intent = Intent(context, LinuxSessionService::class.java).apply {
                action = ACTION_STOP_SESSION
                putExtra(EXTRA_SESSION_ID, sessionId)
            }
            context.startService(intent)
        }

        fun stopAll(context: Context) {
            val intent = Intent(context, LinuxSessionService::class.java).apply {
                action = ACTION_STOP_ALL
            }
            context.startService(intent)
        }

        fun pruneOrphans(context: Context, rootfs: File) {
            val intent = Intent(context, LinuxSessionService::class.java).apply {
                action = ACTION_PRUNE_ORPHANS
                putExtra(EXTRA_ROOTFS, rootfs.absolutePath)
            }
            context.startService(intent)
        }

        private fun deriveLabel(cmd: List<String>): String {
            val first = cmd.firstOrNull { !it.endsWith("/env") && !it.contains("=") } ?: cmd.firstOrNull() ?: "Linux"
            return File(first).name
        }
    }

    private lateinit var launcher: RuntimeLauncher
    private var lastMode: ExecutionMode = ExecutionMode.ROOTLESS
    @Volatile
    private var lastStartId: Int = -1

    override fun onCreate() {
        super.onCreate()
        launcher = RuntimeLauncher(this)
        ensureChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        lastStartId = startId
        when (intent?.action) {
            ACTION_STOP_ALL -> {
                promoteToForeground(lastMode, sessions.size)
                stopAllSessionsAndServers()
                return START_NOT_STICKY
            }
            ACTION_STOP_SESSION -> {
                val sid = intent.getLongExtra(EXTRA_SESSION_ID, -1L)
                if (sid > 0L) {
                    terminateSession(sid)
                }
                return if (sessions.isEmpty()) START_NOT_STICKY else START_STICKY
            }
            ACTION_PRUNE_ORPHANS -> {
                val rootfsPath = intent.getStringExtra(EXTRA_ROOTFS)
                lifecycleExecutor.execute {
                    if (rootfsPath != null) {
                        killRootfsDaemonsIfIdle(File(rootfsPath))
                    }
                    if (sessions.isEmpty()) {
                        WaylandBridge.stop()
                        stopForeground(STOP_FOREGROUND_REMOVE)
                        stopSelf()
                    }
                    notifySessionListeners()
                }
                return if (sessions.isEmpty()) START_NOT_STICKY else START_STICKY
            }
            ACTION_LAUNCH -> {
                val modeStr = intent.getStringExtra(EXTRA_MODE) ?: ExecutionMode.ROOTLESS.cliValue
                val mode = if (modeStr == ExecutionMode.ROOT.cliValue) {
                    ExecutionMode.ROOT
                } else {
                    ExecutionMode.ROOTLESS
                }
                lastMode = mode
                val inputMode = InputMode.fromCli(intent.getStringExtra(EXTRA_INPUT_MODE))
                val storageMode = StorageShareMode.fromCli(intent.getStringExtra(EXTRA_STORAGE_MODE) ?: "ro")
                val enableTurnip = intent.getBooleanExtra(EXTRA_TURNIP, true)
                val rootfsPath = intent.getStringExtra(EXTRA_ROOTFS) ?: return START_NOT_STICKY
                val cmd = intent.getStringArrayListExtra(EXTRA_CMD) ?: return START_NOT_STICKY
                val label = intent.getStringExtra(EXTRA_LABEL) ?: deriveLabel(cmd)
                val width = intent.getIntExtra(EXTRA_WIDTH, 1080)
                val height = intent.getIntExtra(EXTRA_HEIGHT, 2192)
                val rootfs = File(rootfsPath)

                WaylandBridge.nextWindowInputMode = inputMode
                promoteToForeground(mode, sessions.size + 1)

                val sid = nextSessionId.getAndIncrement()
                pendingLaunches.incrementAndGet()
                lifecycleExecutor.execute {
                    try {
                        // If a previous instance of a single-instance app (e.g. Firefox) is still
                        // shutting down in background without a live Wayland window, finish cleaning
                        // it up first so the new launch never hits a stale profile lock.
                        val execBin = cmd.firstOrNull { !it.endsWith("/env") && !it.contains("=") }
                            ?.let { File(it).name.lowercase() }
                        if (execBin != null && execBin != "foot" && execBin != "sh" && execBin != "bash" &&
                            WaylandBridge.findWindowIdForApp(cmd, label) == null
                        ) {
                            val stale = sessions.values.filter { s ->
                                val sBin = s.info.command.split(" ")
                                    .firstOrNull { !it.endsWith("/env") && !it.contains("=") }
                                    ?.let { File(it).name.lowercase() }
                                sBin == execBin
                            }
                            for (old in stale) {
                                sessions.remove(old.info.id)
                                try {
                                    destroyProcessTree(old)
                                } catch (_: Throwable) {
                                }
                            }
                        }

                        val proc = launcher.launchGuiAsync(
                            mode = mode,
                            rootfs = rootfs,
                            guestCommand = cmd,
                            screenWidth = width,
                            screenHeight = height,
                            storageShare = storageMode,
                            enableTurnip = enableTurnip
                        ) { line ->
                            Log.i(TAG, "[s$sid:$label] $line")
                        }
                        val info = ActiveSessionInfo(
                            id = sid,
                            label = label,
                            command = cmd.joinToString(" "),
                            mode = mode,
                            inputMode = inputMode,
                            startedAtMs = System.currentTimeMillis(),
                            rootfsPath = rootfsPath
                        )
                        sessions[sid] = ManagedSession(info, proc, rootfs)
                        pendingLaunches.decrementAndGet()
                        updateNotification(mode, sessions.size)
                        notifySessionListeners()

                        Thread {
                            try {
                                proc.waitFor()
                            } finally {
                                lifecycleExecutor.execute {
                                    sessions.remove(sid)
                                    onSessionListChanged(mode, rootfs)
                                }
                            }
                        }.start()
                    } catch (t: Throwable) {
                        Log.e(TAG, "Failed launching Linux session", t)
                        pendingLaunches.decrementAndGet()
                        sessions.remove(sid)
                        onSessionListChanged(mode, rootfs)
                    }
                }
            }
        }
        return START_STICKY
    }

    private fun terminateSession(sessionId: Long) {
        lifecycleExecutor.execute {
            val session = sessions.remove(sessionId) ?: return@execute
            try {
                destroyProcessTree(session)
            } catch (t: Throwable) {
                Log.w(TAG, "Error stopping session $sessionId: ${t.message}")
            }
            onSessionListChanged(session.info.mode, session.rootfs)
        }
    }

    private fun stopAllSessionsAndServers() {
        lifecycleExecutor.execute {
            val snapshot = ArrayList(sessions.values)
            sessions.clear()
            val touchedRootfs = snapshot.map { it.rootfs }.distinct()
            for (s in snapshot) {
                try {
                    destroyProcessTree(s)
                } catch (_: Throwable) {
                }
            }
            for (rf in touchedRootfs) {
                killRootfsDaemonsIfIdle(rf)
            }
            // Also sweep default rootfs-root in case an orphan daemon survived a previous run.
            killRootfsDaemonsIfIdle(File(filesDir, "rootfs-root"))
            WaylandBridge.stop()
            notifySessionListeners()
            stopForeground(STOP_FOREGROUND_REMOVE)
            stopSelf()
        }
    }

    private fun onSessionListChanged(mode: ExecutionMode, rootfs: File) {
        notifySessionListeners()
        if (sessions.isEmpty() && pendingLaunches.get() == 0) {
            // Auto-reclaim background daemons (e.g. pulseaudio) and shut down Wayland/AAudio
            // once the last Linux app exits and no new launch is pending.
            killRootfsDaemonsIfIdle(rootfs)
            // Re-check after sweep in case the user tapped another app while cleaning up!
            if (sessions.isEmpty() && pendingLaunches.get() == 0) {
                WaylandBridge.stop()
                stopForeground(STOP_FOREGROUND_REMOVE)
                if (lastStartId > 0) {
                    stopSelfResult(lastStartId)
                } else {
                    stopSelf()
                }
            }
        } else {
            updateNotification(mode, sessions.size)
        }
    }

    private fun destroyProcessTree(session: ManagedSession) {
        try {
            session.process.destroy()
            val deadline = System.currentTimeMillis() + 500L
            while (session.process.isAlive && System.currentTimeMillis() < deadline) {
                Thread.sleep(25)
            }
            if (session.process.isAlive) {
                session.process.destroyForcibly()
            }
        } catch (_: Throwable) {
        }
        // In Root Mode, `su` spawns a root-owned `libcore_runtime.so` child that Android's
        // app UID cannot signal directly via Process.destroy(); send SIGTERM via su so
        // core-runtime forwards it to the guest's process group and cleanly unmounts.
        if (session.info.mode == ExecutionMode.ROOT) {
            val su = launcher.findSuBinary()?.absolutePath ?: return
            val targetName = session.rootfs.name
            if (!targetName.startsWith("rootfs-")) return
            val cmdToken = session.info.command.split(" ").firstOrNull()?.let { File(it).name } ?: return
            if (cmdToken.matches(Regex("[A-Za-z0-9._-]+"))) {
                // Single-process `ls -ld /proc/[0-9]*/root` finds matching chroot PIDs in ~30ms
                // instead of forking `readlink` 1,000+ times across all Android host processes.
                val safeScript = "pids=\$(ls -ld /proc/[0-9]*/root 2>/dev/null | " +
                    "grep '/$targetName\$' | sed -E 's|.*/proc/([0-9]+)/root.*|\\1|'); " +
                    "for pid in \$pids; do " +
                    "c=\$(tr '\\0' ' ' < \"/proc/\$pid/cmdline\" 2>/dev/null); " +
                    "case \"\$c\" in *'$cmdToken'*) kill -TERM \"\$pid\" 2>/dev/null ;; esac; " +
                    "done"
                try {
                    ProcessBuilder(su, "-c", safeScript).start().waitFor(2000L, java.util.concurrent.TimeUnit.MILLISECONDS)
                } catch (_: Throwable) {
                }
            }
        }
    }

    /**
     * Sweeps any lingering guest processes whose `/proc/<pid>/root` points into `rootfs`
     * (OneOS-style rootfs isolation check, touching ZERO host Android processes).
     * Uses a single `ls -ld /proc/<pid>/root` pass (~30ms) and skips sleep if already clean.
     */
    private fun killRootfsDaemonsIfIdle(rootfs: File) {
        if (sessions.values.any { it.rootfs == rootfs } || pendingLaunches.get() > 0) return
        RuntimeLauncher.stopRootlessPulseAudio()
        if (sessions.isEmpty() && pendingLaunches.get() == 0) {
            RuntimeLauncher.stopVirglServer(File(filesDir, "run"))
        }
        val su = launcher.findSuBinary()?.absolutePath
        val targetName = rootfs.name
        if (su != null && targetName == "rootfs-root") {
            val sweep = "pids=\$(ls -ld /proc/[0-9]*/root 2>/dev/null | " +
                "grep '/$targetName\$' | sed -E 's|.*/proc/([0-9]+)/root.*|\\1|'); " +
                "[ -z \"\$pids\" ] && exit 0; " +
                "for pid in \$pids; do kill -TERM \"\$pid\" 2>/dev/null; done; " +
                "sleep 0.15; " +
                "pids2=\$(ls -ld /proc/[0-9]*/root 2>/dev/null | " +
                "grep '/$targetName\$' | sed -E 's|.*/proc/([0-9]+)/root.*|\\1|'); " +
                "for pid in \$pids2; do kill -KILL \"\$pid\" 2>/dev/null; done"
            try {
                ProcessBuilder(su, "-c", sweep).start().waitFor(2000L, java.util.concurrent.TimeUnit.MILLISECONDS)
            } catch (_: Throwable) {
            }
        }
        File(filesDir, "run/pulse-native").delete()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    private fun promoteToForeground(mode: ExecutionMode, activeCount: Int) {
        val notif = buildNotification(mode, activeCount)
        if (Build.VERSION.SDK_INT >= 34) {
            startForeground(NOTIF_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE)
        } else {
            startForeground(NOTIF_ID, notif)
        }
    }

    private fun updateNotification(mode: ExecutionMode, activeCount: Int) {
        val nm = getSystemService(NotificationManager::class.java)
        nm.notify(NOTIF_ID, buildNotification(mode, activeCount))
    }

    private fun buildNotification(mode: ExecutionMode, activeCount: Int): Notification {
        val openIntent = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        val stopIntent = PendingIntent.getService(
            this,
            1,
            Intent(this, LinuxSessionService::class.java).apply { action = ACTION_STOP_ALL },
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )

        return Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("Linux Runner (${mode.cliValue})")
            .setContentText("Wayland + AAudio active · $activeCount running app(s)")
            .setSmallIcon(android.R.drawable.sym_def_app_icon)
            .setOngoing(true)
            .setContentIntent(openIntent)
            .addAction(
                Notification.Action.Builder(
                    null,
                    "Stop All",
                    stopIntent
                ).build()
            )
            .build()
    }

    private fun ensureChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val nm = getSystemService(NotificationManager::class.java)
            val ch = NotificationChannel(
                CHANNEL_ID,
                "Linux Runtime Sessions",
                NotificationManager.IMPORTANCE_LOW
            ).apply {
                description = "Keeps Wayland compositor and Linux apps alive while in use"
            }
            nm.createNotificationChannel(ch)
        }
    }
}
