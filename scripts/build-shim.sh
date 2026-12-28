#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC="${REPO_ROOT}/exec-shim/lar_exec_shim.c"
TARGET="${1:-x86_64}"

CFLAGS=(-nostdlib -shared -fPIC -O2 -Wall -Wextra -fno-stack-protector -fno-asynchronous-unwind-tables -Wl,-z,noexecstack)
VPU_CFLAGS=(-nostdlib -shared -fPIC -O2 -Wall -Wextra -fno-builtin -fno-stack-protector -fno-asynchronous-unwind-tables -Wl,-z,noexecstack -Wl,--no-undefined -I"${REPO_ROOT}/vpu-vaapi/include")
ZINK_WSI_CFLAGS=(-shared -fPIC -O2 -Wall -Wextra -Wl,-z,noexecstack -Wl,--as-needed)

case "${TARGET}" in
  x86_64)
    OUT="${REPO_ROOT}/core-runtime/target/release/liblar_exec_shim.so"
    VPU_OUT="${REPO_ROOT}/core-runtime/target/release/liblar_vaapi_drv.so"
    mkdir -p "$(dirname "${OUT}")"
    gcc "${CFLAGS[@]}" "${SRC}" -o "${OUT}"
    gcc "${VPU_CFLAGS[@]}" "${REPO_ROOT}/vpu-vaapi/lar_drv_video.c" -o "${VPU_OUT}"
    ;;
  aarch64)
    OUT="${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_exec_shim.so"
    SPIRV_OUT="${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_spirv_stub.so"
    VPU_OUT="${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_vaapi_drv.so"
    ZINK_WSI_OUT="${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_zink_wsi.so"
    mkdir -p "$(dirname "${OUT}")"
    aarch64-linux-gnu-gcc "${CFLAGS[@]}" "${SRC}" -o "${OUT}"
    aarch64-linux-gnu-gcc "${CFLAGS[@]}" "${REPO_ROOT}/exec-shim/lar_spirv_stub.c" -o "${SPIRV_OUT}"
    aarch64-linux-gnu-gcc "${VPU_CFLAGS[@]}" -mno-outline-atomics "${REPO_ROOT}/vpu-vaapi/lar_drv_video.c" -o "${VPU_OUT}"
    aarch64-linux-gnu-gcc "${ZINK_WSI_CFLAGS[@]}" "${REPO_ROOT}/exec-shim/lar_zink_wsi.c" -o "${ZINK_WSI_OUT}" -ldl -lpthread
    ;;
  *)
    echo "Usage: $0 [x86_64|aarch64]" >&2
    exit 1
    ;;
esac

echo "[build-shim] Built ${OUT} ($(stat -c%s "${OUT}") bytes)"
readelf -d "${OUT}" | grep -E 'NEEDED|SONAME' || echo "[build-shim] Verified: zero DT_NEEDED dependencies."
