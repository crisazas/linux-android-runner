package com.lar.runner.rootfs

import android.content.Context
import com.lar.runner.runtime.ExecutionMode
import java.io.ByteArrayOutputStream
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.nio.charset.StandardCharsets
import java.util.zip.GZIPInputStream

enum class DistroPreset(val id: String, val displayName: String) {
    ALPINE_FOOT("alpine-foot", "Alpine 3.21 + Foot Terminal (~16 MB)"),
    DEBIAN_TESTING("debian-testing", "Debian Testing ARM64 glibc (~30 MB)")
}

data class InstallProgress(val percent: Int, val message: String)

/**
 * Zero-config rootfs downloader and installer with per-mode storage isolation
 * (`rootfs-rootless` vs `rootfs-root`) so Root and Rootless modes never collide on UID ownership.
 */
class RootfsManager(private val context: Context) {
    companion object {
        private const val ALPINE_BRANCH = "v3.21"
        private const val ALPINE_VERSION = "3.21.3"
        private const val ARCH = "aarch64"
    }

    fun rootfsDirFor(mode: ExecutionMode): File {
        val name = if (mode == ExecutionMode.ROOT) "rootfs-root" else "rootfs-rootless"
        return File(context.filesDir, name)
    }

    fun isInstalled(mode: ExecutionMode): Boolean {
        val dir = rootfsDirFor(mode)
        // Avoid File.exists() on symlinks like /bin/sh -> /bin/busybox which are relative
        // to the virtual rootfs rather than Android's host root.
        return File(dir, "etc/alpine-release").isFile ||
            File(dir, "etc/debian_version").isFile ||
            File(dir, "bin/busybox").isFile ||
            File(dir, "usr/bin/dash").isFile ||
            File(dir, "usr/bin/bash").isFile
    }

    fun installPreset(
        mode: ExecutionMode,
        preset: DistroPreset,
        onProgress: (InstallProgress) -> Unit
    ): File {
        val rootfs = rootfsDirFor(mode)
        if (rootfs.exists()) {
            // In Root Mode, apt/dpkg creates root-owned directories inside rootfs-root that
            // the app UID cannot unlink with File.deleteRecursively(); clear cleanly via su first.
            if (mode == ExecutionMode.ROOT) {
                try {
                    val su = com.lar.runner.runtime.RuntimeLauncher(context).findSuBinary()?.absolutePath
                    if (su != null) {
                        val safePath = rootfs.absolutePath
                        if (safePath.endsWith("/rootfs-root")) {
                            val cleanCmd =
                                "for r in 1 2 3 4; do " +
                                    "mp=\$(awk '\$2 ~ /rootfs-root/ {print \$2}' /proc/mounts | awk '{print length, \$0}' | sort -rn | cut -d' ' -f2-); " +
                                    "[ -z \"\$mp\" ] && break; " +
                                    "for m in \$mp; do mount --make-rprivate \"\$m\" 2>/dev/null || true; umount -l \"\$m\" 2>/dev/null || true; done; " +
                                    "done; rm -rf '$safePath'"
                            ProcessBuilder(su, "--mount-master", "-c", cleanCmd).start().waitFor()
                        }
                    }
                } catch (_: Throwable) {
                }
            }
            rootfs.deleteRecursively()
        }
        rootfs.mkdirs()

        when (preset) {
            DistroPreset.ALPINE_FOOT -> installAlpineFoot(rootfs, onProgress)
            DistroPreset.DEBIAN_TESTING -> installDebianTesting(rootfs, onProgress)
        }

        writeCommonDefaults(rootfs)
        onProgress(InstallProgress(100, "Linux environment ready!"))
        return rootfs
    }

    /**
     * Installs Mesa Turnip (Freedreno KGSL Vulkan 1.4 ICD) into `<rootfs>/opt/turnip` for
     * Adreno GPUs (Qualcomm KGSL `/dev/kgsl-3d0`), together with lightweight SPIRV-Tools
     * compatibility shims and `/etc/ld.so.conf.d/turnip.conf`.
     */
    fun installTurnipKgsl(
        rootfs: File,
        nativeLibDir: File,
        onProgress: (InstallProgress) -> Unit
    ) {
        val stageUrl = "https://github.com/crisazas/OneOS/releases/download/v0.1.0-pre1/oneos-s25-stage-v0.1.0-pre1.tar.gz"
        onProgress(InstallProgress(10, "Downloading Mesa Turnip KGSL (Vulkan 1.4)…"))
        val conn = openHttp(stageUrl)
        val turnipRoot = File(rootfs, "opt/turnip").apply { mkdirs() }
        val libDir = File(turnipRoot, "lib").apply { mkdirs() }
        val icdDir = File(turnipRoot, "share/vulkan/icd.d").apply { mkdirs() }

        var extractedLib = false
        try {
            conn.inputStream.use { raw ->
                GZIPInputStream(raw).use { gzis ->
                    val hdr = ByteArray(512)
                    val buf = ByteArray(16384)
                    while (true) {
                        var r = 0
                        while (r < 512) {
                            val n = gzis.read(hdr, r, 512 - r)
                            if (n < 0) break
                            r += n
                        }
                        if (r < 512 || hdr.all { it.toInt() == 0 }) break

                        var end = 0
                        while (end < 100 && hdr[end].toInt() != 0) end++
                        val rawName = String(hdr, 0, end, StandardCharsets.UTF_8)
                            .removePrefix("./")
                            .removePrefix("/")
                        var size = 0L
                        for (i in 124 until 136) {
                            val b = hdr[i]
                            if (b in '0'.code.toByte()..'7'.code.toByte()) {
                                size = (size shl 3) + (b - '0'.code.toByte())
                            }
                        }

                        val targetFile: File? = when {
                            rawName.endsWith("libvulkan_freedreno.so") -> {
                                onProgress(InstallProgress(55, "Extracting libvulkan_freedreno.so (Turnip KGSL)…"))
                                File(libDir, "libvulkan_freedreno.so")
                            }
                            rawName.endsWith("freedreno_icd.aarch64.json") ->
                                File(icdDir, "freedreno_icd.aarch64.json")
                            else -> null
                        }

                        if (targetFile != null) {
                            targetFile.outputStream().use { out ->
                                var rem = size
                                while (rem > 0) {
                                    val chunk = minOf(rem, buf.size.toLong()).toInt()
                                    val n = gzis.read(buf, 0, chunk)
                                    if (n <= 0) break
                                    out.write(buf, 0, n)
                                    rem -= n
                                }
                            }
                            if (targetFile.name == "libvulkan_freedreno.so") {
                                targetFile.setExecutable(true, false)
                                targetFile.setReadable(true, false)
                                extractedLib = true
                            } else {
                                targetFile.setReadable(true, false)
                            }
                            val pad = (512 - (size % 512)) % 512
                            var skip = pad
                            while (skip > 0) {
                                val n = gzis.read(buf, 0, minOf(skip, buf.size.toLong()).toInt())
                                if (n <= 0) break
                                skip -= n
                            }
                        } else {
                            val padded = ((size + 511) / 512) * 512
                            var skip = padded
                            while (skip > 0) {
                                val n = gzis.read(buf, 0, minOf(skip, buf.size.toLong()).toInt())
                                if (n <= 0) break
                                skip -= n
                            }
                        }
                    }
                }
            }
        } finally {
            conn.disconnect()
        }

        if (!extractedLib) {
            error("libvulkan_freedreno.so was not found in Turnip stage archive")
        }

        onProgress(InstallProgress(85, "Configuring Vulkan ICD and SPIR-V compatibility shims…"))
        val icdFile = File(icdDir, "freedreno_icd.aarch64.json")
        icdFile.writeText(
            "{\n" +
                "    \"file_format_version\": \"1.0.1\",\n" +
                "    \"ICD\": {\n" +
                "        \"library_path\": \"/opt/turnip/lib/libvulkan_freedreno.so\",\n" +
                "        \"api_version\": \"1.4.363\",\n" +
                "        \"library_arch\": \"64\"\n" +
                "    }\n" +
                "}\n"
        )
        icdFile.setReadable(true, false)

        // Stage zero-dependency SPIRV-Tools stub for distros (e.g. Debian) that don't ship shared libSPIRV-Tools.so.
        val stubSrc = File(nativeLibDir, "liblar_spirv_stub.so")
        if (stubSrc.isFile) {
            for (soname in listOf("libSPIRV-Tools.so", "libSPIRV-Tools-opt.so")) {
                val dst = File(libDir, soname)
                stubSrc.copyTo(dst, overwrite = true)
                dst.setReadable(true, false)
                dst.setExecutable(true, false)
            }
        }

        val ldConfDir = File(rootfs, "etc/ld.so.conf.d").apply { mkdirs() }
        File(ldConfDir, "00-turnip.conf").apply {
            writeText("/opt/turnip/lib\n")
            setReadable(true, false)
        }
        onProgress(InstallProgress(100, "Mesa Turnip KGSL Vulkan 1.4 ready!"))
    }

    private fun installAlpineFoot(rootfs: File, onProgress: (InstallProgress) -> Unit) {
        val baseUrl = "https://dl-cdn.alpinelinux.org/alpine/$ALPINE_BRANCH"
        onProgress(InstallProgress(5, "Downloading Alpine $ALPINE_VERSION minirootfs..."))
        val miniBytes = httpGetBytes("$baseUrl/releases/$ARCH/alpine-minirootfs-$ALPINE_VERSION-$ARCH.tar.gz")

        onProgress(InstallProgress(18, "Extracting Alpine base rootfs..."))
        TarGzExtractor.extractTarGz(miniBytes, rootfs, isAlpineApk = false)

        onProgress(InstallProgress(26, "Resolving packages (foot + fonts + Wayland)..."))
        installAlpinePackages(
            rootfs,
            listOf("foot", "font-dejavu", "fontconfig", "ncurses-terminfo-base"),
            progressStart = 30,
            progressSpan = 65,
            onProgress = onProgress
        )

        writeFootDefaults(rootfs, isDebian = false)

        // Ensure a desktop entry exists for the native launcher
        val appsDir = File(rootfs, "usr/share/applications").apply { mkdirs() }
        val footDesktop = File(appsDir, "foot.desktop")
        if (!footDesktop.exists()) {
            footDesktop.writeText(
                "[Desktop Entry]\nType=Application\nName=Foot Terminal\n" +
                    "Comment=Fast native Wayland terminal\nExec=/usr/bin/foot /bin/sh\n" +
                    "Icon=foot\nCategories=System;TerminalEmulator;\n"
            )
        }
    }

    /**
     * Pure-Kotlin Alpine `.apk` resolver & extractor used both during initial bootstrap and
     * as a zero-root fallback when installing catalog packages into a Rootless Alpine rootfs.
     */
    fun installAlpinePackages(
        rootfs: File,
        seeds: List<String>,
        progressStart: Int = 10,
        progressSpan: Int = 85,
        onProgress: (InstallProgress) -> Unit
    ) {
        val baseUrl = "https://dl-cdn.alpinelinux.org/alpine/$ALPINE_BRANCH"
        onProgress(InstallProgress(progressStart, "Fetching Alpine $ALPINE_BRANCH package index..."))
        val pkgs = HashMap<String, ApkRecord>()
        val providers = HashMap<String, String>()
        for (repo in listOf("main", "community")) {
            val idxBytes = httpGetBytes("$baseUrl/$repo/$ARCH/APKINDEX.tar.gz")
            parseApkIndex(idxBytes, repo, pkgs, providers)
        }

        val resolved = resolveApkDeps(seeds, pkgs, providers)
        resolved.forEachIndexed { i, pkg ->
            val pct = progressStart + ((i * progressSpan) / resolved.size.coerceAtLeast(1))
            onProgress(InstallProgress(pct, "Installing ${pkg.name} (${i + 1}/${resolved.size})..."))
            val url = "$baseUrl/${pkg.repo}/$ARCH/${pkg.name}-${pkg.version}.apk"
            val apkBytes = httpGetBytes(url)
            TarGzExtractor.extractTarGz(apkBytes, rootfs, isAlpineApk = true)
        }
        if ("foot" in seeds) {
            writeFootDefaults(rootfs, isDebian = false)
        }
    }

    fun writeFootDefaults(rootfs: File, isDebian: Boolean) {
        val footCfgDir = File(rootfs, "root/.config/foot").apply { mkdirs() }
        val footIni = File(footCfgDir, "foot.ini")
        val needsUpgrade = footIni.isFile && !footIni.readText().contains("dpi-aware=")
        if (!footIni.exists() || needsUpgrade) {
            val colorSection = if (isDebian) "[colors-dark]" else "[colors]"
            footIni.writeText(
                "[main]\nfont=DejaVu Sans Mono:size=16\ndpi-aware=no\npad=10x8\ninitial-window-mode=maximized\n\n" +
                    "$colorSection\nbackground=121318\nforeground=e6edf3\n"
            )
        }
    }

    private fun installDebianTesting(rootfs: File, onProgress: (InstallProgress) -> Unit) {
        onProgress(InstallProgress(10, "Authenticating with Debian OCI registry..."))
        val tokenJson = String(
            httpGetBytes("https://auth.docker.io/token?service=registry.docker.io&scope=repository:library/debian:pull"),
            StandardCharsets.UTF_8
        )
        val token = Regex("\"token\"\\s*:\\s*\"([^\"]+)\"").find(tokenJson)?.groupValues?.get(1)
            ?: error("Failed to fetch registry token")

        onProgress(InstallProgress(20, "Fetching Debian testing-slim arm64 manifest..."))
        val auth = mapOf("Authorization" to "Bearer $token")
        val indexJson = String(
            httpGetBytes(
                "https://registry-1.docker.io/v2/library/debian/manifests/testing-slim",
                auth + ("Accept" to "application/vnd.oci.image.index.v1+json, application/vnd.docker.distribution.manifest.list.v2+json")
            ),
            StandardCharsets.UTF_8
        )

        val armDigest = extractArm64Digest(indexJson)
            ?: error("Could not locate linux/arm64 manifest for debian:testing-slim")

        val manifestJson = String(
            httpGetBytes(
                "https://registry-1.docker.io/v2/library/debian/manifests/$armDigest",
                auth + ("Accept" to "application/vnd.oci.image.manifest.v1+json, application/vnd.docker.distribution.manifest.v2+json")
            ),
            StandardCharsets.UTF_8
        )
        val layerDigest = Regex("\"layers\"\\s*:\\s*\\[\\s*\\{[^}]*\"digest\"\\s*:\\s*\"(sha256:[a-f0-9]+)\"")
            .find(manifestJson)?.groupValues?.get(1)
            ?: error("Could not locate rootfs layer digest")

        onProgress(InstallProgress(35, "Downloading Debian testing ARM64 (~30 MB)..."))
        val conn = openHttp(
            "https://registry-1.docker.io/v2/library/debian/blobs/$layerDigest",
            auth
        )
        conn.inputStream.use { stream ->
            onProgress(InstallProgress(65, "Extracting Debian testing ARM64 rootfs..."))
            TarGzExtractor.extractTarGzStream(stream, rootfs)
        }
    }

    private fun extractArm64Digest(indexJson: String): String? {
        val entries = indexJson.split("\"digest\"")
        for (part in entries.drop(1)) {
            if (part.contains("\"architecture\"") && part.contains("\"arm64\"")) {
                val m = Regex(":\\s*\"(sha256:[a-f0-9]+)\"").find(part)
                if (m != null) return m.groupValues[1]
            }
        }
        return null
    }

    private fun writeCommonDefaults(rootfs: File) {
        val etcDir = File(rootfs, "etc").apply { mkdirs() }
        File(etcDir, "resolv.conf").writeText("nameserver 8.8.8.8\nnameserver 1.1.1.1\n")
        File(rootfs, "tmp").mkdirs()
        File(rootfs, "root").mkdirs()

        // Configure apt to run downloads as root on Android kernels with
        // CONFIG_ANDROID_PARANOID_NETWORK (where _apt lacks AID_INET group 3003).
        val aptDir = File(etcDir, "apt")
        if (aptDir.isDirectory) {
            val confDir = File(aptDir, "apt.conf.d").apply { mkdirs() }
            File(confDir, "99android").writeText(
                "APT::Sandbox::User \"root\";\n" +
                    "Acquire::Check-Valid-Until \"false\";\n" +
                    "Acquire::By-Hash \"yes\";\n"
            )
            // Clear any pre-baked stale apt lists from the OCI image so the first apt-get update
            // fetches consistent InRelease + Packages hashes.
            File(rootfs, "var/lib/apt/lists").listFiles()?.forEach { it.deleteRecursively() }
        }

        val groupFile = File(etcDir, "group")
        if (groupFile.isFile) {
            val content = groupFile.readText()
            if (!content.contains(":3003:")) {
                groupFile.appendText("aid_inet:x:3003:root,_apt\n")
            }
        }

        // Default ALSA, PulseAudio, and hardware-VPU media configs.
        ensureAudioConfig(rootfs)
        ensureMediaConfig(rootfs)
    }

    fun ensureMediaConfig(rootfs: File) {
        val mpvDir = File(rootfs, "etc/mpv").apply { mkdirs() }
        val mpvConf = File(mpvDir, "mpv.conf")
        if (!mpvConf.exists()) {
            mpvConf.writeText(
                "# Hardware VPU decoding via Android MediaCodec VA-API + Turnip Vulkan\n" +
                    "hwdec=vaapi-copy\n" +
                    "vo=gpu\n" +
                    "gpu-api=vulkan\n" +
                    "ao=pulse,alsa\n"
            )
            mpvConf.setReadable(true, false)
        }
    }

    fun ensureAudioConfig(rootfs: File) {
        val etcDir = File(rootfs, "etc").apply { mkdirs() }
        val asound = File(etcDir, "asound.conf")
        if (!asound.exists()) {
            asound.writeText(
                "pcm.!default {\n" +
                    "    type plug\n" +
                    "    slave {\n" +
                    "        pcm \"lar_pipe\"\n" +
                    "        rate 48000\n" +
                    "        channels 2\n" +
                    "        format S16_LE\n" +
                    "    }\n" +
                    "}\n" +
                    "pcm.lar_pipe {\n" +
                    "    type file\n" +
                    "    slave.pcm \"null\"\n" +
                    "    file \"/run/lar/audio-pipe\"\n" +
                    "    format \"raw\"\n" +
                    "}\n"
            )
            asound.setReadable(true, false)
        }
        val pulseDir = File(etcDir, "pulse").apply { mkdirs() }
        val larPa = File(pulseDir, "lar.pa")
        if (!larPa.exists()) {
            larPa.writeText(
                "load-module module-native-protocol-unix auth-anonymous=1 socket=/run/lar/pulse-native\n" +
                    "load-module module-pipe-sink sink_name=android_aaudio file=/run/lar/audio-pipe " +
                    "format=s16le rate=48000 channels=2 use_system_clock_for_timing=yes\n" +
                    "set-default-sink android_aaudio\n"
            )
            larPa.setReadable(true, false)
        }
    }

    private data class ApkRecord(
        val repo: String,
        val name: String,
        val version: String,
        val deps: List<String>,
        val provides: List<String>
    )

    private fun parseApkIndex(
        gzBytes: ByteArray,
        repo: String,
        pkgs: MutableMap<String, ApkRecord>,
        providers: MutableMap<String, String>
    ) {
        val indexText = extractFileFromTarGz(gzBytes, "APKINDEX") ?: return
        for (block in indexText.trim().split("\n\n")) {
            var name: String? = null
            var ver: String? = null
            var deps: List<String> = emptyList()
            var provs: List<String> = emptyList()
            for (line in block.lines()) {
                if (line.length < 2 || line[1] != ':') continue
                val v = line.substring(2)
                when (line[0]) {
                    'P' -> name = v
                    'V' -> ver = v
                    'D' -> deps = v.split(' ').filter { it.isNotEmpty() }
                    'p' -> provs = v.split(' ').filter { it.isNotEmpty() }
                }
            }
            if (name != null && ver != null) {
                pkgs[name] = ApkRecord(repo, name, ver, deps, provs)
                providers.putIfAbsent(name, name)
                for (p in provs) {
                    val sym = p.split('=', '>', '<', '~').first()
                    providers.putIfAbsent(sym, name)
                }
            }
        }
    }

    private fun resolveApkDeps(
        seeds: List<String>,
        pkgs: Map<String, ApkRecord>,
        providers: Map<String, String>
    ): List<ApkRecord> {
        val skipBase = setOf("alpine-baselayout", "alpine-keys", "apk-tools", "busybox", "musl")
        val seen = HashSet<String>()
        val result = ArrayList<ApkRecord>()
        val queue = ArrayDeque(seeds)
        while (queue.isNotEmpty()) {
            val raw = queue.removeFirst()
            if (raw.startsWith("!")) continue
            val key = raw.split('=', '>', '<', '~').first()
            val pkgName = if (pkgs.containsKey(key)) key else providers[key]
            if (pkgName == null || !seen.add(pkgName)) continue
            if (pkgName in skipBase) continue
            val rec = pkgs[pkgName] ?: continue
            result.add(rec)
            for (d in rec.deps) queue.addLast(d)
        }
        return result
    }

    private fun extractFileFromTarGz(gzBytes: ByteArray, targetName: String): String? {
        GZIPInputStream(gzBytes.inputStream()).use { gzis ->
            val hdr = ByteArray(512)
            while (true) {
                var r = 0
                while (r < 512) {
                    val n = gzis.read(hdr, r, 512 - r)
                    if (n < 0) return null
                    r += n
                }
                if (hdr.all { it.toInt() == 0 }) return null
                var end = 0
                while (end < 100 && hdr[end].toInt() != 0) end++
                val name = String(hdr, 0, end, StandardCharsets.UTF_8)
                var size = 0L
                for (i in 124 until 136) {
                    val b = hdr[i]
                    if (b in '0'.code.toByte()..'7'.code.toByte()) {
                        size = (size shl 3) + (b - '0'.code.toByte())
                    }
                }
                if (name == targetName) {
                    val out = ByteArray(size.toInt())
                    var off = 0
                    while (off < out.size) {
                        val n = gzis.read(out, off, out.size - off)
                        if (n <= 0) break
                        off += n
                    }
                    return String(out, StandardCharsets.UTF_8)
                }
                val padded = ((size + 511) / 512) * 512
                var skip = padded
                val scratch = ByteArray(4096)
                while (skip > 0) {
                    val n = gzis.read(scratch, 0, minOf(skip, scratch.size.toLong()).toInt())
                    if (n <= 0) break
                    skip -= n
                }
            }
        }
    }

    private fun openHttp(urlStr: String, headers: Map<String, String> = emptyMap()): HttpURLConnection {
        var current = urlStr
        repeat(6) {
            val conn = (URL(current).openConnection() as HttpURLConnection).apply {
                connectTimeout = 20_000
                readTimeout = 60_000
                instanceFollowRedirects = false
                for ((k, v) in headers) setRequestProperty(k, v)
            }
            val code = conn.responseCode
            if (code in 300..399) {
                val loc = conn.getHeaderField("Location") ?: error("Redirect without Location")
                conn.disconnect()
                current = loc
                // Do not forward Docker bearer auth to S3/Cloudflare CDN redirect target
                if (!current.contains("registry-1.docker.io")) {
                    return openHttp(current, emptyMap())
                }
            } else if (code in 200..299) {
                return conn
            } else {
                error("HTTP $code fetching $current")
            }
        }
        error("Too many redirects fetching $urlStr")
    }

    private fun httpGetBytes(urlStr: String, headers: Map<String, String> = emptyMap()): ByteArray {
        val conn = openHttp(urlStr, headers)
        return try {
            val out = ByteArrayOutputStream()
            conn.inputStream.use { it.copyTo(out) }
            out.toByteArray()
        } finally {
            conn.disconnect()
        }
    }
}
