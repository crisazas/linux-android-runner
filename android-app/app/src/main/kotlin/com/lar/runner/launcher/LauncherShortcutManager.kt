package com.lar.runner.launcher

import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.ShortcutInfo
import android.content.pm.ShortcutManager
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Typeface
import android.graphics.drawable.Icon
import android.os.Build
import android.util.Log
import com.lar.runner.LinuxAppLauncherActivity
import com.lar.runner.rootfs.DesktopEntryParser
import com.lar.runner.rootfs.LinuxDesktopApp
import com.lar.runner.runtime.ExecutionMode
import java.io.File

data class LauncherAliasSpec(
    val id: String,
    val aliasClassName: String,
    val displayName: String,
    val binaryCandidates: List<String>,
    val buildCommand: (File) -> List<String>
)

data class LauncherSyncResult(
    val enabledAliases: Int,
    val dynamicShortcuts: Int
)

/**
 * Bridges installed Linux `.desktop` applications into the Android launcher:
 *  1. Optional App Drawer integration via pre-declared `<activity-alias>` components
 *     (disabled by default; toggled dynamically with `DONT_KILL_APP` only for installed apps).
 *  2. Dynamic Android App Shortcuts (`ShortcutManager.setDynamicShortcuts`) for quick access
 *     on long-press of the Linux Runner icon, using each app's real Linux `.desktop` icon.
 *  3. One-tap Home Screen Pinned Shortcuts (`ShortcutManager.requestPinShortcut`) for ANY
 *     installed Linux app (including arbitrary packages installed via `apt install`).
 */
object LauncherShortcutManager {
    private const val TAG = "LarLauncherBridge"

    const val PREFS_NAME = "lar_ui_prefs"
    const val PREF_SHOW_IN_ANDROID_LAUNCHER = "show_in_android_launcher"
    const val PREF_EXEC_MODE = "exec_mode"
    const val PREF_STORAGE_MODE = "storage_mode"
    const val PREF_TURNIP_ENABLED = "turnip_enabled"

    val KNOWN_ALIASES: List<LauncherAliasSpec> = listOf(
        LauncherAliasSpec(
            id = "firefox",
            aliasClassName = "com.lar.runner.launcher.FirefoxAlias",
            displayName = "Firefox",
            binaryCandidates = listOf("usr/bin/firefox-esr", "usr/bin/firefox"),
            buildCommand = { rootfs ->
                if (File(rootfs, "usr/bin/firefox-esr").exists()) listOf("/usr/bin/firefox-esr")
                else listOf("/usr/bin/firefox")
            }
        ),
        LauncherAliasSpec(
            id = "foot",
            aliasClassName = "com.lar.runner.launcher.FootAlias",
            displayName = "Foot Terminal",
            binaryCandidates = listOf("usr/bin/foot"),
            buildCommand = { listOf("/usr/bin/foot", "/bin/sh") }
        ),
        LauncherAliasSpec(
            id = "gimp",
            aliasClassName = "com.lar.runner.launcher.GimpAlias",
            displayName = "GIMP",
            binaryCandidates = listOf("usr/bin/gimp"),
            buildCommand = { listOf("/usr/bin/gimp") }
        ),
        LauncherAliasSpec(
            id = "mpv",
            aliasClassName = "com.lar.runner.launcher.MpvAlias",
            displayName = "mpv",
            binaryCandidates = listOf("usr/bin/mpv"),
            buildCommand = { listOf("/usr/bin/mpv", "--player-operation-mode=pseudo-gui") }
        ),
        LauncherAliasSpec(
            id = "gtk4-demo",
            aliasClassName = "com.lar.runner.launcher.Gtk4DemoAlias",
            displayName = "GTK4 Demo",
            binaryCandidates = listOf("usr/bin/gtk4-demo"),
            buildCommand = { listOf("/usr/bin/gtk4-demo") }
        ),
        LauncherAliasSpec(
            id = "neovim",
            aliasClassName = "com.lar.runner.launcher.NeovimAlias",
            displayName = "Neovim",
            binaryCandidates = listOf("usr/bin/nvim"),
            buildCommand = { rootfs ->
                if (File(rootfs, "usr/bin/foot").exists()) listOf("/usr/bin/foot", "/usr/bin/nvim")
                else listOf("/usr/bin/nvim")
            }
        ),
        LauncherAliasSpec(
            id = "htop",
            aliasClassName = "com.lar.runner.launcher.HtopAlias",
            displayName = "htop",
            binaryCandidates = listOf("usr/bin/htop"),
            buildCommand = { rootfs ->
                if (File(rootfs, "usr/bin/foot").exists()) listOf("/usr/bin/foot", "/usr/bin/htop")
                else listOf("/usr/bin/htop")
            }
        ),
        LauncherAliasSpec(
            id = "libreoffice",
            aliasClassName = "com.lar.runner.launcher.LibreOfficeAlias",
            displayName = "LibreOffice",
            binaryCandidates = listOf("usr/bin/libreoffice", "usr/bin/soffice"),
            buildCommand = { listOf("/usr/bin/libreoffice") }
        ),
        LauncherAliasSpec(
            id = "inkscape",
            aliasClassName = "com.lar.runner.launcher.InkscapeAlias",
            displayName = "Inkscape",
            binaryCandidates = listOf("usr/bin/inkscape"),
            buildCommand = { listOf("/usr/bin/inkscape") }
        ),
        LauncherAliasSpec(
            id = "blender",
            aliasClassName = "com.lar.runner.launcher.BlenderAlias",
            displayName = "Blender",
            binaryCandidates = listOf("usr/bin/blender"),
            buildCommand = { listOf("/usr/bin/blender") }
        ),
        LauncherAliasSpec(
            id = "vscode",
            aliasClassName = "com.lar.runner.launcher.VsCodeAlias",
            displayName = "VS Code",
            binaryCandidates = listOf("usr/bin/code"),
            buildCommand = { listOf("/usr/bin/code", "--no-sandbox", "--ozone-platform=wayland") }
        ),
        LauncherAliasSpec(
            id = "vlc",
            aliasClassName = "com.lar.runner.launcher.VlcAlias",
            displayName = "VLC",
            binaryCandidates = listOf("usr/bin/vlc"),
            buildCommand = { listOf("/usr/bin/vlc") }
        ),
        LauncherAliasSpec(
            id = "chromium",
            aliasClassName = "com.lar.runner.launcher.ChromiumAlias",
            displayName = "Chromium",
            binaryCandidates = listOf("usr/bin/chromium", "usr/bin/chromium-browser"),
            buildCommand = { rootfs ->
                val bin = if (File(rootfs, "usr/bin/chromium").exists()) "/usr/bin/chromium" else "/usr/bin/chromium-browser"
                listOf(bin, "--no-sandbox", "--ozone-platform=wayland")
            }
        ),
        LauncherAliasSpec(
            id = "krita",
            aliasClassName = "com.lar.runner.launcher.KritaAlias",
            displayName = "Krita",
            binaryCandidates = listOf("usr/bin/krita"),
            buildCommand = { listOf("/usr/bin/krita") }
        ),
        LauncherAliasSpec(
            id = "audacity",
            aliasClassName = "com.lar.runner.launcher.AudacityAlias",
            displayName = "Audacity",
            binaryCandidates = listOf("usr/bin/audacity"),
            buildCommand = { listOf("/usr/bin/audacity") }
        ),
        LauncherAliasSpec(
            id = "thunar",
            aliasClassName = "com.lar.runner.launcher.ThunarAlias",
            displayName = "Files (Thunar)",
            binaryCandidates = listOf("usr/bin/thunar"),
            buildCommand = { listOf("/usr/bin/thunar") }
        )
    )

    fun isDrawerIntegrationEnabled(context: Context): Boolean =
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .getBoolean(PREF_SHOW_IN_ANDROID_LAUNCHER, false)

    fun setDrawerIntegrationEnabled(context: Context, enabled: Boolean) {
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .putBoolean(PREF_SHOW_IN_ANDROID_LAUNCHER, enabled)
            .apply()
    }

    fun isInstalled(rootfs: File, spec: LauncherAliasSpec): Boolean =
        spec.binaryCandidates.any { rel ->
            val f = File(rootfs, rel)
            f.isFile || f.exists()
        }

    fun findSpecByAliasClass(className: String?): LauncherAliasSpec? =
        if (className == null) null else KNOWN_ALIASES.firstOrNull { it.aliasClassName == className }

    fun findSpecById(id: String?): LauncherAliasSpec? =
        if (id == null) null else KNOWN_ALIASES.firstOrNull { it.id == id }

    fun countSupportedInstalled(rootfs: File?): Int {
        if (rootfs == null || !rootfs.isDirectory) return 0
        return KNOWN_ALIASES.count { isInstalled(rootfs, it) }
    }

    fun isPinShortcutSupported(context: Context): Boolean {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return false
        val sm = context.getSystemService(ShortcutManager::class.java) ?: return false
        return try {
            sm.isRequestPinShortcutSupported
        } catch (_: Throwable) {
            false
        }
    }

    /**
     * Synchronizes both `<activity-alias>` App Drawer components and Android Dynamic Shortcuts
     * with the currently installed Linux apps in `rootfs`.
     */
    fun syncLauncherIntegration(
        context: Context,
        rootfs: File?,
        mode: ExecutionMode
    ): LauncherSyncResult {
        val enabled = isDrawerIntegrationEnabled(context)
        val pm = context.packageManager
        var enabledAliases = 0

        for (spec in KNOWN_ALIASES) {
            val shouldEnable = enabled && rootfs != null && rootfs.isDirectory && isInstalled(rootfs, spec)
            if (shouldEnable) enabledAliases++

            val targetState = if (shouldEnable) {
                PackageManager.COMPONENT_ENABLED_STATE_ENABLED
            } else {
                PackageManager.COMPONENT_ENABLED_STATE_DISABLED
            }
            val component = ComponentName(context.packageName, spec.aliasClassName)
            try {
                val currentState = pm.getComponentEnabledSetting(component)
                val isAlreadyDisabled =
                    !shouldEnable && (currentState == PackageManager.COMPONENT_ENABLED_STATE_DISABLED ||
                        currentState == PackageManager.COMPONENT_ENABLED_STATE_DEFAULT)
                if (currentState != targetState && !isAlreadyDisabled) {
                    pm.setComponentEnabledSetting(component, targetState, PackageManager.DONT_KILL_APP)
                }
            } catch (t: Throwable) {
                Log.w(TAG, "Failed updating launcher alias ${spec.aliasClassName}: ${t.message}")
            }
        }

        val dynamicCount = syncDynamicShortcuts(context, rootfs, mode, enabled)
        Log.i(TAG, "Launcher sync complete: enabled=$enabled aliases=$enabledAliases dynamic=$dynamicCount")
        return LauncherSyncResult(enabledAliases, dynamicCount)
    }

    private fun syncDynamicShortcuts(
        context: Context,
        rootfs: File?,
        mode: ExecutionMode,
        enabled: Boolean
    ): Int {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.N_MR1) return 0
        val sm = context.getSystemService(ShortcutManager::class.java) ?: return 0
        return try {
            if (!enabled || rootfs == null || !rootfs.isDirectory) {
                sm.removeAllDynamicShortcuts()
                return 0
            }
            val maxSlots = sm.maxShortcutCountPerActivity.coerceIn(1, 4)
            val apps = DesktopEntryParser.scanApps(rootfs)
            val prioritized = apps.sortedBy { app ->
                val lower = app.name.lowercase()
                when {
                    lower.contains("firefox") -> 0
                    lower.contains("foot") -> 1
                    lower.contains("gimp") -> 2
                    lower.contains("mpv") -> 3
                    else -> 10
                }
            }.take(maxSlots)

            val shortcuts = prioritized.mapIndexed { idx, app ->
                buildShortcutInfo(
                    context = context,
                    id = "lar_dyn_${sanitizeId(app.name)}_$idx",
                    app = app,
                    rootfs = rootfs,
                    mode = mode
                )
            }
            sm.dynamicShortcuts = shortcuts
            shortcuts.size
        } catch (t: Throwable) {
            Log.w(TAG, "Failed syncing dynamic shortcuts: ${t.message}")
            0
        }
    }

    /**
     * Requests Android to pin ANY installed Linux `.desktop` app (catalog or custom `apt install`)
     * directly onto the user's Home Screen with its real Linux icon.
     */
    fun pinAppToHomeScreen(
        context: Context,
        app: LinuxDesktopApp,
        rootfs: File,
        mode: ExecutionMode
    ): Boolean {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return false
        val sm = context.getSystemService(ShortcutManager::class.java) ?: return false
        if (!sm.isRequestPinShortcutSupported) return false
        return try {
            val hash = app.execArgs.joinToString(" ").hashCode().toUInt().toString(16)
            val id = "lar_pin_${sanitizeId(app.name)}_$hash"
            val info = buildShortcutInfo(context, id, app, rootfs, mode)
            sm.requestPinShortcut(info, null)
        } catch (t: Throwable) {
            Log.w(TAG, "Failed pinning shortcut for ${app.name}: ${t.message}")
            false
        }
    }

    private fun buildShortcutInfo(
        context: Context,
        id: String,
        app: LinuxDesktopApp,
        rootfs: File,
        mode: ExecutionMode
    ): ShortcutInfo {
        val launchIntent = Intent(context, LinuxAppLauncherActivity::class.java).apply {
            action = LinuxAppLauncherActivity.ACTION_LAUNCH_LINUX_APP
            // ShortcutManager serializes Intent extras via PersistableBundle, which accepts
            // String[] (putExtra with Array<String>) but rejects ArrayList<String>.
            putExtra(LinuxAppLauncherActivity.EXTRA_EXEC_ARGS, app.execArgs.toTypedArray())
            putExtra(LinuxAppLauncherActivity.EXTRA_LABEL, app.name)
            putExtra(LinuxAppLauncherActivity.EXTRA_ROOTFS, rootfs.absolutePath)
            putExtra(LinuxAppLauncherActivity.EXTRA_MODE, mode.cliValue)
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP)
        }
        val adaptiveBitmap = renderAdaptiveIconBitmap(app.name, app.iconBitmap)
        val icon = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            Icon.createWithAdaptiveBitmap(adaptiveBitmap)
        } else {
            Icon.createWithBitmap(adaptiveBitmap)
        }
        return ShortcutInfo.Builder(context, id)
            .setShortLabel(app.name.take(24))
            .setLongLabel(app.name.take(48))
            .setIcon(icon)
            .setIntent(launchIntent)
            .build()
    }

    /**
     * Renders a crisp 192x192 Android adaptive icon bitmap (safe zone is the center 66% / ~126px)
     * from either the Linux `.desktop` PNG bitmap or a clean M3 monogram tile fallback.
     */
    private fun renderAdaptiveIconBitmap(appName: String, source: Bitmap?): Bitmap {
        val size = 192
        val out = Bitmap.createBitmap(size, size, Bitmap.Config.ARGB_8888)
        val canvas = Canvas(out)

        // Deep M3 surface backdrop so transparent Linux PNGs look clean inside any launcher mask
        canvas.drawColor(Color.parseColor("#1B2130"))

        if (source != null && !source.isRecycled && source.width > 0 && source.height > 0) {
            val safe = 104f
            val scale = minOf(safe / source.width, safe / source.height)
            val dw = source.width * scale
            val dh = source.height * scale
            val left = (size - dw) / 2f
            val top = (size - dh) / 2f
            val paint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG)
            canvas.drawBitmap(source, null, RectF(left, top, left + dw, top + dh), paint)
        } else {
            val accentColors = intArrayOf(
                Color.parseColor("#4F7DF3"),
                Color.parseColor("#38A169"),
                Color.parseColor("#D97706"),
                Color.parseColor("#9333EA"),
                Color.parseColor("#E11D48"),
                Color.parseColor("#0284C7")
            )
            val bgPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = accentColors[(appName.hashCode() and 0x7FFFFFFF) % accentColors.size]
            }
            canvas.drawCircle(size / 2f, size / 2f, 52f, bgPaint)

            val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.WHITE
                textSize = 46f
                typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
                textAlign = Paint.Align.CENTER
            }
            val initials = appName.trim().take(2).uppercase().ifEmpty { "LX" }
            val fm = textPaint.fontMetrics
            val baseline = size / 2f - (fm.ascent + fm.descent) / 2f
            canvas.drawText(initials, size / 2f, baseline, textPaint)
        }
        return out
    }

    private fun sanitizeId(raw: String): String =
        raw.lowercase().replace(Regex("[^a-z0-9]+"), "_").trim('_').take(24).ifEmpty { "app" }
}
