package com.lar.runner.rootfs

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import java.io.File

data class LinuxDesktopApp(
    val name: String,
    val comment: String,
    val execArgs: List<String>,
    val iconName: String?,
    val iconBitmap: Bitmap?
)

/**
 * Parses standard freedesktop `.desktop` entries inside `<rootfs>/usr/share/applications/`
 * and loads matching PNG icons when available.
 */
object DesktopEntryParser {
    fun scanApps(rootfs: File): List<LinuxDesktopApp> {
        val apps = ArrayList<LinuxDesktopApp>()
        val appsDir = File(rootfs, "usr/share/applications")
        val files = appsDir.listFiles { f -> f.isFile && f.name.endsWith(".desktop") }
            ?.sortedBy { it.name }
            ?: emptyList()

        for (file in files) {
            if (file.name == "foot-server.desktop" || file.name == "footclient.desktop") continue
            parseDesktopFile(rootfs, file)?.let { apps.add(it) }
        }

        // Always provide a fallback terminal entry if foot is installed without a .desktop file.
        if (apps.none { it.execArgs.firstOrNull()?.endsWith("foot") == true } &&
            File(rootfs, "usr/bin/foot").exists()
        ) {
            apps.add(
                0,
                LinuxDesktopApp(
                    name = "Foot Terminal",
                    comment = "Fast native Wayland terminal",
                    execArgs = listOf("/usr/bin/foot", "/bin/sh"),
                    iconName = "foot",
                    iconBitmap = findIcon(rootfs, "foot")
                )
            )
        }
        return apps
    }

    private fun parseDesktopFile(rootfs: File, file: File): LinuxDesktopApp? {
        var inEntry = false
        var name: String? = null
        var comment = ""
        var execRaw: String? = null
        var icon: String? = null
        var noDisplay = false
        var isApp = true
        var isTerminal = false

        file.forEachLine { rawLine ->
            val line = rawLine.trim()
            if (line.isEmpty() || line.startsWith("#")) return@forEachLine
            if (line.startsWith("[")) {
                inEntry = line == "[Desktop Entry]"
                return@forEachLine
            }
            if (!inEntry) return@forEachLine
            val eq = line.indexOf('=')
            if (eq <= 0) return@forEachLine
            val key = line.substring(0, eq).trim()
            val value = line.substring(eq + 1).trim()
            when (key) {
                "Type" -> isApp = value == "Application"
                "Name" -> if (name == null) name = value
                "Comment" -> if (comment.isEmpty()) comment = value
                "Exec" -> execRaw = value
                "Icon" -> icon = value
                "NoDisplay" -> noDisplay = value.equals("true", ignoreCase = true)
                "Terminal" -> isTerminal = value.equals("true", ignoreCase = true)
            }
        }

        if (!isApp || noDisplay || name == null || execRaw == null) return null
        val parsedArgs = splitExec(execRaw!!).filter { !it.startsWith("%") }
        if (parsedArgs.isEmpty()) return null

        // For foot.desktop (`Exec=foot`), append `/bin/sh` so it launches cleanly without /etc/passwd lookup.
        // For Terminal=true entries (e.g. htop, neovim), wrap inside foot when available.
        val finalArgs = when {
            parsedArgs.size == 1 && (parsedArgs[0] == "foot" || parsedArgs[0] == "/usr/bin/foot") ->
                listOf("/usr/bin/foot", "/bin/sh")
            isTerminal && File(rootfs, "usr/bin/foot").isFile ->
                listOf("/usr/bin/foot") + parsedArgs
            else ->
                parsedArgs
        }

        // Verify the executable binary actually exists inside rootfs so stale .desktop
        // leftovers never appear as broken app tiles.
        val execBin = finalArgs.firstOrNull() ?: return null
        val binExists = if (execBin.startsWith("/")) {
            val f = File(rootfs, execBin.removePrefix("/"))
            f.isFile || f.exists()
        } else {
            listOf("usr/bin/$execBin", "bin/$execBin", "usr/local/bin/$execBin").any {
                val f = File(rootfs, it)
                f.isFile || f.exists()
            }
        }
        if (!binExists) return null

        return LinuxDesktopApp(
            name = name!!,
            comment = comment.ifBlank { finalArgs.joinToString(" ") },
            execArgs = finalArgs,
            iconName = icon,
            iconBitmap = icon?.let { findIcon(rootfs, it) }
        )
    }

    private fun splitExec(cmd: String): List<String> {
        val out = ArrayList<String>()
        val cur = StringBuilder()
        var quote: Char? = null
        for (ch in cmd) {
            when {
                quote != null -> if (ch == quote) quote = null else cur.append(ch)
                ch == '"' || ch == '\'' -> quote = ch
                ch.isWhitespace() -> if (cur.isNotEmpty()) {
                    out.add(cur.toString())
                    cur.clear()
                }
                else -> cur.append(ch)
            }
        }
        if (cur.isNotEmpty()) out.add(cur.toString())
        return out
    }

    private fun findIcon(rootfs: File, iconName: String): Bitmap? {
        val candidates = listOf(
            File(rootfs, iconName.trimStart('/')),
            File(rootfs, "usr/share/icons/hicolor/128x128/apps/$iconName.png"),
            File(rootfs, "usr/share/icons/hicolor/64x64/apps/$iconName.png"),
            File(rootfs, "usr/share/icons/hicolor/48x48/apps/$iconName.png"),
            File(rootfs, "usr/share/pixmaps/$iconName.png")
        )
        for (c in candidates) {
            if (c.isFile) {
                BitmapFactory.decodeFile(c.absolutePath)?.let { return it }
            }
        }
        return null
    }
}
