package com.lar.runner.rootfs

import com.lar.runner.runtime.ExecutionMode
import com.lar.runner.runtime.RuntimeLauncher
import java.io.File

data class AptPackageItem(
    val packageName: String,
    val summary: String,
    val installed: Boolean
)

/**
 * Live bridge to Debian's local APT repository index (`apt-cache`) and `/var/lib/dpkg/status`.
 *
 * - Reads installed packages directly from `<rootfs>/var/lib/dpkg/status` in ~5 ms (zero fork).
 * - Queries all 60,000+ Debian Testing ARM64 packages via `apt-cache search` / `apt-cache show`
 *   inside the active runtime mode (Rootless or Root), with smart filtering that hides noisy
 *   internal library/dev/doc/locale packages by default while keeping full access on demand.
 */
object DebianAptBrowser {
    private val safeQueryPattern = Regex("[A-Za-z0-9.+:_-]+")

    fun hasAptLists(rootfs: File): Boolean {
        val dir = File(rootfs, "var/lib/apt/lists")
        val files = dir.listFiles() ?: return false
        return files.any { it.isFile && it.name.contains("Packages") && it.length() > 1024 }
    }

    /**
     * Parses `<rootfs>/var/lib/dpkg/status` directly in Kotlin (instant, no subprocess).
     */
    fun loadInstalledPackages(rootfs: File): Set<String> {
        val statusFile = File(rootfs, "var/lib/dpkg/status")
        if (!statusFile.isFile) return emptySet()
        val installed = HashSet<String>(512)
        var currentPkg: String? = null
        var isInstalled = false
        try {
            statusFile.forEachLine { line ->
                when {
                    line.isEmpty() -> {
                        if (currentPkg != null && isInstalled) installed.add(currentPkg!!)
                        currentPkg = null
                        isInstalled = false
                    }
                    line.startsWith("Package: ") -> {
                        currentPkg = line.substring(9).trim()
                        isInstalled = false
                    }
                    line.startsWith("Status: ") -> {
                        isInstalled = line.contains("install ok installed")
                    }
                }
            }
            if (currentPkg != null && isInstalled) installed.add(currentPkg!!)
        } catch (_: Throwable) {
        }
        return installed
    }

    /**
     * Searches Debian APT packages via `apt-cache search` inside `rootfs`.
     * When `appsOnly` is true, suppresses internal libraries (`lib*`), `-dev`, `-doc`,
     * `-dbg`, `-dbgsym`, `-data`, `-common`, and `-l10n-*` translation packages unless
     * the user explicitly typed a matching prefix/suffix.
     */
    fun searchPackages(
        launcher: RuntimeLauncher,
        mode: ExecutionMode,
        rootfs: File,
        rawQuery: String,
        appsOnly: Boolean = true,
        limit: Int = 60
    ): List<AptPackageItem> {
        val tokens = rawQuery.trim().split(Regex("\\s+")).filter { it.isNotEmpty() }
        if (tokens.isEmpty()) return emptyList()
        val primary = tokens.first().lowercase()
        if (!safeQueryPattern.matches(primary)) return emptyList()

        val installedSet = loadInstalledPackages(rootfs)
        val escapedArgs = tokens.filter { safeQueryPattern.matches(it) }
        if (escapedArgs.isEmpty()) return emptyList()

        val cmd = listOf("/usr/bin/apt-cache", "search") + escapedArgs
        val res = launcher.runBlocking(
            mode = mode,
            rootfs = rootfs,
            guestCommand = cmd,
            enableWayland = false,
            verbose = false
        )
        if (res.exitCode != 0 && res.output.isBlank()) return emptyList()

        val allowLibs = !appsOnly || primary.startsWith("lib") || primary.endsWith("-dev") || primary.endsWith("-doc")
        val exact = ArrayList<AptPackageItem>()
        val prefix = ArrayList<AptPackageItem>()
        val other = ArrayList<AptPackageItem>()

        for (line in res.output.lineSequence()) {
            val sep = line.indexOf(" - ")
            if (sep <= 0) continue
            val pkg = line.substring(0, sep).trim()
            val desc = line.substring(sep + 3).trim()
            if (pkg.isEmpty()) continue
            if (!allowLibs && isInternalNoisePackage(pkg, primary)) continue

            val item = AptPackageItem(
                packageName = pkg,
                summary = desc,
                installed = installedSet.contains(pkg)
            )
            when {
                pkg.equals(primary, ignoreCase = true) -> exact.add(item)
                pkg.startsWith(primary, ignoreCase = true) -> prefix.add(item)
                else -> other.add(item)
            }
        }

        val combined = ArrayList<AptPackageItem>(limit)
        combined.addAll(exact)
        combined.addAll(prefix)
        combined.addAll(other)
        return combined.take(limit)
    }

    /**
     * Fetches human-friendly package details (Version, Section, Download/Installed Size, Description)
     * via `apt-cache show <pkg>`.
     */
    fun getPackageInfo(
        launcher: RuntimeLauncher,
        mode: ExecutionMode,
        rootfs: File,
        pkgName: String
    ): String {
        if (!safeQueryPattern.matches(pkgName)) return ""
        val res = launcher.runBlocking(
            mode = mode,
            rootfs = rootfs,
            guestCommand = listOf("/usr/bin/apt-cache", "show", pkgName),
            enableWayland = false,
            verbose = false
        )
        if (res.exitCode != 0 || res.output.isBlank()) return "No package metadata found for $pkgName."
        val keepPrefixes = listOf("Package:", "Version:", "Section:", "Installed-Size:", "Homepage:", "Description-en:", "Description:")
        val out = StringBuilder()
        var inDesc = false
        for (line in res.output.lineSequence()) {
            if (line.isBlank()) break
            if (line.startsWith(" ") && inDesc) {
                out.append(line.trim()).append('\n')
                continue
            }
            inDesc = false
            if (keepPrefixes.any { line.startsWith(it) }) {
                if (line.startsWith("Description")) inDesc = true
                out.append(line).append('\n')
            }
        }
        return out.toString().trim().ifEmpty { res.output.take(600) }
    }

    fun buildRemoveCommand(distro: DistroKind, pkgName: String): String = when (distro) {
        DistroKind.DEBIAN -> "export DEBIAN_FRONTEND=noninteractive; apt-get remove -y $pkgName && apt-get autoremove -y"
        DistroKind.ALPINE -> "apk del $pkgName"
        DistroKind.UNKNOWN -> "exit 1"
    }

    fun buildUpdateIndexCommand(distro: DistroKind): String = when (distro) {
        DistroKind.DEBIAN -> "export DEBIAN_FRONTEND=noninteractive; (apt-get update || (rm -rf /var/lib/apt/lists/* && apt-get update))"
        DistroKind.ALPINE -> "apk update"
        DistroKind.UNKNOWN -> "exit 1"
    }

    private fun isInternalNoisePackage(pkg: String, query: String): Boolean {
        if (pkg.equals(query, ignoreCase = true)) return false
        if (pkg.startsWith("lib") && !pkg.startsWith("libreoffice")) return true
        if (pkg.startsWith("gir1.2-") || pkg.startsWith("python3-") || pkg.startsWith("node-") ||
            pkg.startsWith("perl-") || pkg.startsWith("r-cran-") || pkg.startsWith("golang-") ||
            pkg.startsWith("rust-") || pkg.startsWith("fonts-") || pkg.startsWith("texlive-")
        ) return true
        val noisySuffixes = listOf(
            "-dev", "-doc", "-docs", "-dbg", "-dbgsym", "-data", "-common",
            "-headers", "-source", "-tools-dbg", "-l10n", "-help"
        )
        if (noisySuffixes.any { pkg.endsWith(it) }) return true
        if (pkg.contains("-l10n-") || pkg.contains("-help-") || pkg.contains("-doc-") || pkg.contains("-i18n-")) return true
        return false
    }
}
