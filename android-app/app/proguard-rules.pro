# Keep all JNI entry points and Rust -> Kotlin callbacks in WaylandBridge
-keep class com.lar.runner.wayland.WaylandBridge { *; }
-keep class com.lar.runner.wayland.WaylandBridge$* { *; }

# Keep AndroidManifest-declared components and ContentProvider
-keep public class com.lar.runner.MainActivity
-keep public class com.lar.runner.WaylandWindowActivity
-keep public class com.lar.runner.LinuxAppLauncherActivity
-keep public class com.lar.runner.service.LinuxSessionService
-keep public class com.lar.runner.updater.UpdateApkProvider
