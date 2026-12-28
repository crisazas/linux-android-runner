#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [[ -z "${NDK_CLANG:-}" ]]; then
  NDK_DIR="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}"
  if [[ -z "${NDK_DIR}" ]]; then
    NDK_DIR="$(ls -d "${ANDROID_HOME:-${ANDROID_SDK_ROOT:-${HOME}/Android/Sdk}}/ndk/"* 2>/dev/null | sort -V | tail -n 1 || true)"
  fi
  if [[ -n "${NDK_DIR}" && -x "${NDK_DIR}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang" ]]; then
    NDK_CLANG="${NDK_DIR}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang"
  else
    NDK_CLANG="/home/console/Android/Sdk/ndk/29.0.14206865/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang"
  fi
fi
export NDK_CLANG
JNI_DIR="${REPO_ROOT}/android-app/app/src/main/jniLibs/arm64-v8a"
JAVA_HOME_21="/usr/lib/jvm/java-21-openjdk-amd64"

if [[ -z "${JAVA_HOME:-}" && -d "${JAVA_HOME_21}" ]]; then
  export JAVA_HOME="${JAVA_HOME_21}"
fi

echo "[build-android] 1/5 Building aarch64 liblar_exec_shim.so..."
"${REPO_ROOT}/scripts/build-shim.sh" aarch64

echo "[build-android] 2/6 Building aarch64-linux-android libvirgl_server.so..."
"${REPO_ROOT}/scripts/build-virgl.sh"

echo "[build-android] 3/6 Building native GLES3 / EGL pass-through bridge..."
"${REPO_ROOT}/gles-bridge/build-gles-bridge.sh"

echo "[build-android] 4/6 Building aarch64-linux-android core-runtime..."
CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER="${NDK_CLANG}" \
  cargo build --release --target aarch64-linux-android \
  --manifest-path "${REPO_ROOT}/core-runtime/Cargo.toml"

echo "[build-android] 5/6 Building aarch64-linux-android wayland-bridge..."
CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER="${NDK_CLANG}" \
  cargo build --release --target aarch64-linux-android \
  --manifest-path "${REPO_ROOT}/wayland-bridge/Cargo.toml"

mkdir -p "${JNI_DIR}"
cp "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/core-runtime" "${JNI_DIR}/libcore_runtime.so"
cp "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_exec_shim.so" "${JNI_DIR}/liblar_exec_shim.so"
cp "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_spirv_stub.so" "${JNI_DIR}/liblar_spirv_stub.so"
cp "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_vaapi_drv.so" "${JNI_DIR}/liblar_vaapi_drv.so"
cp "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_zink_wsi.so" "${JNI_DIR}/liblar_zink_wsi.so"
cp "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/libvirgl_server.so" "${JNI_DIR}/libvirgl_server.so"
cp "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_gles_server.so" "${JNI_DIR}/liblar_gles_server.so"
cp "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_guest_egl.so" "${JNI_DIR}/liblar_guest_egl.so"
cp "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_guest_glesv2.so" "${JNI_DIR}/liblar_guest_glesv2.so"
cp "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_guest_wl_egl.so" "${JNI_DIR}/liblar_guest_wl_egl.so"
cp "${REPO_ROOT}/wayland-bridge/target/aarch64-linux-android/release/libwayland_bridge.so" "${JNI_DIR}/libwayland_bridge.so"

echo "[build-android] Staged jniLibs/arm64-v8a:"
ls -lh "${JNI_DIR}"

BUILD_TYPE="${BUILD_TYPE:-debug}"
if [[ "${BUILD_TYPE}" == "release" ]]; then
  GRADLE_TASK="assembleRelease"
  APK="${REPO_ROOT}/android-app/app/build/outputs/apk/release/app-release.apk"
  echo "[build-android] 6/6 Assembling signed Android release APK..."
else
  GRADLE_TASK="assembleDebug"
  APK="${REPO_ROOT}/android-app/app/build/outputs/apk/debug/app-debug.apk"
  echo "[build-android] 6/6 Assembling Android debug APK..."
fi

GRADLE_BIN="$(find "${HOME}/.gradle/wrapper/dists/gradle-9.8.0-bin" "${HOME}/.gradle/wrapper/dists/gradle-9.7.1-bin" -path '*/bin/gradle' -type f 2>/dev/null | head -n 1 || true)"
if [[ -z "${GRADLE_BIN}" ]]; then
  GRADLE_BIN="$(command -v gradle || true)"
fi
if [[ -z "${GRADLE_BIN}" ]]; then
  echo "ERROR: Could not find gradle binary (expected cached gradle-9.8.0-bin or gradle on PATH)" >&2
  exit 1
fi

GRADLE_ARGS=("${GRADLE_TASK}" --no-daemon)
if [[ -n "${LAR_VERSION_NAME:-}" ]]; then
  GRADLE_ARGS+=("-PlarVersionName=${LAR_VERSION_NAME}")
fi
if [[ -n "${LAR_VERSION_CODE:-}" ]]; then
  GRADLE_ARGS+=("-PlarVersionCode=${LAR_VERSION_CODE}")
fi
if [[ -n "${LAR_COMPILE_SDK:-}" ]]; then
  GRADLE_ARGS+=("-PlarCompileSdk=${LAR_COMPILE_SDK}")
fi

(cd "${REPO_ROOT}/android-app" && "${GRADLE_BIN}" "${GRADLE_ARGS[@]}")

if [[ ! -f "${APK}" && -f "${REPO_ROOT}/android-app/app/build/outputs/apk/release/app-release-unsigned.apk" ]]; then
  APK="${REPO_ROOT}/android-app/app/build/outputs/apk/release/app-release-unsigned.apk"
fi
echo "[build-android] Built APK: ${APK} ($(stat -c%s "${APK}") bytes)"
