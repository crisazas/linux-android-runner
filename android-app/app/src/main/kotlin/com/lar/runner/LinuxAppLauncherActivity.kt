package com.lar.runner

import android.app.Activity
import android.content.Intent
import android.os.Bundle
import android.util.Log
import android.widget.Toast
import com.lar.runner.launcher.LauncherShortcutManager
import com.lar.runner.rootfs.RootfsManager
import com.lar.runner.runtime.ExecutionMode
import com.lar.runner.runtime.InputMode
import com.lar.runner.runtime.StorageShareMode
import com.lar.runner.service.LinuxSessionService
import com.lar.runner.wayland.WaylandBridge
import java.io.File

/**
 * Lightweight, translucent, no-history trampoline Activity invoked by:
 *  - Optional Android App Drawer `<activity-alias>` entries (Firefox, Foot, GIMP, mpv, etc.)
 *  - Dynamic & Pinned Home Screen shortcuts created via `LauncherShortcutManager`
 *
 * Launches (or brings to front) the target Linux Wayland app directly without flashing
 * `MainActivity`, then finishes immediately.
 */
class LinuxAppLauncherActivity : Activity() {
    companion object {
        private const val TAG = "LarAppLauncher"
        const val ACTION_LAUNCH_LINUX_APP = "com.lar.runner.action.LAUNCH_LINUX_APP"
        const val EXTRA_EXEC_ARGS = "exec_args"
        const val EXTRA_LABEL = "label"
        const val EXTRA_ROOTFS = "rootfs"
        const val EXTRA_MODE = "mode"
        const val EXTRA_ALIAS_ID = "alias_id"
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        try {
            dispatchLaunch(intent)
        } catch (t: Throwable) {
            Log.e(TAG, "Failed launching Linux shortcut", t)
            Toast.makeText(this, "Could not launch Linux app: ${t.message}", Toast.LENGTH_SHORT).show()
        } finally {
            finish()
        }
    }

    private fun dispatchLaunch(launchIntent: Intent?) {
        val prefs = getSharedPreferences(LauncherShortcutManager.PREFS_NAME, MODE_PRIVATE)
        val rootfsManager = RootfsManager(this)

        val modePref = launchIntent?.getStringExtra(EXTRA_MODE)
            ?: prefs.getString(LauncherShortcutManager.PREF_EXEC_MODE, null)
        val mode = if (modePref == ExecutionMode.ROOT.cliValue && rootfsManager.isInstalled(ExecutionMode.ROOT)) {
            ExecutionMode.ROOT
        } else if (rootfsManager.isInstalled(ExecutionMode.ROOTLESS)) {
            ExecutionMode.ROOTLESS
        } else if (rootfsManager.isInstalled(ExecutionMode.ROOT)) {
            ExecutionMode.ROOT
        } else {
            ExecutionMode.ROOTLESS
        }

        val explicitRootfs = launchIntent?.getStringExtra(EXTRA_ROOTFS)?.let { File(it) }
        val rootfs = if (explicitRootfs != null && explicitRootfs.isDirectory) {
            explicitRootfs
        } else {
            rootfsManager.rootfsDirFor(mode)
        }

        if (!rootfs.isDirectory) {
            Toast.makeText(this, "Linux environment not installed yet. Open Linux Runner first.", Toast.LENGTH_SHORT).show()
            startActivity(Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
            return
        }

        var cmd: List<String>? = launchIntent?.getStringArrayExtra(EXTRA_EXEC_ARGS)?.toList()
            ?: launchIntent?.getStringArrayListExtra(EXTRA_EXEC_ARGS)
        var label: String? = launchIntent?.getStringExtra(EXTRA_LABEL)

        if (cmd.isNullOrEmpty()) {
            val aliasClass = launchIntent?.component?.className
            val spec = LauncherShortcutManager.findSpecByAliasClass(aliasClass)
                ?: LauncherShortcutManager.findSpecById(launchIntent?.getStringExtra(EXTRA_ALIAS_ID))
            if (spec != null) {
                if (!LauncherShortcutManager.isInstalled(rootfs, spec)) {
                    Toast.makeText(this, "${spec.displayName} is not installed in Linux rootfs.", Toast.LENGTH_SHORT).show()
                    LauncherShortcutManager.syncLauncherIntegration(this, rootfs, mode)
                    return
                }
                cmd = spec.buildCommand(rootfs)
                label = spec.displayName
            }
        }

        if (cmd.isNullOrEmpty()) {
            Log.w(TAG, "No command resolved for intent=$launchIntent component=${launchIntent?.component}")
            startActivity(Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
            return
        }

        val existingWindowId = WaylandBridge.findWindowIdForApp(cmd, label)
        if (existingWindowId != null && WaylandBridge.bringWindowToFront(this, existingWindowId)) {
            Log.i(TAG, "Brought existing window #$existingWindowId ($label) to front")
            return
        }

        val inputMode = InputMode.fromCli(prefs.getString("input_mode", InputMode.TOUCH.cliValue))
        val storageMode = StorageShareMode.fromCli(
            prefs.getString(LauncherShortcutManager.PREF_STORAGE_MODE, StorageShareMode.READ_ONLY.cliValue)
        )
        val turnipEnabled = prefs.getBoolean(LauncherShortcutManager.PREF_TURNIP_ENABLED, true)
        val displayScalePct = prefs.getInt(WaylandWindowActivity.PREF_DISPLAY_SCALE_PCT, 100)
        val dm = resources.displayMetrics
        val w = WaylandWindowActivity.computeScaledDimension(dm.widthPixels, displayScalePct)
        val h = WaylandWindowActivity.computeScaledDimension(dm.heightPixels, displayScalePct)

        Log.i(TAG, "Direct launcher start: label=$label mode=${mode.cliValue} cmd=${cmd.joinToString(" ")}")
        LinuxSessionService.launchApp(
            context = this,
            mode = mode,
            inputMode = inputMode,
            rootfs = rootfs,
            command = cmd,
            screenWidth = w,
            screenHeight = h,
            label = label,
            storageShare = storageMode,
            enableTurnip = turnipEnabled
        )
    }
}
