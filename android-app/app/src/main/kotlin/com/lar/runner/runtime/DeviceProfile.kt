package com.lar.runner.runtime

import android.app.ActivityManager
import android.content.Context
import android.opengl.EGL14
import android.opengl.GLES20
import android.os.Build
import android.system.Os
import com.lar.runner.wayland.WaylandBridge
import java.io.File

enum class InputMode(val cliValue: String, val label: String) {
    TOUCH("touch", "Touch"),
    TRACKPAD("trackpad", "Trackpad");

    companion object {
        fun fromCli(value: String?): InputMode =
            if (value.equals("trackpad", ignoreCase = true)) TRACKPAD else TOUCH
    }
}

enum class StorageShareMode(val cliValue: String, val label: String) {
    OFF("off", "Off"),
    READ_ONLY("ro", "Read-Only"),
    READ_WRITE("rw", "Read-Write");

    companion object {
        fun fromCli(value: String?): StorageShareMode = when (value?.lowercase()) {
            "rw", "read-write" -> READ_WRITE
            "ro", "read-only" -> READ_ONLY
            else -> OFF
        }
    }
}

enum class GpuFamily(val label: String) {
    ADRENO("Adreno GPU"),
    MALI("Mali GPU"),
    XCLIPSE("Xclipse GPU"),
    POWERVR("PowerVR GPU"),
    DRM("DRM GPU"),
    SOFTWARE("EGL Software")
}

enum class ActiveGpuBackend(val shortLabel: String) {
    TURNIP_ZINK("Vulkan"),
    VIRGL_GLES("GPU"),
    SOFTWARE("CPU")
}

enum class GpuBackendOverride(val prefValue: String, val label: String) {
    AUTO("auto", "Auto"),
    TURNIP_ZINK("turnip", "Turnip"),
    NATIVE_GLES("gles", "Native GLES"),
    SOFTWARE("cpu", "CPU");

    companion object {
        const val PREF_KEY = "gpu_backend_override"

        fun fromPref(value: String?): GpuBackendOverride = when (value?.lowercase()) {
            "turnip" -> TURNIP_ZINK
            "gles" -> NATIVE_GLES
            "cpu" -> SOFTWARE
            else -> AUTO
        }
    }
}

/**
 * Runtime hardware probe (iDroid-style) that adapts the Linux environment automatically
 * to any ARM64 Android device (Snapdragon Adreno, Exynos Mali/Xclipse, MediaTek Mali,
 * Google Tensor, PowerVR, phones, foldables, and tablets) without hardcoded device tables.
 */
data class DeviceProfile(
    val model: String,
    val androidApi: Int,
    val kernelRelease: String,
    val cpuCores: Int,
    val totalRamGb: Int,
    val gpuFamily: GpuFamily,
    val gpuRenderer: String,
    val refreshRateHz: Int,
    val rootStatus: RootStatus,
    val isTablet: Boolean
) {
    fun summaryBadge(): String {
        val rootLabel = when (rootStatus) {
            RootStatus.GRANTED -> "Root Granted"
            RootStatus.SU_PRESENT_NOT_GRANTED -> "su (Not Granted)"
            RootStatus.UNAVAILABLE -> "Rootless"
        }
        val gpuName = gpuRenderer.ifBlank { gpuFamily.label }
        return "$gpuName · ${refreshRateHz}Hz · ${cpuCores}c/${totalRamGb}GB · $rootLabel"
    }

    fun recommendedInputMode(): InputMode = InputMode.TOUCH

    companion object {
        @Volatile
        private var cachedGpuRenderer: String? = null

        fun hasAdrenoKgsl(): Boolean = File("/dev/kgsl-3d0").exists()

        fun hasMesaDri(rootfs: File): Boolean {
            val driDir = File(rootfs, "usr/lib/aarch64-linux-gnu/dri")
            return File(driDir, "swrast_dri.so").exists() ||
                File(driDir, "libdril_dri.so").exists() ||
                File(rootfs, "usr/lib/dri/swrast_dri.so").exists()
        }

        /**
         * Probes the real Android hardware GLES renderer string (e.g. "Mali-G68",
         * "Adreno (TM) 830", "Samsung Xclipse 940") using an offscreen 1x1 pbuffer context.
         */
        fun probeAndroidGpuRenderer(): String {
            cachedGpuRenderer?.let { return it }
            val detected = try {
                val dpy = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY)
                if (dpy == EGL14.EGL_NO_DISPLAY) return ""
                val ver = IntArray(2)
                if (!EGL14.eglInitialize(dpy, ver, 0, ver, 1)) return ""
                val cfgAttrs = intArrayOf(
                    EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT,
                    EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                    EGL14.EGL_RED_SIZE, 8,
                    EGL14.EGL_GREEN_SIZE, 8,
                    EGL14.EGL_BLUE_SIZE, 8,
                    EGL14.EGL_NONE
                )
                val configs = arrayOfNulls<android.opengl.EGLConfig>(1)
                val numCfg = IntArray(1)
                if (!EGL14.eglChooseConfig(dpy, cfgAttrs, 0, configs, 0, 1, numCfg, 0) || numCfg[0] == 0) {
                    return ""
                }
                val ctxAttrs = intArrayOf(EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE)
                val ctx = EGL14.eglCreateContext(dpy, configs[0], EGL14.EGL_NO_CONTEXT, ctxAttrs, 0)
                val surfAttrs = intArrayOf(EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE)
                val surf = EGL14.eglCreatePbufferSurface(dpy, configs[0], surfAttrs, 0)
                var renderer = ""
                if (ctx != EGL14.EGL_NO_CONTEXT && surf != EGL14.EGL_NO_SURFACE) {
                    if (EGL14.eglMakeCurrent(dpy, surf, surf, ctx)) {
                        renderer = GLES20.glGetString(GLES20.GL_RENDERER)?.trim().orEmpty()
                        EGL14.eglMakeCurrent(dpy, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT)
                    }
                }
                if (surf != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(dpy, surf)
                if (ctx != EGL14.EGL_NO_CONTEXT) EGL14.eglDestroyContext(dpy, ctx)
                renderer
            } catch (_: Throwable) {
                ""
            }
            if (detected.isNotBlank()) {
                cachedGpuRenderer = detected
            }
            return detected
        }

        fun resolveActiveGpuBackend(
            rootfs: File,
            enableGpu: Boolean,
            virglServerAvailable: Boolean,
            glesServerAvailable: Boolean = false,
            overrideMode: GpuBackendOverride = GpuBackendOverride.AUTO
        ): ActiveGpuBackend {
            if (!enableGpu || overrideMode == GpuBackendOverride.SOFTWARE) {
                return ActiveGpuBackend.SOFTWARE
            }
            val turnipReady = hasAdrenoKgsl() && findTurnipIcd(rootfs) != null
            val glesOrVirglReady = glesServerAvailable || (virglServerAvailable && hasMesaDri(rootfs))
            return when (overrideMode) {
                GpuBackendOverride.TURNIP_ZINK -> if (turnipReady) ActiveGpuBackend.TURNIP_ZINK else ActiveGpuBackend.SOFTWARE
                GpuBackendOverride.NATIVE_GLES -> if (glesOrVirglReady) ActiveGpuBackend.VIRGL_GLES else ActiveGpuBackend.SOFTWARE
                GpuBackendOverride.SOFTWARE -> ActiveGpuBackend.SOFTWARE
                GpuBackendOverride.AUTO -> when {
                    turnipReady -> ActiveGpuBackend.TURNIP_ZINK
                    glesOrVirglReady -> ActiveGpuBackend.VIRGL_GLES
                    else -> ActiveGpuBackend.SOFTWARE
                }
            }
        }

        fun probe(context: Context, rootStatus: RootStatus): DeviceProfile {
            val am = context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
            val memInfo = ActivityManager.MemoryInfo()
            am.getMemoryInfo(memInfo)
            val ramGb = ((memInfo.totalMem + (512L * 1024L * 1024L)) / (1024L * 1024L * 1024L))
                .toInt()
                .coerceAtLeast(1)

            val renderer = probeAndroidGpuRenderer()
            val rendererLower = renderer.lowercase()
            val gpu = when {
                hasAdrenoKgsl() || rendererLower.contains("adreno") -> GpuFamily.ADRENO
                rendererLower.contains("xclipse") || rendererLower.contains("samsung") && rendererLower.contains("amd") -> GpuFamily.XCLIPSE
                File("/dev/mali0").exists() || File("/dev/mali").exists() || rendererLower.contains("mali") || rendererLower.contains("immortalis") -> GpuFamily.MALI
                File("/dev/pvr_sync").exists() || rendererLower.contains("powervr") -> GpuFamily.POWERVR
                File("/dev/dri/renderD128").exists() -> GpuFamily.DRM
                else -> GpuFamily.SOFTWARE
            }

            val kernel = try {
                Os.uname().release.substringBefore('-')
            } catch (_: Throwable) {
                "Linux"
            }

            val dm = context.resources.displayMetrics
            val smallestDp = minOf(dm.widthPixels, dm.heightPixels) / dm.density
            val isTablet = smallestDp >= 600f
            val hz = WaylandBridge.detectMaxRefreshRateHz(context).toInt().coerceIn(60, 240)

            return DeviceProfile(
                model = "${Build.MANUFACTURER} ${Build.MODEL}".trim(),
                androidApi = Build.VERSION.SDK_INT,
                kernelRelease = kernel,
                cpuCores = Runtime.getRuntime().availableProcessors(),
                totalRamGb = ramGb,
                gpuFamily = gpu,
                gpuRenderer = renderer.ifBlank { gpu.label },
                refreshRateHz = hz,
                rootStatus = rootStatus,
                isTablet = isTablet
            )
        }

        /**
         * Universal compatibility environment variables for Linux desktop stacks running
         * on Android GKI kernels (which lack CONFIG_USER_NS). Automatically selects the
         * best available hardware GPU backend for the current device:
         *  1. Adreno KGSL + Turnip ICD -> Turnip Vulkan 1.4 + Zink OpenGL 4.6/GLES 3.2
         *  2. Universal Mali / Xclipse / PowerVR / Adreno -> Built-in VirGL Hardware GLES 3.x
         *  3. Software CPU fallback when GPU acceleration is paused or Mesa DRI is absent
         */
        fun universalGuestEnv(
            rootfs: File,
            enableGpu: Boolean = true,
            guestCommand: List<String> = emptyList(),
            virglSocketGuestPath: String? = null,
            glesServerAvailable: Boolean = false,
            overrideMode: GpuBackendOverride = GpuBackendOverride.AUTO
        ): List<Pair<String, String>> {
            val env = mutableListOf(
                "GDK_BACKEND" to "wayland",
                "QT_QPA_PLATFORM" to "wayland",
                "SDL_VIDEODRIVER" to "wayland",
                "MOZ_ENABLE_WAYLAND" to "1",
                "MOZ_USE_XINPUT2" to "1",
                "MOZ_DISABLE_AUTO_SAFE_MODE" to "1",
                "MOZ_DISABLE_CONTENT_SANDBOX" to "1",
                "MOZ_DISABLE_GMP_SANDBOX" to "1",
                "MOZ_DISABLE_RDD_SANDBOX" to "1",
                "QTWEBENGINE_DISABLE_SANDBOX" to "1",
                "ELECTRON_DISABLE_SANDBOX" to "1",
                "MESA_NO_ERROR" to "1",
                // Prevent glibc >= 2.35 from invoking SYS_rseq (blocked by Zygote seccomp).
                "GLIBC_TUNABLES" to "glibc.pthread.rseq=0"
            )

            val isGecko = guestCommand.any { arg ->
                val name = File(arg).name.lowercase()
                name.startsWith("firefox") || name.startsWith("librewolf") || name.startsWith("thunderbird")
            }
            val turnipIcd = findTurnipIcd(rootfs)
            val backend = resolveActiveGpuBackend(
                rootfs = rootfs,
                enableGpu = enableGpu,
                virglServerAvailable = virglSocketGuestPath != null,
                glesServerAvailable = glesServerAvailable,
                overrideMode = overrideMode
            )

            when (backend) {
                ActiveGpuBackend.TURNIP_ZINK -> {
                    env += "LD_LIBRARY_PATH" to "/opt/turnip/lib"
                    env += "VK_DRIVER_FILES" to turnipIcd!!
                    env += "VK_ICD_FILENAMES" to turnipIcd
                    env += "MESA_LOADER_DRIVER_OVERRIDE" to "zink"
                    env += "GALLIUM_DRIVER" to "zink"
                    env += "__GLX_VENDOR_LIBRARY_NAME" to "mesa"
                    // Disable UBWC so Wayland/Zink buffer sharing stays linear and clean across Adreno generations.
                    env += "TU_DEBUG" to "noubwc"
                    if (isGecko) {
                        // Enable Firefox/Gecko Hardware WebRender + WebGL via Mesa Zink + Turnip KGSL.
                        env += "MOZ_WEBRENDER" to "1"
                        env += "MOZ_ACCELERATED" to "1"
                        env += "LIBGL_ALWAYS_SOFTWARE" to "0"
                        env += "GSK_RENDERER" to "cairo"
                    } else {
                        env += "GSK_RENDERER" to "vulkan"
                    }
                }
                ActiveGpuBackend.VIRGL_GLES -> {
                    // Universal hardware GPU bridge:
                    // - Direct Native GLES 3.2 / EGL 1.5 pass-through over 8 MiB memfd ring + AFBC zero-copy AHB
                    // - Native Vulkan 1.3 via Mesa Venus -> Android libvulkan.so + AHardwareBuffer DMA-BUF
                    // - Fallback OpenGL via Mesa virpipe if native GLES bridge is absent
                    if (virglSocketGuestPath != null) {
                        env += "LIBGL_ALWAYS_SOFTWARE" to "1"
                        env += "GALLIUM_DRIVER" to "virpipe"
                        env += "VTEST_SOCKET_NAME" to virglSocketGuestPath
                        env += "MESA_GLTHREAD" to "false"
                        val venusIcd = findVenusIcd(rootfs)
                        if (venusIcd != null) {
                            env += "VK_DRIVER_FILES" to venusIcd
                            env += "VK_ICD_FILENAMES" to venusIcd
                            env += "VN_DEBUG" to "vtest"
                        }
                    }
                    if (isGecko) {
                        env += "MOZ_WEBRENDER" to "1"
                        env += "MOZ_ACCELERATED" to "1"
                    }
                    env += "GSK_RENDERER" to "cairo"
                }
                ActiveGpuBackend.SOFTWARE -> {
                    env += "GSK_RENDERER" to "cairo"
                }
            }
            return env
        }

        fun findVenusIcd(rootfs: File): String? {
            val candidates = listOf(
                "usr/share/vulkan/icd.d/virtio_icd.json",
                "usr/share/vulkan/icd.d/virtio_icd.aarch64.json"
            )
            for (rel in candidates) {
                if (File(rootfs, rel).isFile) return "/$rel"
            }
            return null
        }

        fun findTurnipIcd(rootfs: File): String? {
            val candidates = listOf(
                "opt/turnip/share/vulkan/icd.d/freedreno_icd.aarch64.json",
                "opt/turnip/share/vulkan/icd.d/freedreno_icd.json"
            )
            for (rel in candidates) {
                val icd = File(rootfs, rel)
                val lib = File(rootfs, "opt/turnip/lib/libvulkan_freedreno.so")
                if (icd.isFile && lib.isFile) {
                    return "/$rel"
                }
            }
            return null
        }

        fun resolveHostAndroidStorage(mode: ExecutionMode): File? {
            val candidates = if (mode == ExecutionMode.ROOT) {
                listOf(
                    "/mnt/pass_through/0/emulated/0",
                    "/data/media/0",
                    "/storage/emulated/0"
                )
            } else {
                listOf("/storage/emulated/0", "/sdcard")
            }
            for (path in candidates) {
                val dir = File(path)
                if (dir.isDirectory) return dir
            }
            return null
        }
    }
}
