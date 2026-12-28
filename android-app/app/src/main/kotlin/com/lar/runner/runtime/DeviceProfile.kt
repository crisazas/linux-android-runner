package com.lar.runner.runtime

import android.app.ActivityManager
import android.content.Context
import android.os.Build
import android.system.Os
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
    POWERVR("PowerVR/Xclipse GPU"),
    DRM("DRM GPU"),
    SOFTWARE("EGL Software")
}

/**
 * Runtime hardware probe (iDroid-style) that adapts the Linux environment automatically
 * to any ARM64 Android device without hardcoded device tables.
 */
data class DeviceProfile(
    val model: String,
    val androidApi: Int,
    val kernelRelease: String,
    val cpuCores: Int,
    val totalRamGb: Int,
    val gpuFamily: GpuFamily,
    val rootStatus: RootStatus,
    val isTablet: Boolean
) {
    fun summaryBadge(): String {
        val rootLabel = when (rootStatus) {
            RootStatus.GRANTED -> "Root Granted"
            RootStatus.SU_PRESENT_NOT_GRANTED -> "su (Not Granted)"
            RootStatus.UNAVAILABLE -> "Rootless"
        }
        return "${gpuFamily.label} · ${cpuCores}c/${totalRamGb}GB · $rootLabel"
    }

    fun recommendedInputMode(): InputMode =
        if (isTablet) InputMode.TOUCH else InputMode.TOUCH

    companion object {
        fun probe(context: Context, rootStatus: RootStatus): DeviceProfile {
            val am = context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
            val memInfo = ActivityManager.MemoryInfo()
            am.getMemoryInfo(memInfo)
            val ramGb = ((memInfo.totalMem + (512L * 1024L * 1024L)) / (1024L * 1024L * 1024L))
                .toInt()
                .coerceAtLeast(1)

            val gpu = when {
                File("/dev/kgsl-3d0").exists() -> GpuFamily.ADRENO
                File("/dev/mali0").exists() || File("/dev/mali").exists() -> GpuFamily.MALI
                File("/dev/pvr_sync").exists() -> GpuFamily.POWERVR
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

            return DeviceProfile(
                model = "${Build.MANUFACTURER} ${Build.MODEL}".trim(),
                androidApi = Build.VERSION.SDK_INT,
                kernelRelease = kernel,
                cpuCores = Runtime.getRuntime().availableProcessors(),
                totalRamGb = ramGb,
                gpuFamily = gpu,
                rootStatus = rootStatus,
                isTablet = isTablet
            )
        }

        /**
         * Universal compatibility environment variables for Linux desktop stacks running
         * on Android GKI kernels (which lack CONFIG_USER_NS). Automatically activates
         * Mesa Turnip (KGSL Vulkan) + Zink when an Adreno KGSL ICD is installed.
         */
        fun universalGuestEnv(
            rootfs: File,
            enableTurnip: Boolean = true,
            guestCommand: List<String> = emptyList()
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
            val hasKgsl = File("/dev/kgsl-3d0").exists()
            if (enableTurnip && hasKgsl && turnipIcd != null) {
                env += "LD_LIBRARY_PATH" to "/opt/turnip/lib"
                env += "VK_DRIVER_FILES" to turnipIcd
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
            } else {
                // Without a hardware Vulkan ICD, use fast CPU Wayland rendering.
                env += "GSK_RENDERER" to "cairo"
            }
            return env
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
