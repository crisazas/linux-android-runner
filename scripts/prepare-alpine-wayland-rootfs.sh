#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ALPINE_BRANCH="${ALPINE_BRANCH:-v3.21}"
ALPINE_VERSION="${ALPINE_VERSION:-3.21.3}"
ARCH="aarch64"

CACHE_DIR="${REPO_ROOT}/.cache"
BASE_TAR="${CACHE_DIR}/alpine-minirootfs-${ALPINE_VERSION}-${ARCH}.tar.gz"
PKG_CACHE="${CACHE_DIR}/alpine-pkgs-${ALPINE_BRANCH}-${ARCH}"
OUT_TAR="${CACHE_DIR}/alpine-foot-${ALPINE_VERSION}-${ARCH}-android.tar.gz"

mkdir -p "${CACHE_DIR}" "${PKG_CACHE}"

if [[ ! -f "${BASE_TAR}" ]]; then
  echo "[wayland-rootfs] Downloading Alpine minirootfs (${ALPINE_VERSION}, ${ARCH})..."
  curl -fL --progress-bar \
    "https://dl-cdn.alpinelinux.org/alpine/${ALPINE_BRANCH}/releases/${ARCH}/alpine-minirootfs-${ALPINE_VERSION}-${ARCH}.tar.gz" \
    -o "${BASE_TAR}"
fi

echo "[wayland-rootfs] Resolving and bundling Alpine ${ALPINE_BRANCH} (${ARCH}) packages for foot..."
python3 - "${ALPINE_BRANCH}" "${ARCH}" "${BASE_TAR}" "${PKG_CACHE}" "${OUT_TAR}" <<'PY'
import io, os, posixpath, sys, tarfile, urllib.request

branch, arch, base_tar, pkg_cache, out_tar = sys.argv[1:6]
repos = ["main", "community"]
base_url = f"https://dl-cdn.alpinelinux.org/alpine/{branch}"

pkgs = {}       # name -> dict(repo, name, ver, deps, provides)
providers = {}  # virtual_or_so -> pkg_name

for repo in repos:
    idx_path = os.path.join(pkg_cache, f"APKINDEX-{repo}.tar.gz")
    if not os.path.exists(idx_path):
        url = f"{base_url}/{repo}/{arch}/APKINDEX.tar.gz"
        print(f"[wayland-rootfs] Downloading {url}...")
        urllib.request.urlretrieve(url, idx_path + ".tmp")
        os.replace(idx_path + ".tmp", idx_path)

    with tarfile.open(idx_path, "r:gz") as tf:
        idx_text = tf.extractfile("APKINDEX").read().decode("utf-8", errors="replace")

    for block in idx_text.strip().split("\n\n"):
        rec = {"repo": repo, "deps": [], "provides": []}
        for line in block.splitlines():
            if len(line) < 2 or line[1] != ":":
                continue
            k, v = line[0], line[2:]
            if k == "P":
                rec["name"] = v
            elif k == "V":
                rec["ver"] = v
            elif k == "D":
                rec["deps"] = v.split()
            elif k == "p":
                rec["provides"] = v.split()
        if "name" not in rec or "ver" not in rec:
            continue
        name = rec["name"]
        pkgs[name] = rec
        providers.setdefault(name, name)
        for prov in rec["provides"]:
            sym = prov.split("=")[0].split(">")[0].split("<")[0]
            providers.setdefault(sym, name)

def strip_ver(dep):
    for sep in ("=", ">", "<", "~"):
        if sep in dep:
            dep = dep.split(sep)[0]
    return dep

seeds = ["foot", "font-dejavu", "fontconfig", "ncurses-terminfo-base"]
resolved = []
seen = set()
queue = list(seeds)

while queue:
    dep = queue.pop(0)
    if dep.startswith("!"):
        continue
    key = strip_ver(dep)
    pkg_name = pkgs[key]["name"] if key in pkgs else providers.get(key)
    if not pkg_name or pkg_name in seen:
        continue
    # Skip packages already present in minirootfs base that don't need overwriting
    if pkg_name in ("alpine-baselayout", "alpine-keys", "apk-tools", "busybox", "musl"):
        seen.add(pkg_name)
        continue
    seen.add(pkg_name)
    resolved.append(pkgs[pkg_name])
    for d in pkgs[pkg_name]["deps"]:
        queue.append(d)

print(f"[wayland-rootfs] Resolved {len(resolved)} packages: " + ", ".join(p["name"] for p in resolved))

apk_files = []
for p in resolved:
    fname = f"{p['name']}-{p['ver']}.apk"
    fpath = os.path.join(pkg_cache, fname)
    if not os.path.exists(fpath):
        url = f"{base_url}/{p['repo']}/{arch}/{fname}"
        urllib.request.urlretrieve(url, fpath + ".tmp")
        os.replace(fpath + ".tmp", fpath)
    apk_files.append(fpath)

print(f"[wayland-rootfs] Repacking combined Android-safe rootfs tarball -> {out_tar}...")
written_names = set()

def add_tar_contents(tar_path, tout, skip_meta=False):
    # Alpine .apk files are concatenated gzip streams; Python tarfile handles them when
    # reading sequentially if we scan gzip members, or use standard r:gz after skipping signature stream.
    raw = open(tar_path, "rb").read()
    # Find gzip headers (1f 8b 08) and parse the last stream (the data tar.gz) for .apk files.
    streams = []
    pos = 0
    while True:
        idx = raw.find(b"\x1f\x8b\x08", pos)
        if idx == -1:
            break
        streams.append(idx)
        pos = idx + 3

    target_bytes = raw[streams[-1]:] if (skip_meta and len(streams) > 1) else raw
    with tarfile.open(fileobj=io.BytesIO(target_bytes), mode="r:gz") as tin:
        for m in tin.getmembers():
            norm = m.name.lstrip("./")
            if not norm or norm.startswith("dev/") or norm.startswith(".PKGINFO") or norm.startswith(".SIGN.") or norm.startswith(".pre-") or norm.startswith(".post-"):
                continue
            if norm in written_names and not m.isdir():
                continue
            if m.islnk():
                target = m.linkname.lstrip("./")
                src_dir = posixpath.dirname(norm)
                rel = posixpath.relpath(target, src_dir or ".")
                sym = tarfile.TarInfo(name=norm)
                sym.type = tarfile.SYMTYPE
                sym.linkname = rel
                sym.mode = 0o777
                sym.mtime = m.mtime
                tout.addfile(sym)
                written_names.add(norm)
            elif m.isreg():
                m.name = norm
                tout.addfile(m, tin.extractfile(m))
                written_names.add(norm)
            elif m.issym():
                m.name = norm
                tout.addfile(m)
                written_names.add(norm)
            elif m.isdir():
                if norm not in written_names:
                    m.name = norm
                    tout.addfile(m)
                    written_names.add(norm)

with tarfile.open(out_tar + ".tmp", "w:gz") as tout:
    add_tar_contents(base_tar, tout, skip_meta=False)
    for af in apk_files:
        add_tar_contents(af, tout, skip_meta=True)

    # Add readable foot.ini for high-DPI mobile screens
    foot_ini = b"[main]\nfont=DejaVu Sans Mono:size=18\ninitial-window-mode=maximized\n\n[colors]\nbackground=121318\nforeground=e6edf3\n"
    for d in ("root/.config", "root/.config/foot"):
        if d not in written_names:
            di = tarfile.TarInfo(name=d)
            di.type = tarfile.DIRTYPE
            di.mode = 0o755
            tout.addfile(di)
            written_names.add(d)
    fi = tarfile.TarInfo(name="root/.config/foot/foot.ini")
    fi.size = len(foot_ini)
    fi.mode = 0o644
    tout.addfile(fi, io.BytesIO(foot_ini))

os.replace(out_tar + ".tmp", out_tar)
print(f"[wayland-rootfs] Done! {out_tar} ({os.path.getsize(out_tar)/(1024*1024):.1f} MiB)")
PY
