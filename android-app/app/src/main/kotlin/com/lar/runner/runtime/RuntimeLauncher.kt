package com.lar.runner.runtime

import android.content.Context
import android.util.Log
import com.lar.runner.wayland.WaylandBridge
import java.io.BufferedReader
import java.io.File
import java.io.InputStreamReader

enum class ExecutionMode(val cliValue: String) {
    ROOTLESS("rootless"),
    ROOT("root")
}

enum class RootStatus {
    GRANTED,
    SU_PRESENT_NOT_GRANTED,
    UNAVAILABLE
}

data class CommandResult(val exitCode: Int, val output: String)

class RuntimeLauncher(private val context: Context) {
    companion object {
        private const val TAG = "RuntimeLauncher"
        @Volatile
        private var rootlessPulseProcess: Process? = null

        @Volatile
        private var virglServerProcess: Process? = null

        @Volatile
        private var glesServerProcess: Process? = null

        fun stopRootlessPulseAudio() {
            val p = rootlessPulseProcess
            rootlessPulseProcess = null
            if (p != null && p.isAlive) {
                try {
                    p.destroy()
                    val deadline = System.currentTimeMillis() + 300L
                    while (p.isAlive && System.currentTimeMillis() < deadline) {
                        Thread.sleep(20)
                    }
                    if (p.isAlive) p.destroyForcibly()
                } catch (_: Throwable) {
                }
            }
        }

        fun stopGlesServer(runDir: File? = null) {
            val p = glesServerProcess
            glesServerProcess = null
            if (p != null && p.isAlive) {
                try {
                    p.destroy()
                    val deadline = System.currentTimeMillis() + 300L
                    while (p.isAlive && System.currentTimeMillis() < deadline) {
                        Thread.sleep(20)
                    }
                    if (p.isAlive) p.destroyForcibly()
                } catch (_: Throwable) {
                }
            }
            if (runDir != null) {
                File(runDir, "lar-gles.sock").delete()
            }
        }

        fun stopVirglServer(runDir: File? = null) {
            stopGlesServer(runDir)
            val p = virglServerProcess
            virglServerProcess = null
            if (p != null && p.isAlive) {
                try {
                    p.destroy()
                    val deadline = System.currentTimeMillis() + 300L
                    while (p.isAlive && System.currentTimeMillis() < deadline) {
                        Thread.sleep(20)
                    }
                    if (p.isAlive) p.destroyForcibly()
                } catch (_: Throwable) {
                }
            }
            if (runDir != null) {
                File(runDir, "virgl-vtest").delete()
            }
        }
    }

    val nativeLibDir: File
        get() = File(context.applicationInfo.nativeLibraryDir)

    val coreRuntimeBin: File
        get() = File(nativeLibDir, "libcore_runtime.so")

    val execShimSo: File
        get() = File(nativeLibDir, "liblar_exec_shim.so")

    val vaapiDriverSo: File
        get() = File(nativeLibDir, "liblar_vaapi_drv.so")

    val zinkWsiSo: File
        get() = File(nativeLibDir, "liblar_zink_wsi.so")

    val virglServerBin: File
        get() = File(nativeLibDir, "libvirgl_server.so")

    val glesServerBin: File
        get() = File(nativeLibDir, "liblar_gles_server.so")

    val guestEglSo: File
        get() = File(nativeLibDir, "liblar_guest_egl.so")

    val guestGlesv2So: File
        get() = File(nativeLibDir, "liblar_guest_glesv2.so")

    val guestWlEglSo: File
        get() = File(nativeLibDir, "liblar_guest_wl_egl.so")

    fun currentGpuBackendOverride(): GpuBackendOverride {
        val prefs = context.getSharedPreferences(
            com.lar.runner.WaylandWindowActivity.UI_PREFS,
            Context.MODE_PRIVATE
        )
        return GpuBackendOverride.fromPref(prefs.getString(GpuBackendOverride.PREF_KEY, null))
    }

    val defaultRootfsDir: File
        get() = File(context.filesDir, "rootfs")

    val waylandRunDir: File
        get() = File(context.filesDir, "run").apply { mkdirs() }

    /**
     * Stages the universal libc-free VA-API driver (`lar_drv_video.so`) into the shared
     * app runtime directory (`/run/lar` in Root Mode, `<runDir>` in Rootless Mode) so
     * `LIBVA_DRIVER_NAME=lar` works across every Linux distro without mutating `/usr/lib`.
     */
    fun ensureVaapiDriverStaged(): Boolean {
        val src = vaapiDriverSo
        if (!src.isFile) return false
        val dst = File(waylandRunDir, "lar_drv_video.so")
        return try {
            val srcBytes = src.readBytes()
            val needsCopy = !dst.isFile ||
                dst.length() != srcBytes.size.toLong() ||
                !dst.readBytes().contentEquals(srcBytes)
            if (needsCopy) {
                val tmp = File(waylandRunDir, "lar_drv_video.so.tmp")
                tmp.writeBytes(srcBytes)
                tmp.setReadable(true, false)
                tmp.setExecutable(true, false)
                if (!tmp.renameTo(dst)) {
                    dst.delete()
                    tmp.renameTo(dst)
                }
            }
            dst.setReadable(true, false)
            dst.setExecutable(true, false)
            true
        } catch (t: Throwable) {
            Log.w(TAG, "Failed to stage VA-API driver: ${t.message}")
            false
        }
    }

    /**
     * Stages the Mesa Zink Wayland WSI presentation bridge (`liblar_zink_wsi.so`) into the shared
     * runtime directory so OpenGL/EGL apps (Firefox Hardware WebRender, WebGL, GTK3, SDL) present
     * Turnip GPU frames on KGSL devices without a kernel DRM render node.
     */
    fun ensureZinkWsiStaged(): Boolean {
        val src = zinkWsiSo
        if (!src.isFile) return false
        val dst = File(waylandRunDir, "liblar_zink_wsi.so")
        return try {
            val srcBytes = src.readBytes()
            val needsCopy = !dst.isFile ||
                dst.length() != srcBytes.size.toLong() ||
                !dst.readBytes().contentEquals(srcBytes)
            if (needsCopy) {
                val tmp = File(waylandRunDir, "liblar_zink_wsi.so.tmp")
                tmp.writeBytes(srcBytes)
                tmp.setReadable(true, false)
                tmp.setExecutable(true, false)
                if (!tmp.renameTo(dst)) {
                    dst.delete()
                    tmp.renameTo(dst)
                }
            }
            dst.setReadable(true, false)
            dst.setExecutable(true, false)
            true
        } catch (t: Throwable) {
            Log.w(TAG, "Failed to stage Zink WSI bridge: ${t.message}")
            false
        }
    }

    /**
     * Ensures the built-in universal VirGL hardware GPU server (`libvirgl_server.so`) is
     * listening on `<runDir>/virgl-vtest` so Mesa `GALLIUM_DRIVER=virpipe` bridges Linux
     * OpenGL/GLES/WebRender/WebGL onto Android's native Mali/Xclipse/PowerVR/Adreno GPU.
     */
    fun ensureVirglServerRunning(): Boolean {
        val bin = virglServerBin
        if (!bin.isFile) return false
        val sock = File(waylandRunDir, "virgl-vtest")
        val existing = virglServerProcess
        if (existing != null && existing.isAlive && sock.exists()) {
            return true
        }
        stopVirglServer(waylandRunDir)
        return try {
            sock.delete()
            val devNull = File("/dev/null")
            val pb = ProcessBuilder(
                bin.absolutePath,
                "--use-egl-surfaceless",
                "--use-gles",
                "--venus",
                "--socket-path",
                sock.absolutePath
            )
            pb.environment()["LAR_AHB_SOCK"] = File(waylandRunDir, "lar-ahb.sock").absolutePath
            val proc = pb
                .redirectOutput(ProcessBuilder.Redirect.to(devNull))
                .redirectError(ProcessBuilder.Redirect.to(devNull))
                .start()
            virglServerProcess = proc
            val deadline = System.currentTimeMillis() + 1000L
            while (!sock.exists() && proc.isAlive && System.currentTimeMillis() < deadline) {
                Thread.sleep(20)
            }
            if (sock.exists() && proc.isAlive) {
                sock.setReadable(true, false)
                sock.setWritable(true, false)
                Log.i(TAG, "VirGL hardware GPU server listening at ${sock.absolutePath}")
                true
            } else {
                Log.w(TAG, "VirGL server failed to bind ${sock.absolutePath}")
                stopVirglServer(waylandRunDir)
                false
            }
        } catch (t: Throwable) {
            Log.w(TAG, "Failed to start VirGL server: ${t.message}")
            stopVirglServer(waylandRunDir)
            false
        }
    }

    /**
     * Stages the direct native GLES3 / EGL pass-through client libraries (`libEGL.so.1`,
     * `libGLESv2.so.2`, `libwayland-egl.so.1`) into `<rootfs>/opt/lar-gles/` so guest apps
     * bypass Mesa Gallium/TGSI/VirGL translation and talk directly to Android's native
     * EGL/GLES 3.2 driver over a lock-free 8 MiB memfd ring buffer + AFBC zero-copy AHBs.
     */
    fun ensureGlesBridgeStaged(rootfs: File): Boolean {
        if (!glesServerBin.isFile || !guestEglSo.isFile || !guestGlesv2So.isFile || !guestWlEglSo.isFile) {
            return false
        }
        return try {
            val dir = File(rootfs, "opt/lar-gles")
            dir.mkdirs()
            val files = listOf(
                guestEglSo to "libEGL.so.1",
                guestGlesv2So to "libGLESv2.so.2",
                guestWlEglSo to "libwayland-egl.so.1"
            )
            for ((src, dstName) in files) {
                val dst = File(dir, dstName)
                val needsCopy = if (!dst.isFile || dst.length() != src.length()) {
                    true
                } else {
                    !src.readBytes().contentEquals(dst.readBytes())
                }
                if (needsCopy) {
                    val tmp = File(dir, ".$dstName.tmp")
                    src.inputStream().use { input ->
                        tmp.outputStream().use { output -> input.copyTo(output) }
                    }
                    tmp.setReadable(true, false)
                    tmp.setExecutable(true, false)
                    if (!tmp.renameTo(dst)) {
                        dst.delete()
                        tmp.renameTo(dst)
                    }
                }
                dst.setReadable(true, false)
                dst.setExecutable(true, false)
            }
            val links = listOf(
                "libEGL.so" to "libEGL.so.1",
                "libGLESv2.so" to "libGLESv2.so.2",
                "libGL.so.1" to "libGLESv2.so.2",
                "libGL.so" to "libGLESv2.so.2",
                "libwayland-egl.so" to "libwayland-egl.so.1"
            )
            for ((linkName, targetName) in links) {
                val linkFile = File(dir, linkName)
                if (!linkFile.exists()) {
                    try {
                        android.system.Os.symlink(targetName, linkFile.absolutePath)
                    } catch (_: Throwable) {
                    }
                }
            }
            true
        } catch (t: Throwable) {
            Log.w(TAG, "Failed to stage native GLES3 bridge: ${t.message}")
            false
        }
    }

    /**
     * Ensures the native Android Bionic GLES3 pass-through server (`liblar_gles_server.so`)
     * is listening on `<runDir>/lar-gles.sock` and connected to `lar-ahb.sock`.
     */
    fun ensureGlesServerRunning(): Boolean {
        val bin = glesServerBin
        if (!bin.isFile) return false
        val sock = File(waylandRunDir, "lar-gles.sock")
        val existing = glesServerProcess
        if (existing != null && existing.isAlive && sock.exists()) {
            return true
        }
        stopGlesServer(waylandRunDir)
        return try {
            sock.delete()
            val devNull = File("/dev/null")
            val pb = ProcessBuilder(
                bin.absolutePath,
                "--socket-path",
                sock.absolutePath
            )
            pb.environment()["LAR_AHB_SOCK"] = File(waylandRunDir, "lar-ahb.sock").absolutePath
            val proc = pb
                .redirectOutput(ProcessBuilder.Redirect.to(devNull))
                .redirectError(ProcessBuilder.Redirect.to(devNull))
                .start()
            glesServerProcess = proc
            val deadline = System.currentTimeMillis() + 1000L
            while (!sock.exists() && proc.isAlive && System.currentTimeMillis() < deadline) {
                Thread.sleep(20)
            }
            if (sock.exists() && proc.isAlive) {
                sock.setReadable(true, false)
                sock.setWritable(true, false)
                Log.i(TAG, "Native GLES3 server listening at ${sock.absolutePath}")
                true
            } else {
                Log.w(TAG, "Native GLES3 server failed to bind ${sock.absolutePath}")
                stopGlesServer(waylandRunDir)
                false
            }
        } catch (t: Throwable) {
            Log.w(TAG, "Failed to start native GLES3 server: ${t.message}")
            stopGlesServer(waylandRunDir)
            false
        }
    }

    /**
     * Ensures Firefox ESR has system-wide GPU WebRender / WebGL / VA-API prefs enabled
     * when hardware GPU acceleration (Turnip+Zink or VirGL) is active.
     */
    private fun ensureFirefoxGpuPrefs(mode: ExecutionMode, rootfs: File, gpuBackend: ActiveGpuBackend) {
        val prefDir = File(rootfs, "etc/firefox-esr")
        if (!prefDir.isDirectory) return
        val prefFile = File(prefDir, "99-lar-gpu.js")
        val content = when (gpuBackend) {
            ActiveGpuBackend.TURNIP_ZINK -> {
                "// Managed by Linux Runner: enable Turnip + Zink Hardware WebRender, WebGL, and MediaCodec VA-API.\n" +
                    "pref(\"gfx.webrender.all\", true);\n" +
                    "pref(\"gfx.webrender.software\", false);\n" +
                    "pref(\"gfx.webrender.max-partial-present-rects\", 0);\n" +
                    "pref(\"webgl.force-enabled\", true);\n" +
                    "pref(\"layers.acceleration.force-enabled\", true);\n" +
                    "pref(\"media.ffmpeg.vaapi.enabled\", true);\n"
            }
            ActiveGpuBackend.VIRGL_GLES -> {
                val nativeGlesActive = glesServerBin.isFile && guestEglSo.isFile
                if (nativeGlesActive) {
                    // Direct Native GLES3 / EGL Pass-Through Bridge:
                    // - Full multi-thread safety (per-thread 8 MiB memfd ring buffers)
                    // - Native EGL_KHR_gl_texture_2D_image + GL_OES_EGL_image unlocks Firefox
                    //   WebGL SurfaceFactory_EGLImage (eliminating 1024x1024 glReadPixels!)
                    "// Managed by Linux Runner: Native GLES3 Bridge Hardware WebRender, Zero-Copy EGLImage WebGL, and MediaCodec VA-API.\n" +
                        "pref(\"gfx.webrender.all\", true);\n" +
                        "pref(\"gfx.webrender.software\", false);\n" +
                        "pref(\"gfx.webrender.max-partial-present-rects\", 0);\n" +
                        "pref(\"webgl.force-enabled\", true);\n" +
                        "pref(\"webgl.enable-egl-image\", true);\n" +
                        "pref(\"widget.dmabuf.webgl.enabled\", false);\n" +
                        "pref(\"webgl.use-canvas-render-thread\", true);\n" +
                        "pref(\"webgl.threadsafe-gl.force-disabled\", false);\n" +
                        "pref(\"gfx.canvas.accelerated\", false);\n" +
                        "pref(\"layers.acceleration.force-enabled\", true);\n" +
                        "pref(\"media.ffmpeg.vaapi.enabled\", true);\n"
                } else {
                    // Fallback: Upstream Mesa virgl_vtest_winsys shares one unlocked Unix socket per EGLDisplay.
                    "// Managed by Linux Runner: enable VirGL Hardware WebRender, thread-safe WebGL, and MediaCodec VA-API.\n" +
                        "pref(\"gfx.webrender.all\", true);\n" +
                        "pref(\"gfx.webrender.software\", false);\n" +
                        "pref(\"gfx.webrender.max-partial-present-rects\", 0);\n" +
                        "pref(\"webgl.force-enabled\", true);\n" +
                        "pref(\"webgl.use-canvas-render-thread\", false);\n" +
                        "pref(\"webgl.threadsafe-gl.force-disabled\", true);\n" +
                        "pref(\"gfx.canvas.accelerated\", false);\n" +
                        "pref(\"layers.acceleration.force-enabled\", true);\n" +
                        "pref(\"media.ffmpeg.vaapi.enabled\", true);\n"
                }
            }
            ActiveGpuBackend.SOFTWARE -> {
                "// Managed by Linux Runner: software WebRender fallback (GPU paused).\n" +
                    "pref(\"gfx.webrender.all\", false);\n" +
                    "pref(\"gfx.webrender.software\", true);\n"
            }
        }
        try {
            if (prefFile.isFile && prefFile.readText() == content) return
            prefFile.writeText(content)
            prefFile.setReadable(true, false)
        } catch (_: Throwable) {
            if (mode == ExecutionMode.ROOT) {
                val su = findSuBinary() ?: return
                try {
                    val tmp = File(waylandRunDir, "99-lar-gpu.js")
                    tmp.writeText(content)
                    tmp.setReadable(true, false)
                    val cmd = "cp ${shellQuote(tmp.absolutePath)} ${shellQuote(prefFile.absolutePath)} && chmod 644 ${shellQuote(prefFile.absolutePath)}"
                    ProcessBuilder(su.absolutePath, "-c", cmd).start().waitFor(1500L, java.util.concurrent.TimeUnit.MILLISECONDS)
                    tmp.delete()
                } catch (_: Throwable) {
                }
            }
        }
    }

    fun findSuBinary(): File? {
        val candidates = listOf(
            "/system/bin/su",
            "/system/xbin/su",
            "/sbin/su",
            "/debug_ramdisk/su",
            "/su/bin/su"
        )
        return candidates.map { File(it) }.firstOrNull { it.exists() }
    }

    fun isRootAvailable(): Boolean = findSuBinary() != null

    fun checkRootStatus(): RootStatus {
        val su = findSuBinary() ?: return RootStatus.UNAVAILABLE
        return try {
            val proc = ProcessBuilder(su.absolutePath, "-c", "id")
                .redirectErrorStream(true)
                .start()
            val out = proc.inputStream.bufferedReader().readText()
            val code = proc.waitFor()
            if (code == 0 && out.contains("uid=0")) {
                RootStatus.GRANTED
            } else {
                RootStatus.SU_PRESENT_NOT_GRANTED
            }
        } catch (_: Throwable) {
            RootStatus.SU_PRESENT_NOT_GRANTED
        }
    }

    fun buildProcessBuilder(
        mode: ExecutionMode,
        rootfs: File,
        guestCommand: List<String>,
        enableWayland: Boolean,
        verbose: Boolean = false,
        storageShare: StorageShareMode = StorageShareMode.READ_ONLY,
        enableTurnip: Boolean = true
    ): ProcessBuilder {
        require(coreRuntimeBin.exists()) {
            "Missing native runtime binary: ${coreRuntimeBin.absolutePath}"
        }

        val args = mutableListOf<String>()
        if (mode == ExecutionMode.ROOT) {
            val suPath = findSuBinary()?.absolutePath ?: "su"
            // --mount-master (supported by both KernelSU and Magisk) enters the global
            // mount namespace before core-runtime immediately isolates with unshare(CLONE_NEWNS).
            args += listOf(suPath, "--mount-master", "-c")
            val inner = buildCoreRuntimeArgs(
                mode, rootfs, guestCommand, enableWayland, verbose, storageShare, enableTurnip
            ).joinToString(" ") { shellQuote(it) }
            args += inner
        } else {
            args += buildCoreRuntimeArgs(
                mode, rootfs, guestCommand, enableWayland, verbose, storageShare, enableTurnip
            )
        }

        Log.i(TAG, "Launching (${mode.cliValue}): ${args.joinToString(" ")}")
        return ProcessBuilder(args).redirectErrorStream(true)
    }

    private fun buildCoreRuntimeArgs(
        mode: ExecutionMode,
        rootfs: File,
        guestCommand: List<String>,
        enableWayland: Boolean,
        verbose: Boolean,
        storageShare: StorageShareMode,
        enableTurnip: Boolean
    ): List<String> {
        val args = mutableListOf(coreRuntimeBin.absolutePath)
        if (verbose) args += "-v"
        args += listOf("--mode", mode.cliValue)
        args += listOf("--rootfs", rootfs.absolutePath)

        if (mode == ExecutionMode.ROOTLESS && execShimSo.exists()) {
            args += listOf("--exec-shim", execShimSo.absolutePath)
        }

        if (storageShare != StorageShareMode.OFF) {
            val hostStorage = DeviceProfile.resolveHostAndroidStorage(mode)
            if (hostStorage != null) {
                val roSuffix = if (storageShare == StorageShareMode.READ_ONLY) ":ro" else ""
                args += listOf("--bind", "${hostStorage.absolutePath}:/mnt/android$roSuffix")
            }
        }

        val runDir = waylandRunDir.absolutePath
        val vaapiStaged = ensureVaapiDriverStaged()
        val zinkWsiStaged = ensureZinkWsiStaged()
        val guestRunDir = if (mode == ExecutionMode.ROOTLESS) runDir else "/run/lar"
        val isGlibc = File(rootfs, "etc/debian_version").isFile
        val virglReady = isGlibc && virglServerBin.isFile
        val glesReady = isGlibc && glesServerBin.isFile && guestEglSo.isFile
        val gpuOverride = currentGpuBackendOverride()
        val gpuBackend = DeviceProfile.resolveActiveGpuBackend(
            rootfs = rootfs,
            enableGpu = enableTurnip,
            virglServerAvailable = virglReady,
            glesServerAvailable = glesReady,
            overrideMode = gpuOverride
        )
        val glesBridgeStaged = if (gpuBackend == ActiveGpuBackend.VIRGL_GLES && glesReady && enableWayland) {
            ensureGlesBridgeStaged(rootfs)
        } else {
            false
        }
        val virglGuestSock = if (gpuBackend == ActiveGpuBackend.VIRGL_GLES && virglReady && enableWayland) {
            // In Rootless Mode, lar_exec_shim.c maps `/run/lar/<name>` to `$LAR_RUN_DIR/<name>`.
            "/run/lar/virgl-vtest"
        } else {
            null
        }

        if (enableWayland) {
            val effectiveGpuBackend = when {
                gpuBackend == ActiveGpuBackend.TURNIP_ZINK && zinkWsiStaged && isGlibc -> ActiveGpuBackend.TURNIP_ZINK
                gpuBackend == ActiveGpuBackend.VIRGL_GLES && (glesBridgeStaged || virglGuestSock != null) -> ActiveGpuBackend.VIRGL_GLES
                else -> ActiveGpuBackend.SOFTWARE
            }
            ensureFirefoxGpuPrefs(mode, rootfs, effectiveGpuBackend)
            if (mode == ExecutionMode.ROOTLESS) {
                // Bind both same-path (`$runDir:$runDir`) for raw-syscall clients (VA-API VPU,
                // Wayland SHM) and `/run/lar` so shared configs (`/etc/pulse/lar.pa`, `/etc/asound.conf`)
                // work identically in Rootless and Root modes.
                args += listOf("--bind", "$runDir:$runDir")
                args += listOf("--bind", "$runDir:/run/lar")
                args += listOf("--env", "LAR_RUN_DIR=$runDir")
                args += listOf("--env", "XDG_RUNTIME_DIR=$runDir")
                args += listOf("--env", "LAR_AUDIO_SOCKET=$runDir/audio-pcm")
                args += listOf("--env", "PULSE_SERVER=unix:$runDir/pulse-native")
            } else {
                args += listOf("--bind", "$runDir:/run/lar")
                args += listOf("--env", "XDG_RUNTIME_DIR=/run/lar")
                args += listOf("--env", "LAR_AUDIO_SOCKET=/run/lar/audio-pcm")
                args += listOf("--env", "PULSE_SERVER=unix:/run/lar/pulse-native")
            }
            args += listOf("--env", "WAYLAND_DISPLAY=wayland-0")
            if (vaapiStaged) {
                args += listOf("--env", "LIBVA_DRIVER_NAME=lar")
                args += listOf("--env", "LIBVA_DRIVERS_PATH=$guestRunDir")
                args += listOf("--env", "LAR_VPU_SOCKET=$guestRunDir/vpu-codec")
            }
            if ((gpuBackend == ActiveGpuBackend.TURNIP_ZINK || (gpuBackend == ActiveGpuBackend.VIRGL_GLES && !glesBridgeStaged)) &&
                zinkWsiStaged && isGlibc
            ) {
                args += listOf("--env", "LD_PRELOAD=$guestRunDir/liblar_zink_wsi.so")
            }
            if (glesBridgeStaged) {
                args += listOf("--env", "LD_LIBRARY_PATH=/opt/lar-gles")
                args += listOf("--env", "LAR_GLES_SOCK=/run/lar/lar-gles.sock")
            }
            for ((k, v) in DeviceProfile.universalGuestEnv(
                rootfs = rootfs,
                enableGpu = enableTurnip,
                guestCommand = guestCommand,
                virglSocketGuestPath = virglGuestSock,
                glesServerAvailable = glesBridgeStaged,
                overrideMode = gpuOverride
            )) {
                args += listOf("--env", "$k=$v")
            }
        } else {
            // Bind runtime dir for CLI tools too so `vainfo` and `ffmpeg -hwaccel vaapi` work
            // whenever the VPU bridge is running.
            if (vaapiStaged) {
                args += listOf("--bind", "$runDir:$guestRunDir")
                if (mode == ExecutionMode.ROOTLESS) {
                    args += listOf("--bind", "$runDir:/run/lar")
                    args += listOf("--env", "LAR_RUN_DIR=$runDir")
                }
                args += listOf("--env", "LIBVA_DRIVER_NAME=lar")
                args += listOf("--env", "LIBVA_DRIVERS_PATH=$guestRunDir")
                args += listOf("--env", "LAR_VPU_SOCKET=$guestRunDir/vpu-codec")
            }
            // CLI commands still need GLIBC_TUNABLES to avoid SYS_rseq SIGSYS under Zygote,
            // plus Turnip env if installed so `vulkaninfo` works from CLI tests too.
            for ((k, v) in DeviceProfile.universalGuestEnv(rootfs, enableTurnip, guestCommand)) {
                args += listOf("--env", "$k=$v")
            }
        }

        args += "--"
        args += guestCommand
        return args
    }

    fun runBlocking(
        mode: ExecutionMode,
        rootfs: File,
        guestCommand: List<String>,
        enableWayland: Boolean = false,
        verbose: Boolean = true,
        storageShare: StorageShareMode = StorageShareMode.READ_ONLY,
        enableTurnip: Boolean = true
    ): CommandResult {
        val proc = buildProcessBuilder(
            mode, rootfs, guestCommand, enableWayland, verbose, storageShare, enableTurnip
        ).start()
        val sb = StringBuilder()
        BufferedReader(InputStreamReader(proc.inputStream)).use { reader ->
            var line: String?
            while (reader.readLine().also { line = it } != null) {
                sb.append(line).append('\n')
            }
        }
        val code = proc.waitFor()
        return CommandResult(code, sb.toString())
    }

    fun launchGuiAsync(
        mode: ExecutionMode,
        rootfs: File,
        guestCommand: List<String>,
        screenWidth: Int,
        screenHeight: Int,
        storageShare: StorageShareMode = StorageShareMode.READ_ONLY,
        enableTurnip: Boolean = true,
        onLog: (String) -> Unit
    ): Process {
        WaylandBridge.ensureStarted(context, screenWidth, screenHeight)
        val rootfsMgr = com.lar.runner.rootfs.RootfsManager(context)
        rootfsMgr.ensureAudioConfig(rootfs)
        rootfsMgr.ensureMediaConfig(rootfs)
        if (File(rootfs, "usr/bin/foot").isFile) {
            rootfsMgr.writeFootDefaults(rootfs, isDebian = File(rootfs, "etc/debian_version").isFile)
        }
        val isGlibc = File(rootfs, "etc/debian_version").isFile
        val gpuBackend = DeviceProfile.resolveActiveGpuBackend(
            rootfs = rootfs,
            enableGpu = enableTurnip,
            virglServerAvailable = isGlibc && virglServerBin.isFile,
            glesServerAvailable = isGlibc && glesServerBin.isFile && guestEglSo.isFile,
            overrideMode = currentGpuBackendOverride()
        )
        if (gpuBackend == ActiveGpuBackend.VIRGL_GLES) {
            ensureVirglServerRunning()
            ensureGlesServerRunning()
        }
        // Auto-start PulseAudio daemon routed to Android AAudio if installed in the rootfs.
        val pulseBin = File(rootfs, "usr/bin/pulseaudio")
        val pulseSock = File(waylandRunDir, "pulse-native")
        if (pulseBin.isFile && !pulseSock.exists()) {
            try {
                val devNull = File("/dev/null")
                if (mode == ExecutionMode.ROOT) {
                    val paProc = buildProcessBuilder(
                        mode = mode,
                        rootfs = rootfs,
                        guestCommand = listOf(
                            "/usr/bin/pulseaudio",
                            "--system=false",
                            "--disallow-exit",
                            "--exit-idle-time=-1",
                            "--daemonize=yes",
                            "-n",
                            "-F",
                            "/etc/pulse/lar.pa"
                        ),
                        enableWayland = true,
                        verbose = false,
                        storageShare = StorageShareMode.OFF,
                        enableTurnip = false
                    )
                        .redirectOutput(ProcessBuilder.Redirect.to(devNull))
                        .redirectError(ProcessBuilder.Redirect.to(devNull))
                        .start()
                    paProc.waitFor(1500L, java.util.concurrent.TimeUnit.MILLISECONDS)
                } else {
                    // In Rootless Mode, keep PulseAudio in foreground under its seccomp supervisor
                    // so LinuxSessionService can cleanly terminate it when idle.
                    stopRootlessPulseAudio()
                    val paProc = buildProcessBuilder(
                        mode = mode,
                        rootfs = rootfs,
                        guestCommand = listOf(
                            "/usr/bin/pulseaudio",
                            "--system=false",
                            "--disallow-exit",
                            "--exit-idle-time=-1",
                            "--daemonize=no",
                            "-n",
                            "-F",
                            "/etc/pulse/lar.pa"
                        ),
                        enableWayland = true,
                        verbose = false,
                        storageShare = StorageShareMode.OFF,
                        enableTurnip = false
                    )
                        .redirectOutput(ProcessBuilder.Redirect.to(devNull))
                        .redirectError(ProcessBuilder.Redirect.to(devNull))
                        .start()
                    rootlessPulseProcess = paProc
                    val deadline = System.currentTimeMillis() + 1200L
                    while (!pulseSock.exists() && paProc.isAlive && System.currentTimeMillis() < deadline) {
                        Thread.sleep(30)
                    }
                }
            } catch (t: Throwable) {
                Log.w(TAG, "PulseAudio auto-start skipped: ${t.message}")
            }
        }
        val proc = buildProcessBuilder(
            mode, rootfs, guestCommand, enableWayland = true, verbose = false,
            storageShare = storageShare, enableTurnip = enableTurnip
        ).start()
        Thread {
            try {
                BufferedReader(InputStreamReader(proc.inputStream)).use { reader ->
                    var line: String?
                    while (reader.readLine().also { line = it } != null) {
                        Log.i(TAG, "[guest] $line")
                        onLog("[guest] $line")
                    }
                }
                val code = proc.waitFor()
                Log.i(TAG, "[guest] exited with code $code")
                onLog("[guest] exited with code $code")
            } catch (t: Throwable) {
                onLog("[guest] error: ${t.message}")
            }
        }.start()
        return proc
    }

    private fun shellQuote(s: String): String = "'" + s.replace("'", "'\"'\"'") + "'"
}
