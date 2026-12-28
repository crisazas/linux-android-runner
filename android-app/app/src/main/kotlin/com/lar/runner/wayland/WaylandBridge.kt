package com.lar.runner.wayland

import android.app.Activity
import android.app.ActivityManager
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.hardware.display.DisplayManager
import android.net.Uri
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.view.Display
import android.view.Surface
import com.lar.runner.WaylandWindowActivity
import com.lar.runner.runtime.InputMode
import java.io.File
import java.lang.ref.WeakReference
import java.nio.ByteBuffer
import java.util.concurrent.ConcurrentHashMap

object WaylandBridge {
    private const val TAG = "WaylandBridge"

    const val TOUCH_DOWN = 0
    const val TOUCH_UP = 1
    const val TOUCH_MOVE = 2
    const val TOUCH_CANCEL = 3

    const val POINTER_MOVE = 0
    const val POINTER_BUTTON_DOWN = 1
    const val POINTER_BUTTON_UP = 2
    const val POINTER_SCROLL = 3

    const val BTN_LEFT = 0x110
    const val BTN_RIGHT = 0x111
    const val BTN_MIDDLE = 0x112

    @Volatile
    var nextWindowInputMode: InputMode = InputMode.TOUCH

    init {
        System.loadLibrary("wayland_bridge")
    }

    interface WindowActivityCallbacks {
        fun onTitleChanged(title: String)
        fun onWindowMinimized() {}
        fun onWindowClosed()
        fun onCursorChanged(bitmap: Bitmap?, hotspotX: Int, hotspotY: Int) {}
    }

    private val mainHandler = Handler(Looper.getMainLooper())
    private val activeActivities = ConcurrentHashMap<Long, WindowActivityCallbacks>()
    private val windowTitles = ConcurrentHashMap<Long, String>()
    private val windowAppIds = ConcurrentHashMap<Long, String>()

    @Volatile
    private var appContext: Context? = null

    @Volatile
    private var foregroundActivityRef: WeakReference<Activity>? = null

    fun setForegroundActivity(activity: Activity?) {
        foregroundActivityRef = activity?.let { WeakReference(it) }
    }

    fun clearForegroundActivity(activity: Activity) {
        if (foregroundActivityRef?.get() === activity) {
            foregroundActivityRef = null
        }
    }

    @Volatile
    var isRunning: Boolean = false
        private set

    @Volatile
    var socketFile: File? = null
        private set

    @Volatile
    var displayRefreshRateHz: Float = 60f
        private set

    /**
     * Probe the highest supported panel refresh rate (e.g. 60, 90, 120, or 144 Hz)
     * at the display's current physical resolution so Wayland `wl_output.mode`,
     * `Surface.setFrameRate`, and VSync pacing adapt automatically to any device.
     */
    fun detectMaxRefreshRateHz(context: Context): Float {
        return try {
            val dm = context.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
            val display = dm?.getDisplay(Display.DEFAULT_DISPLAY) ?: return 60f
            val active = display.mode
            val best = display.supportedModes
                .filter { it.physicalWidth == active.physicalWidth && it.physicalHeight == active.physicalHeight }
                .maxOfOrNull { it.refreshRate }
                ?: display.refreshRate
            best.coerceIn(30f, 240f)
        } catch (_: Throwable) {
            60f
        }
    }

    fun ensureStarted(context: Context, width: Int, height: Int): File {
        val ctx = context.applicationContext
        appContext = ctx
        val runDir = File(ctx.filesDir, "run").apply { mkdirs() }
        val sock = File(runDir, "wayland-0")
        if (isRunning && socketFile == sock) {
            return sock
        }
        val refreshHz = detectMaxRefreshRateHz(ctx)
        displayRefreshRateHz = refreshHz
        val refreshMhz = (refreshHz * 1000f).toInt().coerceIn(30_000, 240_000)

        val listener = object : Any() {
            @Suppress("unused")
            fun onToplevelCreated(windowId: Long, title: String, appId: String) {
                Log.i(TAG, "onToplevelCreated id=$windowId title='$title' appId='$appId'")
                val displayTitle = title.ifBlank { appId.ifBlank { "Linux Window #$windowId" } }
                windowTitles[windowId] = displayTitle
                windowAppIds[windowId] = appId
                mainHandler.post {
                    launchWindowActivity(ctx, windowId, displayTitle)
                }
            }

            @Suppress("unused")
            fun onToplevelTitleChanged(windowId: Long, title: String) {
                Log.d(TAG, "onToplevelTitleChanged id=$windowId title='$title'")
                windowTitles[windowId] = title
                mainHandler.post {
                    activeActivities[windowId]?.onTitleChanged(title)
                }
            }

            @Suppress("unused")
            fun onToplevelMinimized(windowId: Long) {
                Log.i(TAG, "onToplevelMinimized id=$windowId")
                mainHandler.post {
                    activeActivities[windowId]?.onWindowMinimized()
                }
            }

            @Suppress("unused")
            fun onToplevelClosed(windowId: Long) {
                Log.i(TAG, "onToplevelClosed id=$windowId")
                windowTitles.remove(windowId)
                windowAppIds.remove(windowId)
                mainHandler.post {
                    activeActivities.remove(windowId)?.onWindowClosed()
                }
            }

            @Suppress("unused")
            fun onClipboardChanged(text: String) {
                mainHandler.post {
                    try {
                        val cm = ctx.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                        cm.setPrimaryClip(ClipData.newPlainText("Linux", text))
                    } catch (t: Throwable) {
                        Log.w(TAG, "Failed to sync clipboard to Android: ${t.message}")
                    }
                }
            }

            @Suppress("unused")
            fun onCursorChanged(
                windowId: Long,
                width: Int,
                height: Int,
                hotspotX: Int,
                hotspotY: Int,
                rgbaPixels: ByteArray
            ) {
                val bmp: Bitmap? = if (width > 0 && height > 0 && rgbaPixels.size >= width * height * 4) {
                    Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888).apply {
                        copyPixelsFromBuffer(ByteBuffer.wrap(rgbaPixels))
                    }
                } else {
                    null
                }
                mainHandler.post {
                    activeActivities[windowId]?.onCursorChanged(bmp, hotspotX, hotspotY)
                }
            }
        }

        val ok = nativeStartServer(sock.absolutePath, width, height, refreshMhz, listener)
        if (!ok) {
            throw IllegalStateException("Failed to start embedded Wayland server at ${sock.absolutePath}")
        }
        socketFile = sock
        isRunning = true
        Log.i(TAG, "Wayland server listening at ${sock.absolutePath} (${width}x${height} @ ${"%.1f".format(refreshHz)}Hz)")
        return sock
    }

    fun onVsync() {
        if (isRunning) {
            nativeOnVsync()
        }
    }

    fun stop() {
        if (isRunning) {
            nativeStopServer()
            isRunning = false
        }
        windowTitles.clear()
        windowAppIds.clear()
        activeActivities.clear()
    }

    fun registerActivity(windowId: Long, cb: WindowActivityCallbacks): String {
        activeActivities[windowId] = cb
        return windowTitles[windowId] ?: "Linux Window #$windowId"
    }

    fun unregisterActivity(windowId: Long) {
        activeActivities.remove(windowId)
    }

    fun attachSurface(windowId: Long, surface: Surface, width: Int, height: Int) {
        nativeAttachSurface(windowId, surface, width, height)
    }

    fun detachSurface(windowId: Long) {
        nativeDetachSurface(windowId)
    }

    fun resizeWindow(windowId: Long, width: Int, height: Int) {
        nativeResizeWindow(windowId, width, height)
    }

    fun closeWindow(windowId: Long) {
        windowTitles.remove(windowId)
        windowAppIds.remove(windowId)
        nativeCloseWindow(windowId)
    }

    /**
     * Finds a live Wayland window matching the given Linux command or label so tapping an
     * already-running single-instance app (e.g. Firefox, mpv) immediately switches to its
     * existing Android task instead of spawning a blocked duplicate.
     */
    fun findWindowIdForApp(command: List<String>, label: String? = null): Long? {
        if (!isRunning || windowTitles.isEmpty()) return null
        val binName = command
            .firstOrNull { !it.endsWith("/env") && !it.contains("=") }
            ?.let { File(it).name.lowercase() }
            ?: return null
        // Allow multiple independent terminals intentionally.
        if (binName == "foot" || binName == "sh" || binName == "bash") return null

        val tokens = mutableListOf(binName)
        binName.substringBefore('-').takeIf { it.length >= 3 && it != binName }?.let { tokens.add(it) }
        label?.trim()?.lowercase()?.takeIf { it.length >= 3 }?.let { tokens.add(it) }

        for ((wid, appId) in windowAppIds) {
            val aid = appId.lowercase()
            val ttl = (windowTitles[wid] ?: "").lowercase()
            if (tokens.any { t -> (aid.isNotEmpty() && (aid.contains(t) || t.contains(aid))) || ttl.contains(t) }) {
                return wid
            }
        }
        return null
    }

    fun bringWindowToFront(context: Context, windowId: Long): Boolean {
        if (!windowTitles.containsKey(windowId)) return false
        val targetUri = "lar://window/$windowId"
        try {
            val am = context.getSystemService(Context.ACTIVITY_SERVICE) as? ActivityManager
            val match = am?.appTasks?.firstOrNull { task ->
                try {
                    task.taskInfo?.baseIntent?.dataString == targetUri
                } catch (_: Throwable) {
                    false
                }
            }
            if (match != null) {
                match.moveToFront()
                Log.i(TAG, "Brought existing task to front for windowId=$windowId")
                return true
            }
        } catch (t: Throwable) {
            Log.w(TAG, "moveToFront fallback for windowId=$windowId: ${t.message}")
        }
        val title = windowTitles[windowId] ?: "Linux Window #$windowId"
        launchWindowActivity(context, windowId, title)
        return true
    }

    fun setFocus(windowId: Long, focused: Boolean) {
        nativeSetFocus(windowId, focused)
    }

    fun sendTouch(windowId: Long, action: Int, pointerId: Int, x: Float, y: Float) {
        nativeSendTouch(windowId, action, pointerId, x, y)
    }

    fun sendPointer(
        windowId: Long,
        action: Int,
        x: Float,
        y: Float,
        button: Int = 0,
        scrollDx: Float = 0f,
        scrollDy: Float = 0f
    ) {
        nativeSendPointer(windowId, action, x, y, button, scrollDx, scrollDy)
    }

    fun sendKey(windowId: Long, evdevKeycode: Int, pressed: Boolean, modsDepressed: Int) {
        nativeSendKey(windowId, evdevKeycode, pressed, modsDepressed)
    }

    fun setClipboardText(text: String) {
        if (isRunning) {
            nativeSetClipboard(text)
        }
    }

    private fun launchWindowActivity(context: Context, windowId: Long, title: String) {
        val fg = foregroundActivityRef?.get()?.takeIf { !it.isFinishing && !it.isDestroyed }
        val launcherCtx: Context = fg ?: context
        val intent = Intent(launcherCtx, WaylandWindowActivity::class.java).apply {
            action = Intent.ACTION_VIEW
            data = Uri.parse("lar://window/$windowId")
            putExtra(WaylandWindowActivity.EXTRA_WINDOW_ID, windowId)
            putExtra(WaylandWindowActivity.EXTRA_TITLE, title)
            putExtra(WaylandWindowActivity.EXTRA_INPUT_MODE, nextWindowInputMode.cliValue)
            // Keep documentLaunchMode="intoExisting" effective (NO FLAG_ACTIVITY_MULTIPLE_TASK)
            // so each unique lar://window/<id> gets its own Recents task AND cleanly re-focuses
            // if already open. Launching from the visible foreground Activity avoids Android 14+
            // Background Activity Launch (BAL) stalls.
            addFlags(
                Intent.FLAG_ACTIVITY_NEW_TASK or
                    Intent.FLAG_ACTIVITY_NEW_DOCUMENT or
                    Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
            )
        }
        try {
            launcherCtx.startActivity(intent)
        } catch (t: Throwable) {
            Log.w(TAG, "startActivity via $launcherCtx failed, retrying appContext: ${t.message}")
            context.startActivity(intent)
        }
    }

    @JvmStatic
    private external fun nativeStartServer(
        socketPath: String,
        screenWidth: Int,
        screenHeight: Int,
        refreshMhz: Int,
        listener: Any
    ): Boolean

    @JvmStatic
    private external fun nativeOnVsync()

    @JvmStatic
    private external fun nativeStopServer()

    @JvmStatic
    private external fun nativeAttachSurface(
        windowId: Long,
        surface: Surface,
        width: Int,
        height: Int
    )

    @JvmStatic
    private external fun nativeDetachSurface(windowId: Long)

    @JvmStatic
    private external fun nativeResizeWindow(windowId: Long, width: Int, height: Int)

    @JvmStatic
    private external fun nativeCloseWindow(windowId: Long)

    @JvmStatic
    private external fun nativeSetFocus(windowId: Long, focused: Boolean)

    @JvmStatic
    private external fun nativeSendTouch(
        windowId: Long,
        action: Int,
        pointerId: Int,
        x: Float,
        y: Float
    )

    @JvmStatic
    private external fun nativeSendPointer(
        windowId: Long,
        action: Int,
        x: Float,
        y: Float,
        button: Int,
        scrollDx: Float,
        scrollDy: Float
    )

    @JvmStatic
    private external fun nativeSendKey(
        windowId: Long,
        evdevKeycode: Int,
        pressed: Boolean,
        modsDepressed: Int
    )

    @JvmStatic
    private external fun nativeSetClipboard(text: String)
}
