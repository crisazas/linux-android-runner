plugins {
    id("com.android.application")
}

val larVersionName = (project.findProperty("larVersionName") as String?)?.takeIf { it.isNotBlank() } ?: "0.1.0-alpha.2"
val larVersionCode = (project.findProperty("larVersionCode") as String?)?.toIntOrNull() ?: 2
val larCompileSdk = (project.findProperty("larCompileSdk") as String?)?.toIntOrNull() ?: 37

val releaseKeystorePath = System.getenv("LAR_KEYSTORE_PATH")
    ?: (project.findProperty("larKeystorePath") as String?)
val releaseKeystorePassword = System.getenv("LAR_KEYSTORE_PASSWORD")
    ?: (project.findProperty("larKeystorePassword") as String?)
val releaseKeyAlias = System.getenv("LAR_KEY_ALIAS")
    ?: (project.findProperty("larKeyAlias") as String?)
val releaseKeyPassword = System.getenv("LAR_KEY_PASSWORD")
    ?: (project.findProperty("larKeyPassword") as String?)
val hasReleaseSigning = !releaseKeystorePath.isNullOrBlank() &&
    file(releaseKeystorePath).isFile &&
    !releaseKeystorePassword.isNullOrBlank() &&
    !releaseKeyAlias.isNullOrBlank() &&
    !releaseKeyPassword.isNullOrBlank()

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

    signingConfigs {
        if (hasReleaseSigning) {
            create("release") {
                storeFile = file(releaseKeystorePath!!)
                storePassword = releaseKeystorePassword
                keyAlias = releaseKeyAlias
                keyPassword = releaseKeyPassword
                enableV1Signing = true
                enableV2Signing = true
                enableV3Signing = true
            }
        }
    }

    buildTypes {
        debug {
            isMinifyEnabled = false
        }
        release {
            isDebuggable = false
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
            if (hasReleaseSigning) {
                signingConfig = signingConfigs.getByName("release")
            }
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    lint {
        // targetSdk = 28 is intentional (untrusted_app_27 SELinux domain for Rootless execve,
        // same as Termux); disable Google Play's ExpiredTargetSdkVersion check for release builds.
        disable += "ExpiredTargetSdkVersion"
    }

    packaging {
        jniLibs {
            // Required on Android 10+ (W^X) so libcore_runtime.so and liblar_exec_shim.so
            // are extracted into nativeLibraryDir with 0755 execute permissions.
            useLegacyPackaging = true
        }
    }
}
