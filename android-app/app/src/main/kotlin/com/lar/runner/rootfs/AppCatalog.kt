package com.lar.runner.rootfs

import java.io.File

enum class DistroKind(val label: String, val pkgManagerName: String) {
    DEBIAN("Debian Testing", "apt"),
    ALPINE("Alpine 3.21", "apk"),
    UNKNOWN("Linux", "pkg")
}

data class CatalogApp(
    val id: String,
    val name: String,
    val category: String,
    val description: String,
    val debianPackages: List<String>,
    val alpinePackages: List<String>,
    val checkBinaries: List<String>,
    val launchCommand: List<String>? = null,
    val runInTerminal: Boolean = false,
    val adrenoOnly: Boolean = false
)

/**
 * Homebrew-style curated catalog of native ARM64 Linux Wayland & CLI applications,
 * mapped cleanly to each distribution's official binary package manager (`apt` / `apk`).
 */
object AppCatalog {
    val entries: List<CatalogApp> = listOf(
        CatalogApp(
            id = "foot",
            name = "Foot Terminal",
            category = "Terminal",
            description = "Fast, lightweight native Wayland terminal emulator",
            debianPackages = listOf("foot", "fonts-dejavu-core"),
            alpinePackages = listOf("foot", "font-dejavu", "fontconfig"),
            checkBinaries = listOf("usr/bin/foot"),
            launchCommand = listOf("/usr/bin/foot", "/bin/sh")
        ),
        CatalogApp(
            id = "firefox",
            name = "Firefox",
            category = "Browser",
            description = "Full desktop web browser running natively on Wayland with GPU acceleration",
            debianPackages = listOf(
                "firefox-esr",
                "fonts-dejavu-core",
                "pulseaudio",
                "pulseaudio-utils",
                "libgl1-mesa-dri",
                "libegl-mesa0",
                "libgles2"
            ),
            alpinePackages = listOf("firefox", "font-dejavu", "fontconfig", "pulseaudio", "pulseaudio-utils"),
            checkBinaries = listOf("usr/bin/firefox-esr", "usr/bin/firefox"),
            launchCommand = listOf("/usr/bin/firefox-esr")
        ),
        CatalogApp(
            id = "gimp",
            name = "GIMP",
            category = "Graphics",
            description = "GNU Image Manipulation Program (desktop photo editor)",
            debianPackages = listOf("gimp", "fonts-dejavu-core"),
            alpinePackages = listOf("gimp", "font-dejavu"),
            checkBinaries = listOf("usr/bin/gimp"),
            launchCommand = listOf("/usr/bin/gimp")
        ),
        CatalogApp(
            id = "inkscape",
            name = "Inkscape",
            category = "Graphics",
            description = "Professional vector graphics & SVG illustration editor",
            debianPackages = listOf("inkscape", "fonts-dejavu-core"),
            alpinePackages = listOf("inkscape", "font-dejavu"),
            checkBinaries = listOf("usr/bin/inkscape"),
            launchCommand = listOf("/usr/bin/inkscape")
        ),
        CatalogApp(
            id = "krita",
            name = "Krita",
            category = "Graphics",
            description = "Digital painting and illustration studio (GPU canvas)",
            debianPackages = listOf("krita", "fonts-dejavu-core"),
            alpinePackages = listOf("krita", "font-dejavu"),
            checkBinaries = listOf("usr/bin/krita"),
            launchCommand = listOf("/usr/bin/krita")
        ),
        CatalogApp(
            id = "blender",
            name = "Blender",
            category = "Graphics",
            description = "Open-source 3D modeling, sculpting, animation & rendering suite",
            debianPackages = listOf("blender", "fonts-dejavu-core"),
            alpinePackages = emptyList(),
            checkBinaries = listOf("usr/bin/blender"),
            launchCommand = listOf("/usr/bin/blender")
        ),
        CatalogApp(
            id = "libreoffice",
            name = "LibreOffice",
            category = "Office",
            description = "Complete desktop office suite (Writer, Calc, Impress, Draw)",
            debianPackages = listOf("libreoffice", "fonts-dejavu-core", "fonts-liberation2"),
            alpinePackages = listOf("libreoffice", "font-dejavu"),
            checkBinaries = listOf("usr/bin/libreoffice", "usr/bin/soffice"),
            launchCommand = listOf("/usr/bin/libreoffice")
        ),
        CatalogApp(
            id = "evince",
            name = "Evince PDF Viewer",
            category = "Office",
            description = "Fast native Wayland document & PDF viewer",
            debianPackages = listOf("evince", "fonts-dejavu-core"),
            alpinePackages = listOf("evince", "font-dejavu"),
            checkBinaries = listOf("usr/bin/evince"),
            launchCommand = listOf("/usr/bin/evince")
        ),
        CatalogApp(
            id = "chromium",
            name = "Chromium",
            category = "Browser",
            description = "Open-source desktop Chromium browser running natively on Wayland",
            debianPackages = listOf("chromium", "fonts-dejavu-core", "pulseaudio", "pulseaudio-utils"),
            alpinePackages = listOf("chromium", "font-dejavu", "pulseaudio"),
            checkBinaries = listOf("usr/bin/chromium", "usr/bin/chromium-browser"),
            launchCommand = listOf("/usr/bin/chromium", "--no-sandbox", "--ozone-platform=wayland")
        ),
        CatalogApp(
            id = "mpv",
            name = "mpv Media Player",
            category = "Media",
            description = "Hardware-accelerated Wayland video & audio player (VPU VA-API + GPU)",
            debianPackages = listOf("mpv", "alsa-utils", "pulseaudio", "pulseaudio-utils", "libgl1-mesa-dri", "libegl-mesa0"),
            alpinePackages = listOf("mpv", "alsa-utils", "pulseaudio", "pulseaudio-utils"),
            checkBinaries = listOf("usr/bin/mpv"),
            launchCommand = listOf("/usr/bin/mpv", "--player-operation-mode=pseudo-gui")
        ),
        CatalogApp(
            id = "vlc",
            name = "VLC Media Player",
            category = "Media",
            description = "Versatile multimedia player supporting almost every video & audio format",
            debianPackages = listOf("vlc", "pulseaudio", "pulseaudio-utils"),
            alpinePackages = listOf("vlc", "pulseaudio"),
            checkBinaries = listOf("usr/bin/vlc"),
            launchCommand = listOf("/usr/bin/vlc")
        ),
        CatalogApp(
            id = "audacity",
            name = "Audacity",
            category = "Audio",
            description = "Multi-track audio editor and recorder",
            debianPackages = listOf("audacity", "pulseaudio", "pulseaudio-utils"),
            alpinePackages = listOf("audacity", "pulseaudio"),
            checkBinaries = listOf("usr/bin/audacity"),
            launchCommand = listOf("/usr/bin/audacity")
        ),
        CatalogApp(
            id = "thunar",
            name = "Thunar File Manager",
            category = "Files",
            description = "Lightweight graphical Linux file manager (browse / & /mnt/android)",
            debianPackages = listOf("thunar", "fonts-dejavu-core"),
            alpinePackages = listOf("thunar", "font-dejavu"),
            checkBinaries = listOf("usr/bin/thunar"),
            launchCommand = listOf("/usr/bin/thunar")
        ),
        CatalogApp(
            id = "geany",
            name = "Geany IDE",
            category = "Dev",
            description = "Fast, lightweight graphical code editor & IDE",
            debianPackages = listOf("geany", "fonts-dejavu-core"),
            alpinePackages = listOf("geany", "font-dejavu"),
            checkBinaries = listOf("usr/bin/geany"),
            launchCommand = listOf("/usr/bin/geany")
        ),
        CatalogApp(
            id = "pulseaudio",
            name = "PulseAudio Bridge",
            category = "Audio",
            description = "PulseAudio server routed to Android AAudio (for Firefox & desktop apps)",
            debianPackages = listOf("pulseaudio", "pulseaudio-utils"),
            alpinePackages = listOf("pulseaudio", "pulseaudio-utils"),
            checkBinaries = listOf("usr/bin/pulseaudio")
        ),
        CatalogApp(
            id = "gtk4-demo",
            name = "GTK4 Demo",
            category = "GUI Demo",
            description = "Official GTK4 Wayland widgets and GPU renderer showcase",
            debianPackages = listOf("gtk-4-examples", "fonts-dejavu-core", "libgl1-mesa-dri", "libegl-mesa0"),
            alpinePackages = listOf("gtk4.0-demo", "font-dejavu"),
            checkBinaries = listOf("usr/bin/gtk4-demo"),
            launchCommand = listOf("/usr/bin/gtk4-demo")
        ),
        CatalogApp(
            id = "mesa-gpu",
            name = "Mesa Hardware GPU & Vulkan",
            category = "GPU",
            description = "Universal OpenGL ES / WebGL (VirGL) + Vulkan 1.3 (Venus) & VA-API drivers (all GPUs)",
            debianPackages = listOf("libgl1-mesa-dri", "libegl-mesa0", "libgles2", "mesa-vulkan-drivers", "mesa-utils-bin", "vainfo"),
            alpinePackages = listOf("mesa-dri-gallium", "mesa-egl", "mesa-gles", "mesa-vulkan-virtio"),
            checkBinaries = listOf(
                "usr/lib/aarch64-linux-gnu/dri/swrast_dri.so",
                "usr/lib/aarch64-linux-gnu/dri/libdril_dri.so",
                "usr/lib/dri/swrast_dri.so"
            )
        ),
        CatalogApp(
            id = "turnip-kgsl",
            name = "Mesa Turnip GPU (Vulkan 1.4)",
            category = "GPU",
            description = "Adreno KGSL hardware Vulkan + Zink OpenGL acceleration",
            debianPackages = listOf("libvulkan1", "libdisplay-info3", "libdrm2", "libzstd1", "libgl1-mesa-dri", "libegl-mesa0", "mesa-utils", "vulkan-tools"),
            alpinePackages = listOf("vulkan-loader", "mesa-vulkan-freedreno", "vulkan-tools"),
            checkBinaries = listOf("opt/turnip/lib/libvulkan_freedreno.so"),
            adrenoOnly = true
        ),
        CatalogApp(
            id = "mesa-demos",
            name = "Mesa & Vulkan Demos",
            category = "GPU",
            description = "es2gears_wayland, glxinfo and vulkaninfo diagnostics",
            debianPackages = listOf("mesa-utils", "mesa-utils-bin", "vulkan-tools"),
            alpinePackages = listOf("mesa-demos", "vulkan-tools"),
            checkBinaries = listOf(
                "usr/bin/es2gears_wayland",
                "usr/bin/es2gears_wayland.aarch64-linux-gnu",
                "usr/bin/vulkaninfo",
                "usr/bin/glxinfo"
            ),
            launchCommand = listOf("/usr/bin/es2gears_wayland")
        ),
        CatalogApp(
            id = "neovim",
            name = "Neovim",
            category = "Dev",
            description = "Modern modal text editor (opens in Foot terminal)",
            debianPackages = listOf("neovim"),
            alpinePackages = listOf("neovim"),
            checkBinaries = listOf("usr/bin/nvim"),
            launchCommand = listOf("/usr/bin/nvim"),
            runInTerminal = true
        ),
        CatalogApp(
            id = "htop",
            name = "htop",
            category = "System",
            description = "Interactive process & CPU monitor (opens in Foot terminal)",
            debianPackages = listOf("htop"),
            alpinePackages = listOf("htop"),
            checkBinaries = listOf("usr/bin/htop"),
            launchCommand = listOf("/usr/bin/htop"),
            runInTerminal = true
        ),
        CatalogApp(
            id = "python3",
            name = "Python 3",
            category = "Dev",
            description = "Python 3 runtime & interactive REPL",
            debianPackages = listOf("python3"),
            alpinePackages = listOf("python3"),
            checkBinaries = listOf("usr/bin/python3"),
            launchCommand = listOf("/usr/bin/python3"),
            runInTerminal = true
        ),
        CatalogApp(
            id = "git",
            name = "Git + curl",
            category = "Dev",
            description = "Distributed version control and HTTP CLI tools",
            debianPackages = listOf("git", "curl", "ca-certificates"),
            alpinePackages = listOf("git", "curl", "ca-certificates"),
            checkBinaries = listOf("usr/bin/git")
        )
    )

    fun detectDistro(rootfs: File): DistroKind = when {
        File(rootfs, "etc/debian_version").isFile -> DistroKind.DEBIAN
        File(rootfs, "etc/alpine-release").isFile -> DistroKind.ALPINE
        else -> DistroKind.UNKNOWN
    }

    fun isInstalled(rootfs: File, app: CatalogApp): Boolean =
        app.checkBinaries.any { rel ->
            val f = File(rootfs, rel)
            f.isFile || f.exists()
        }

    fun packagesFor(distro: DistroKind, app: CatalogApp): List<String> = when (distro) {
        DistroKind.DEBIAN -> app.debianPackages
        DistroKind.ALPINE -> app.alpinePackages
        DistroKind.UNKNOWN -> emptyList()
    }

    fun findById(id: String): CatalogApp? = entries.firstOrNull { it.id == id }

    fun resolveLaunchCommand(rootfs: File, app: CatalogApp): List<String>? {
        val base = app.launchCommand ?: return null
        // Match the actual installed binary (e.g. firefox vs firefox-esr)
        val resolved = when (app.id) {
            "firefox" -> {
                if (File(rootfs, "usr/bin/firefox-esr").isFile) listOf("/usr/bin/firefox-esr")
                else listOf("/usr/bin/firefox")
            }
            "mesa-demos" -> {
                if (File(rootfs, "usr/bin/es2gears_wayland").isFile) listOf("/usr/bin/es2gears_wayland")
                else if (File(rootfs, "usr/bin/es2gears_wayland.aarch64-linux-gnu").isFile) {
                    listOf("/usr/bin/es2gears_wayland.aarch64-linux-gnu")
                } else base
            }
            else -> base
        }
        return if (app.runInTerminal && File(rootfs, "usr/bin/foot").isFile) {
            listOf("/usr/bin/foot") + resolved
        } else {
            resolved
        }
    }

    fun buildShellInstallCommand(distro: DistroKind, packages: List<String>): String {
        val joined = packages.joinToString(" ")
        return when (distro) {
            DistroKind.DEBIAN ->
                "export DEBIAN_FRONTEND=noninteractive; " +
                    "(dpkg --configure -a || true); " +
                    "(apt-get update || (rm -rf /var/lib/apt/lists/* && apt-get update)) && " +
                    "apt-get install -y --no-install-recommends $joined"
            DistroKind.ALPINE ->
                "apk update && apk add --no-cache $joined"
            DistroKind.UNKNOWN ->
                "echo 'Unsupported distribution for automatic package installation' && exit 1"
        }
    }
}
