#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEBIAN_TAG="${DEBIAN_TAG:-testing-slim}"
MODE="${1:-local}" # local | adb

if [[ "${MODE}" == "adb" ]]; then
  ARCH="aarch64"
  OCI_ARCH="arm64"
else
  ARCH="${ARCH:-$(uname -m)}"
  case "${ARCH}" in
    x86_64) OCI_ARCH="amd64" ;;
    aarch64) OCI_ARCH="arm64" ;;
    *)
      echo "Unsupported architecture: ${ARCH}" >&2
      exit 1
      ;;
  esac
fi

CACHE_DIR="${REPO_ROOT}/.cache"
TARBALL="${CACHE_DIR}/debian-${DEBIAN_TAG}-${ARCH}.tar.gz"
ROOTFS="${CACHE_DIR}/debian-${DEBIAN_TAG}-rootfs-${ARCH}"
mkdir -p "${CACHE_DIR}"

if [[ ! -f "${TARBALL}" ]]; then
  echo "[debian-test] Fetching official Debian ${DEBIAN_TAG} (${OCI_ARCH}) rootfs layer..."
  python3 - "${DEBIAN_TAG}" "${OCI_ARCH}" "${TARBALL}" <<'PY'
import json, sys, urllib.request

tag, oci_arch, out_path = sys.argv[1], sys.argv[2], sys.argv[3]

def get_json(url, headers=None):
    req = urllib.request.Request(url, headers=headers or {})
    with urllib.request.urlopen(req, timeout=60) as resp:
        return json.loads(resp.read().decode("utf-8"))

tok_url = "https://auth.docker.io/token?service=registry.docker.io&scope=repository:library/debian:pull"
token = get_json(tok_url)["token"]
auth = {"Authorization": f"Bearer {token}"}

idx_headers = {
    **auth,
    "Accept": "application/vnd.oci.image.index.v1+json, application/vnd.docker.distribution.manifest.list.v2+json",
}
index = get_json(f"https://registry-1.docker.io/v2/library/debian/manifests/{tag}", idx_headers)

digest = None
for m in index.get("manifests", []):
    plat = m.get("platform", {})
    if plat.get("os") == "linux" and plat.get("architecture") == oci_arch:
        digest = m["digest"]
        break
if not digest:
    raise SystemExit(f"Could not find linux/{oci_arch} manifest for debian:{tag}")

man_headers = {
    **auth,
    "Accept": "application/vnd.oci.image.manifest.v1+json, application/vnd.docker.distribution.manifest.v2+json",
}
manifest = get_json(f"https://registry-1.docker.io/v2/library/debian/manifests/{digest}", man_headers)
layers = manifest.get("layers", [])
if not layers:
    raise SystemExit("Manifest has no layers")
layer_digest = layers[0]["digest"]
size_mb = layers[0].get("size", 0) / (1024 * 1024)
print(f"[debian-test] Downloading layer {layer_digest[:19]}... ({size_mb:.1f} MiB)")

blob_req = urllib.request.Request(
    f"https://registry-1.docker.io/v2/library/debian/blobs/{layer_digest}",
    headers=auth,
)
with urllib.request.urlopen(blob_req, timeout=300) as resp, open(out_path + ".tmp", "wb") as f:
    while True:
        chunk = resp.read(256 * 1024)
        if not chunk:
            break
        f.write(chunk)
import os
os.replace(out_path + ".tmp", out_path)
PY
fi

if [[ "${MODE}" == "adb" ]]; then
  echo "[debian-test] Building aarch64 exec-shim and Android ARM64 core-runtime..."
  "${REPO_ROOT}/scripts/build-shim.sh" aarch64
  NDK_CLANG="${NDK_CLANG:-/home/console/Android/Sdk/ndk/29.0.14206865/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang}"
  CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER="${NDK_CLANG}" \
    cargo build --release --target aarch64-linux-android --manifest-path "${REPO_ROOT}/core-runtime/Cargo.toml"

  adb shell 'mkdir -p /data/local/tmp/lar-test/debian'
  adb push "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/core-runtime" /data/local/tmp/lar-test/core-runtime
  adb push "${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/liblar_exec_shim.so" /data/local/tmp/lar-test/liblar_exec_shim.so
  if ! adb shell '[ -f /data/local/tmp/lar-test/debian/etc/debian_version ]'; then
    # Android SELinux denies link(2) hardlinks in /data/local/tmp and untrusted_app data;
    # convert tar hardlinks to relative symlinks before pushing.
    ANDROID_TAR="${CACHE_DIR}/debian-${DEBIAN_TAG}-${ARCH}-android.tar.gz"
    if [[ ! -f "${ANDROID_TAR}" ]]; then
      echo "[debian-test] Converting tar hardlinks to symlinks for Android SELinux..."
      python3 - "${TARBALL}" "${ANDROID_TAR}" <<'PY'
import os, posixpath, sys, tarfile

src, dst = sys.argv[1], sys.argv[2]
with tarfile.open(src, "r:gz") as tin, tarfile.open(dst + ".tmp", "w:gz") as tout:
    for m in tin.getmembers():
        if m.name.startswith("dev/") or m.name.startswith("./dev/"):
            continue
        if m.islnk():
            target = m.linkname.lstrip("./")
            src_dir = posixpath.dirname(m.name.lstrip("./"))
            rel = posixpath.relpath(target, src_dir or ".")
            sym = tarfile.TarInfo(name=m.name)
            sym.type = tarfile.SYMTYPE
            sym.linkname = rel
            sym.mode = 0o777
            sym.mtime = m.mtime
            tout.addfile(sym)
        elif m.isreg():
            tout.addfile(m, tin.extractfile(m))
        else:
            tout.addfile(m)
os.replace(dst + ".tmp", dst)
PY
    fi
    adb push "${ANDROID_TAR}" /data/local/tmp/lar-test/debian.tar.gz
    adb shell 'rm -rf /data/local/tmp/lar-test/debian/* && tar -xzf /data/local/tmp/lar-test/debian.tar.gz -C /data/local/tmp/lar-test/debian'
  fi
  adb shell 'chmod 755 /data/local/tmp/lar-test/core-runtime /data/local/tmp/lar-test/liblar_exec_shim.so'

  echo
  echo "=== GALAXY S25 ARM64 ROOTLESS (Debian glibc): /bin/sh -c 'ls /etc && cat /etc/os-release && cat /etc/debian_version' ==="
  S25_OUT="$(adb shell 'timeout 15 /data/local/tmp/lar-test/core-runtime --mode rootless --rootfs /data/local/tmp/lar-test/debian -- /bin/sh -c "ls /etc && cat /etc/os-release && cat /etc/debian_version"')"
  echo "${S25_OUT}"
  grep -q "ID=debian" <<< "${S25_OUT}"
  echo "[debian-test] GALAXY S25 DEBIAN GLIBC CHECK PASSED!"
  exit 0
fi

if [[ ! -f "${ROOTFS}/etc/debian_version" ]]; then
  echo "[debian-test] Extracting Debian rootfs into ${ROOTFS}..."
  rm -rf "${ROOTFS}"
  mkdir -p "${ROOTFS}"
  tar -xzf "${TARBALL}" -C "${ROOTFS}" --exclude="dev/*"
fi

echo "[debian-test] Building core-runtime and exec-shim (${ARCH})..."
"${REPO_ROOT}/scripts/build-shim.sh" "${ARCH}"
cargo build --release --manifest-path "${REPO_ROOT}/core-runtime/Cargo.toml"
BIN="${REPO_ROOT}/core-runtime/target/release/core-runtime"

echo
echo "=== 1. Local Rootless Mode (Debian glibc, seccomp_unotify + exec-shim) ==="
OUT_ROOTLESS="$("${BIN}" --mode rootless --rootfs "${ROOTFS}" -- /bin/sh -c "ls /etc && cat /etc/os-release && cat /etc/debian_version")"
echo "${OUT_ROOTLESS}"
grep -q "ID=debian" <<< "${OUT_ROOTLESS}"
grep -qx "debian_version" <<< "${OUT_ROOTLESS}"

echo
echo "=== 2. Local Root Mode (Debian glibc, namespaces + chroot via unshare -Ur) ==="
if [[ "$(id -u)" -eq 0 ]]; then
  ROOT_RUNNER=("${BIN}")
elif command -v unshare >/dev/null 2>&1 && unshare -Ur true 2>/dev/null; then
  ROOT_RUNNER=(unshare -Ur "${BIN}")
else
  ROOT_RUNNER=()
fi

if [[ ${#ROOT_RUNNER[@]} -gt 0 ]]; then
  OUT_ROOT="$("${ROOT_RUNNER[@]}" --mode root --rootfs "${ROOTFS}" -- /bin/sh -c "cat /etc/os-release")"
  OUT_RL="$("${BIN}" --mode rootless --rootfs "${ROOTFS}" -- /bin/sh -c "cat /etc/os-release")"
  [[ "${OUT_ROOT}" == "${OUT_RL}" ]]
  echo "[debian-test] Differential check passed: root and rootless Debian /etc/os-release match identically."
fi

echo
echo "[debian-test] ALL LOCAL DEBIAN GLIBC CHECKS PASSED!"
