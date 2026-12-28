package com.lar.runner.updater

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.provider.Settings
import android.util.Log
import org.json.JSONArray
import java.io.BufferedInputStream
import java.io.File
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest

data class AppReleaseInfo(
    val tagName: String,
    val versionName: String,
    val title: String,
    val notes: String,
    val isPrerelease: Boolean,
    val htmlUrl: String,
    val apkName: String,
    val apkUrl: String,
    val apkSizeBytes: Long,
    val sha256Url: String?
)

data class UpdateCheckResult(
    val currentVersion: String,
    val latestRelease: AppReleaseInfo?,
    val isUpdateAvailable: Boolean,
    val error: String? = null
)

/**
 * Checks GitHub Releases (including pre-releases) for `crisazas/linux-android-runner`,
 * downloads the ARM64 APK with progress reporting and optional SHA-256 verification,
 * and hands it cleanly to Android's native PackageInstaller via `UpdateApkProvider`.
 */
object AppUpdateManager {
    private const val TAG = "LarUpdater"
    private const val RELEASES_API_URL = "https://api.github.com/repos/crisazas/linux-android-runner/releases?per_page=15"
    private const val PREFS_NAME = "lar_ui_prefs"
    private const val PREF_INCLUDE_PRERELEASES = "update_include_prereleases"

    fun currentVersionName(context: Context): String = try {
        val pi = context.packageManager.getPackageInfo(context.packageName, 0)
        pi.versionName ?: "0.1.0-alpha.1"
    } catch (_: Throwable) {
        "0.1.0-alpha.1"
    }

    fun isIncludePrereleases(context: Context): Boolean =
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .getBoolean(PREF_INCLUDE_PRERELEASES, true)

    fun setIncludePrereleases(context: Context, include: Boolean) {
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .putBoolean(PREF_INCLUDE_PRERELEASES, include)
            .apply()
    }

    fun checkForUpdates(context: Context): UpdateCheckResult {
        val current = currentVersionName(context)
        val includePre = isIncludePrereleases(context)
        return try {
            val conn = (URL(RELEASES_API_URL).openConnection() as HttpURLConnection).apply {
                requestMethod = "GET"
                connectTimeout = 10_000
                readTimeout = 12_000
                setRequestProperty("Accept", "application/vnd.github+json")
                setRequestProperty("User-Agent", "linux-android-runner/$current")
            }
            val code = conn.responseCode
            if (code != 200) {
                conn.disconnect()
                return UpdateCheckResult(current, null, false, "GitHub API returned HTTP $code")
            }
            val body = conn.inputStream.bufferedReader().use { it.readText() }
            conn.disconnect()

            val arr = JSONArray(body)
            var best: AppReleaseInfo? = null
            for (i in 0 until arr.length()) {
                val obj = arr.getJSONObject(i)
                if (obj.optBoolean("draft", false)) continue
                val isPre = obj.optBoolean("prerelease", false)
                if (isPre && !includePre) continue

                val assets = obj.optJSONArray("assets") ?: continue
                var apkName: String? = null
                var apkUrl: String? = null
                var apkSize = 0L
                var shaUrl: String? = null
                for (j in 0 until assets.length()) {
                    val a = assets.getJSONObject(j)
                    val name = a.optString("name", "")
                    val dl = a.optString("browser_download_url", "")
                    if (name.endsWith(".apk") && dl.isNotEmpty()) {
                        apkName = name
                        apkUrl = dl
                        apkSize = a.optLong("size", 0L)
                    } else if (name.endsWith(".apk.sha256") && dl.isNotEmpty()) {
                        shaUrl = dl
                    }
                }
                if (apkName == null || apkUrl == null) continue

                val tag = obj.optString("tag_name", "").trim()
                val ver = tag.removePrefix("v").removePrefix("V")
                val candidate = AppReleaseInfo(
                    tagName = tag,
                    versionName = ver,
                    title = obj.optString("name", tag).ifBlank { tag },
                    notes = obj.optString("body", "").trim(),
                    isPrerelease = isPre,
                    htmlUrl = obj.optString("html_url", ""),
                    apkName = apkName,
                    apkUrl = apkUrl,
                    apkSizeBytes = apkSize,
                    sha256Url = shaUrl
                )
                if (best == null || compareSemVer(candidate.versionName, best.versionName) > 0) {
                    best = candidate
                }
            }

            if (best == null) {
                UpdateCheckResult(current, null, false, null)
            } else {
                val newer = compareSemVer(best.versionName, current) > 0
                UpdateCheckResult(current, best, newer, null)
            }
        } catch (t: Throwable) {
            Log.w(TAG, "Update check failed: ${t.message}")
            UpdateCheckResult(current, null, false, t.message ?: t.javaClass.simpleName)
        }
    }

    /**
     * Downloads the release APK into `<cacheDir>/updates/`, verifies its SHA-256 checksum
     * when a `.sha256` asset is published alongside it, and returns the local APK file.
     */
    fun downloadApk(
        context: Context,
        release: AppReleaseInfo,
        onProgress: (Int) -> Unit
    ): File {
        val dir = File(context.cacheDir, "updates").apply { mkdirs() }
        // Remove old cached APKs to keep cache clean
        dir.listFiles()?.forEach { if (it.name.endsWith(".apk")) it.delete() }

        val safeName = release.apkName.replace(Regex("[^A-Za-z0-9._-]"), "_")
            .let { if (it.endsWith(".apk")) it else "$it.apk" }
        val tmpFile = File(dir, "$safeName.part")
        val finalFile = File(dir, safeName)

        val expectedSha = release.sha256Url?.let { fetchExpectedSha256(it, currentVersionName(context)) }

        val conn = openRedirectedGet(release.apkUrl, currentVersionName(context))
        val total = conn.contentLengthLong.takeIf { it > 0L } ?: release.apkSizeBytes
        val digest = MessageDigest.getInstance("SHA-256")

        BufferedInputStream(conn.inputStream, 32 * 1024).use { input ->
            FileOutputStream(tmpFile).use { output ->
                val buf = ByteArray(32 * 1024)
                var downloaded = 0L
                var lastPct = -1
                while (true) {
                    val n = input.read(buf)
                    if (n <= 0) break
                    output.write(buf, 0, n)
                    digest.update(buf, 0, n)
                    downloaded += n
                    if (total > 0L) {
                        val pct = ((downloaded * 100L) / total).toInt().coerceIn(0, 100)
                        if (pct != lastPct) {
                            lastPct = pct
                            onProgress(pct)
                        }
                    }
                }
            }
        }
        conn.disconnect()

        val actualSha = digest.digest().joinToString("") { "%02x".format(it) }
        if (expectedSha != null && !actualSha.equals(expectedSha, ignoreCase = true)) {
            tmpFile.delete()
            throw IllegalStateException("SHA-256 mismatch! Expected $expectedSha, got $actualSha")
        }

        if (finalFile.exists()) finalFile.delete()
        if (!tmpFile.renameTo(finalFile)) {
            tmpFile.copyTo(finalFile, overwrite = true)
            tmpFile.delete()
        }
        onProgress(100)
        Log.i(TAG, "Downloaded verified APK ${finalFile.name} (${finalFile.length()} bytes, sha256=${actualSha.take(12)}...)")
        return finalFile
    }

    fun canRequestPackageInstalls(context: Context): Boolean =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            context.packageManager.canRequestPackageInstalls()
        } else {
            true
        }

    fun openUnknownSourcesSettings(activity: Activity) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val intent = Intent(
                Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                Uri.parse("package:${activity.packageName}")
            )
            activity.startActivity(intent)
        }
    }

    fun launchApkInstaller(activity: Activity, apkFile: File) {
        val uri = UpdateApkProvider.uriForApk(apkFile.name)
        val intent = Intent(Intent.ACTION_VIEW).apply {
            setDataAndType(uri, "application/vnd.android.package-archive")
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        }
        activity.startActivity(intent)
    }

    private fun fetchExpectedSha256(url: String, version: String): String? = try {
        val conn = openRedirectedGet(url, version)
        val text = conn.inputStream.bufferedReader().use { it.readText() }.trim()
        conn.disconnect()
        val token = text.split(Regex("\\s+")).firstOrNull()
        if (token != null && token.matches(Regex("[0-9a-fA-F]{64}"))) token else null
    } catch (_: Throwable) {
        null
    }

    private fun openRedirectedGet(urlStr: String, version: String): HttpURLConnection {
        var current = urlStr
        repeat(6) {
            val conn = (URL(current).openConnection() as HttpURLConnection).apply {
                instanceFollowRedirects = false
                requestMethod = "GET"
                connectTimeout = 15_000
                readTimeout = 30_000
                setRequestProperty("User-Agent", "linux-android-runner/$version")
            }
            val code = conn.responseCode
            if (code in 301..308) {
                val loc = conn.getHeaderField("Location")
                conn.disconnect()
                if (loc.isNullOrBlank()) throw IllegalStateException("Redirect without Location header")
                current = loc
            } else if (code == 200) {
                return conn
            } else {
                conn.disconnect()
                throw IllegalStateException("Download failed with HTTP $code")
            }
        }
        throw IllegalStateException("Too many redirects downloading APK")
    }

    /**
     * SemVer comparator supporting pre-release suffixes (`0.1.0-alpha.2` > `0.1.0-alpha.1`,
     * `0.1.0-beta.1` > `0.1.0-alpha.9`, `0.1.0` > `0.1.0-rc.1`).
     */
    fun compareSemVer(aRaw: String, bRaw: String): Int {
        val aClean = aRaw.trim().removePrefix("v").removePrefix("V")
        val bClean = bRaw.trim().removePrefix("v").removePrefix("V")
        val aParts = aClean.split("-", limit = 2)
        val bParts = bClean.split("-", limit = 2)

        val aNums = aParts[0].split(".").map { it.toIntOrNull() ?: 0 }
        val bNums = bParts[0].split(".").map { it.toIntOrNull() ?: 0 }
        val maxCore = maxOf(aNums.size, bNums.size)
        for (i in 0 until maxCore) {
            val x = aNums.getOrElse(i) { 0 }
            val y = bNums.getOrElse(i) { 0 }
            if (x != y) return x.compareTo(y)
        }

        val aPre = aParts.getOrNull(1)
        val bPre = bParts.getOrNull(1)
        if (aPre == null && bPre == null) return 0
        if (aPre == null) return 1   // stable > prerelease
        if (bPre == null) return -1  // prerelease < stable

        val aToks = aPre.split(".")
        val bToks = bPre.split(".")
        val maxPre = maxOf(aToks.size, bToks.size)
        for (i in 0 until maxPre) {
            val x = aToks.getOrNull(i) ?: return -1
            val y = bToks.getOrNull(i) ?: return 1
            val xi = x.toIntOrNull()
            val yi = y.toIntOrNull()
            val cmp = when {
                xi != null && yi != null -> xi.compareTo(yi)
                xi != null -> -1
                yi != null -> 1
                else -> x.compareTo(y)
            }
            if (cmp != 0) return cmp
        }
        return 0
    }
}
