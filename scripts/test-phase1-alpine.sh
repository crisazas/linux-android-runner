#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ALPINE_BRANCH="${ALPINE_BRANCH:-v3.21}"
ALPINE_VERSION="${ALPINE_VERSION:-3.21.3}"
ARCH="${ARCH:-$(uname -m)}"

case "${ARCH}" in
  x86_64|aarch64) ;;
  *)
    echo "Unsupported architecture: ${ARCH} (expected x86_64 or aarch64)" >&2
    exit 1
    ;;
esac

CACHE_DIR="${REPO_ROOT}/.cache"
TARBALL="${CACHE_DIR}/alpine-minirootfs-${ALPINE_VERSION}-${ARCH}.tar.gz"
ROOTFS="${CACHE_DIR}/alpine-rootfs-${ARCH}"
URL="https://dl-cdn.alpinelinux.org/alpine/${ALPINE_BRANCH}/releases/${ARCH}/alpine-minirootfs-${ALPINE_VERSION}-${ARCH}.tar.gz"

mkdir -p "${CACHE_DIR}"

if [[ ! -f "${TARBALL}" ]]; then
  echo "[test] Downloading Alpine minirootfs (${ALPINE_VERSION}, ${ARCH})..."
  curl -fL --progress-bar "${URL}" -o "${TARBALL}"
fi

if [[ ! -f "${ROOTFS}/etc/alpine-release" ]]; then
  echo "[test] Extracting minirootfs into ${ROOTFS}..."
  rm -rf "${ROOTFS}"
  mkdir -p "${ROOTFS}"
  tar -xzf "${TARBALL}" -C "${ROOTFS}"
fi

echo "[test] Building core-runtime and exec-shim (${ARCH})..."
"${REPO_ROOT}/scripts/build-shim.sh" "${ARCH}"
cargo build --release --manifest-path "${REPO_ROOT}/core-runtime/Cargo.toml"
BIN="${REPO_ROOT}/core-runtime/target/release/core-runtime"

echo
echo "=== 1. Rootless Mode (seccomp_unotify + SECCOMP_IOCTL_NOTIF_ADDFD) ==="
echo "[test] Running: /bin/busybox ls /"
LS_OUT="$("${BIN}" --mode rootless --rootfs "${ROOTFS}" -- /bin/busybox ls /)"
echo "${LS_OUT}"
grep -qx "etc" <<< "${LS_OUT}"
grep -qx "bin" <<< "${LS_OUT}"

echo
echo "[test] Running: /bin/busybox cat /etc/os-release"
OS_RELEASE_ROOTLESS="$("${BIN}" --mode rootless --rootfs "${ROOTFS}" -- /bin/busybox cat /etc/os-release)"
echo "${OS_RELEASE_ROOTLESS}"
grep -q "ID=alpine" <<< "${OS_RELEASE_ROOTLESS}"

echo
echo "[test] Running: /bin/busybox ls /etc (verifying alpine-release)"
ETC_OUT="$("${BIN}" --mode rootless --rootfs "${ROOTFS}" -- /bin/busybox ls /etc)"
grep -qx "alpine-release" <<< "${ETC_OUT}"

echo
echo "[test] Running: /bin/sh -c 'ls /etc && cat /etc/os-release' (nested execve via exec-shim)"
SH_OUT_ROOTLESS="$("${BIN}" --mode rootless --rootfs "${ROOTFS}" -- /bin/sh -c "ls /etc && cat /etc/os-release")"
grep -qx "alpine-release" <<< "${SH_OUT_ROOTLESS}"
grep -q "ID=alpine" <<< "${SH_OUT_ROOTLESS}"

echo
echo "[test] Verifying read-only --bind mount in rootless mode..."
BIND_DIR="$(mktemp -d)"
trap 'rm -rf "${BIND_DIR}"' EXIT
echo "hello-from-host" > "${BIND_DIR}/probe.txt"
BIND_OUT="$("${BIN}" --mode rootless --rootfs "${ROOTFS}" --bind "${BIND_DIR}:/mnt/host:ro" -- /bin/busybox cat /mnt/host/probe.txt)"
echo "bind output: ${BIND_OUT}"
[[ "${BIND_OUT}" == "hello-from-host" ]]

echo
echo "=== 2. Root Mode (Linux namespaces + bind mounts + chroot) ==="
if [[ "$(id -u)" -eq 0 ]]; then
  ROOT_RUNNER=("${BIN}")
elif command -v unshare >/dev/null 2>&1 && unshare -Ur true 2>/dev/null; then
  echo "[test] Running root mode inside unprivileged user namespace (unshare -Ur)..."
  ROOT_RUNNER=(unshare -Ur "${BIN}")
else
  echo "[test] Skipping root mode test (requires UID 0 or unprivileged unshare -Ur)."
  ROOT_RUNNER=()
fi

if [[ ${#ROOT_RUNNER[@]} -gt 0 ]]; then
  echo "[test] Running: /bin/sh -c 'ls /etc && cat /etc/os-release'"
  ROOT_OUT="$("${ROOT_RUNNER[@]}" --mode root --rootfs "${ROOTFS}" -- /bin/sh -c "ls /etc && cat /etc/os-release")"
  echo "${ROOT_OUT}"
  grep -qx "alpine-release" <<< "${ROOT_OUT}"
  grep -q "ID=alpine" <<< "${ROOT_OUT}"

  OS_RELEASE_ROOT="$("${ROOT_RUNNER[@]}" --mode root --rootfs "${ROOTFS}" -- /bin/busybox cat /etc/os-release)"
  if [[ "${OS_RELEASE_ROOT}" != "${OS_RELEASE_ROOTLESS}" ]]; then
    echo "[test] ERROR: Differential mismatch between root and rootless /etc/os-release!" >&2
    exit 1
  fi
  echo "[test] Differential check passed: root and rootless /etc/os-release match identically."
fi

echo
echo "[test] ALL PHASE 1 ALPINE CHECKS PASSED!"
