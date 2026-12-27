# android-app

Zero-config Android application (Kotlin, `targetSdk = 28` for Android `untrusted_app_27` W^X rootfs execution; runs on Android 11+ / API 30+):

- **Zero-Config Bootstrapper (`rootfs/RootfsManager.kt` + `TarGzExtractor.kt`)**: One-tap download and extraction of Alpine 3.21 + Foot Terminal or Debian `testing` ARM64 directly on-device, automatically converting TAR hardlinks to relative symlinks for Android SELinux compliance and isolating `rootfs-rootless` vs `rootfs-root`.
- **Native App Launcher (`MainActivity.kt` + `DesktopEntryParser.kt`)**: Scans `<rootfs>/usr/share/applications/*.desktop` entries and renders native launcher cards with icons.
- **Anti-Phantom Process Killer Service (`service/LinuxSessionService.kt`)**: `ForegroundService` (`specialUse`) owning the Wayland compositor, AAudio bridge, and active Linux sessions.
- **Per-Window Native Activities (`WaylandWindowActivity.kt`)**: Declared with `android:documentLaunchMode="intoExisting"` so each Linux `xdg_toplevel` appears as its own window in Android Recents with EGL/GLES3 presentation, multi-touch, hardware keyboard, and soft-keyboard (`InputConnection`) support.

## Build

```bash
../scripts/build-android.sh
```
