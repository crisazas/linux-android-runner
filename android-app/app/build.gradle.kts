plugins {
    id("com.android.application")
}

val larVersionName = (project.findProperty("larVersionName") as String?)?.takeIf { it.isNotBlank() } ?: "0.1.0-alpha.1"
val larVersionCode = (project.findProperty("larVersionCode") as String?)?.toIntOrNull() ?: 1
val larCompileSdk = (project.findProperty("larCompileSdk") as String?)?.toIntOrNull() ?: 37

android {
    namespace = "com.lar.runner"
    compileSdk = larCompileSdk

    defaultConfig {
        applicationId = "com.lar.runner"
        // targetSdk = 28 places the app in Android's untrusted_app_27 SELinux domain,
        // permitting execve()/mmap(PROT_EXEC) on Linux binaries inside files/rootfs
        // without root (same mechanism used by Termux). Runtime requires Android 11+ (API 30).
        minSdk = 28
        targetSdk = 28
        versionCode = larVersionCode
        versionName = larVersionName

        ndk {
            abiFilters += listOf("arm64-v8a")
        }
    }

    buildTypes {
        debug {
            isMinifyEnabled = false
        }
        release {
            isMinifyEnabled = false
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    packaging {
        jniLibs {
            // Required on Android 10+ (W^X) so libcore_runtime.so and liblar_exec_shim.so
            // are extracted into nativeLibraryDir with 0755 execute permissions.
            useLegacyPackaging = true
        }
    }
}
