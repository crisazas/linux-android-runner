#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT_DIR="${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release"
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
GUEST_CC="${GUEST_CC:-aarch64-linux-gnu-gcc}"

mkdir -p "${OUT_DIR}" "${SCRIPT_DIR}/build"

echo "[gles-bridge] 1/5 Regenerating GLES 3.2 marshalling tables..."
python3 "${SCRIPT_DIR}/gen_gles.py"

echo "[gles-bridge] 2/5 Building guest libwayland-egl.so.1 (liblar_guest_wl_egl.so)..."
"${GUEST_CC}" -O3 -fPIC -shared -Wall -Wextra \
  -Wl,-soname,libwayland-egl.so.1 \
  -o "${SCRIPT_DIR}/build/libwayland-egl.so.1" \
  "${SCRIPT_DIR}/client_wl_egl.c"

echo "[gles-bridge] 3/5 Building guest libEGL.so.1 (liblar_guest_egl.so)..."
"${GUEST_CC}" -O3 -fPIC -shared -Wall -Wextra \
  -Wl,-soname,libEGL.so.1 \
  -o "${SCRIPT_DIR}/build/libEGL.so.1" \
  "${SCRIPT_DIR}/client_ring.c" "${SCRIPT_DIR}/client_egl.c" \
  -lpthread -ldl

echo "[gles-bridge] 4/5 Building guest libGLESv2.so.2 (liblar_guest_glesv2.so)..."
"${GUEST_CC}" -O3 -fPIC -shared -Wall -Wextra -Wno-unused-parameter \
  -Wl,-soname,libGLESv2.so.2 -Wl,-rpath,'$ORIGIN' \
  -L"${SCRIPT_DIR}/build" \
  -o "${SCRIPT_DIR}/build/libGLESv2.so.2" \
  "${SCRIPT_DIR}/client_gles.c" \
  -l:libEGL.so.1 -lpthread -ldl

echo "[gles-bridge] 5/5 Building host Android Bionic liblar_gles_server.so..."
"${NDK_CLANG}" -O3 -fPIE -pie -Wall -Wextra -Wno-unused-parameter \
  -o "${SCRIPT_DIR}/build/liblar_gles_server.so" \
  "${SCRIPT_DIR}/server_main.c" \
  -lEGL -lGLESv3 -landroid -llog

cp "${SCRIPT_DIR}/build/liblar_gles_server.so" "${OUT_DIR}/liblar_gles_server.so"
cp "${SCRIPT_DIR}/build/libEGL.so.1"           "${OUT_DIR}/liblar_guest_egl.so"
cp "${SCRIPT_DIR}/build/libGLESv2.so.2"        "${OUT_DIR}/liblar_guest_glesv2.so"
cp "${SCRIPT_DIR}/build/libwayland-egl.so.1"   "${OUT_DIR}/liblar_guest_wl_egl.so"

echo "[gles-bridge] Built all 4 binaries cleanly:"
ls -lh \
  "${OUT_DIR}/liblar_gles_server.so" \
  "${OUT_DIR}/liblar_guest_egl.so" \
  "${OUT_DIR}/liblar_guest_glesv2.so" \
  "${OUT_DIR}/liblar_guest_wl_egl.so"
