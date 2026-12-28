#!/usr/bin/env bash
set -euo pipefail

# Reproducibly cross-compile upstream libepoxy + virglrenderer (pure Android EGL, no GBM)
# into a standalone PIE binary (`libvirgl_server.so`) that bridges Linux Mesa `GALLIUM_DRIVER=virpipe`
# onto ANY Android device's native hardware OpenGL ES 3.2 GPU (Mali, Xclipse, PowerVR, Adreno).

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${REPO_ROOT}/core-runtime/target/aarch64-linux-android/release/libvirgl_server.so"
BUILD_ROOT="${VIRGL_BUILD_ROOT:-/tmp/lar-virgl-build}"

if [[ -f "${OUT}" && "${FORCE_REBUILD_VIRGL:-0}" != "1" ]]; then
  echo "[build-virgl] Using cached ${OUT} ($(stat -c%s "${OUT}") bytes)"
  exit 0
fi

# Locate Android NDK (prefer NDK 28/29 from ANDROID_NDK_HOME or ~/Android/Sdk/ndk)
NDK_DIR="${ANDROID_NDK_HOME:-}"
if [[ -z "${NDK_DIR}" ]]; then
  NDK_DIR="$(ls -d "${HOME}/Android/Sdk/ndk/"* 2>/dev/null | sort -V | head -n 1 || true)"
fi
if [[ -z "${NDK_DIR}" || ! -d "${NDK_DIR}" ]]; then
  echo "ERROR: Android NDK not found. Set ANDROID_NDK_HOME." >&2
  exit 1
fi

BIN="${NDK_DIR}/toolchains/llvm/prebuilt/linux-x86_64/bin"
CLANG="${BIN}/aarch64-linux-android30-clang"
CLANGXX="${BIN}/aarch64-linux-android30-clang++"
PREFIX="${BUILD_ROOT}/install"

mkdir -p "${BUILD_ROOT}" "${PREFIX}/lib/pkgconfig" "$(dirname "${OUT}")"

if [[ ! -d "${BUILD_ROOT}/libepoxy" ]]; then
  git clone --depth 1 https://github.com/anholt/libepoxy.git "${BUILD_ROOT}/libepoxy"
fi
if [[ ! -d "${BUILD_ROOT}/virglrenderer" ]]; then
  git clone --depth 1 https://gitlab.freedesktop.org/virgl/virglrenderer.git "${BUILD_ROOT}/virglrenderer"
fi

# Patch virglrenderer for pure Android EGL (no GBM / DRM render node required)
python3 - "${BUILD_ROOT}/virglrenderer" << 'PY'
import os, sys

root = sys.argv[1]
meson_p = os.path.join(root, "meson.build")
s = open(meson_p).read()
old = "if with_host_windows or with_host_darwin"
new = "if with_host_windows or with_host_darwin or host_machine.system() == 'android'"
if old in s and new not in s:
    open(meson_p, "w").write(s.replace(old, new, 1))

winsys_p = os.path.join(root, "src/vrend/vrend_winsys.c")
s2 = open(winsys_p).read()
if "#elif defined(HAVE_EPOXY_EGL_H)" not in s2:
    s2 = s2.replace(
"""      use_context = CONTEXT_EGL;
#else
      (void)preferred_fd;""",
"""      use_context = CONTEXT_EGL;
#elif defined(HAVE_EPOXY_EGL_H)
      (void)preferred_fd;
      egl = virgl_egl_init(EGL_DEFAULT_DISPLAY,
                           flags & VIRGL_RENDERER_USE_SURFACELESS,
                           flags & VIRGL_RENDERER_USE_GLES);
      if (!egl)
         return -1;
      use_context = CONTEXT_EGL;
#else
      (void)preferred_fd;""",
        1,
    )
    s2 = s2.replace(
"""      if (gbm) {
         virgl_gbm_fini(gbm);
         gbm = NULL;
      }
   } else if (use_context == CONTEXT_EGL_EXTERNAL) {
      free(egl);
      egl = NULL;
      use_context = CONTEXT_NONE;
   }
#endif""",
"""      if (gbm) {
         virgl_gbm_fini(gbm);
         gbm = NULL;
      }
   } else if (use_context == CONTEXT_EGL_EXTERNAL) {
      free(egl);
      egl = NULL;
      use_context = CONTEXT_NONE;
   }
#elif defined(HAVE_EPOXY_EGL_H)
   if (use_context == CONTEXT_EGL) {
      virgl_egl_destroy(egl);
      egl = NULL;
      use_context = CONTEXT_NONE;
   } else if (use_context == CONTEXT_EGL_EXTERNAL) {
      free(egl);
      egl = NULL;
      use_context = CONTEXT_NONE;
   }
#endif""",
        1,
    )
    open(winsys_p, "w").write(s2)

# Keep vtest socket alive on benign guest GL command errors (matching QEMU virtio-gpu),
# rather than disconnecting the client and triggering Mesa virpipe abort().
vtest_p = os.path.join(root, "vtest/vtest_renderer.c")
s3 = open(vtest_p).read()
old_submit = """   ret = virgl_renderer_submit_cmd(cbuf, ctx->ctx_id, length_dw);

   free(cbuf);
   if (ret)
      return -1;"""
new_submit = """   ret = virgl_renderer_submit_cmd(cbuf, ctx->ctx_id, length_dw);

   free(cbuf);
   if (ret) {
      /* Command packet was fully framed and consumed; keep the vtest socket alive. */
      vtest_create_implicit_fence(&renderer);
      return 0;
   }"""
if old_submit in s3:
    open(vtest_p, "w").write(s3.replace(old_submit, new_submit, 1))

# Log command name on unexpected dispatch failures for easier diagnostics.
vserv_p = os.path.join(root, "vtest/vtest_server.c")
s4 = open(vserv_p).read()
old_disp = "   if (ret < 0) {\n      return VTEST_CLIENT_ERROR_COMMAND_DISPATCH;\n   }"
new_disp = '   if (ret < 0) {\n      fprintf(stderr, "vtest dispatch error: cmd=%s len=%u ret=%d\\n", cmd->name, header[0], ret);\n      return VTEST_CLIENT_ERROR_COMMAND_DISPATCH;\n   }'
if old_disp in s4:
    open(vserv_p, "w").write(s4.replace(old_disp, new_disp, 1))
PY

cat > "${PREFIX}/lib/pkgconfig/egl.pc" << 'EOF'
Name: egl
Description: Android NDK EGL
Version: 1.5
Libs: -lEGL
Cflags:
EOF

cat > "${PREFIX}/lib/pkgconfig/glesv2.pc" << 'EOF'
Name: glesv2
Description: Android NDK GLESv3
Version: 3.2
Libs: -lGLESv3
Cflags:
EOF

cat > "${BUILD_ROOT}/android-arm64.ini" << EOF
[binaries]
c = '${CLANG}'
cpp = '${CLANGXX}'
ar = '${BIN}/llvm-ar'
strip = '${BIN}/llvm-strip'
pkg-config = 'pkg-config'

[built-in options]
c_args = ['-O2', '-fPIC']
c_link_args = ['-Wl,-z,max-page-size=16384']

[properties]
pkg_config_libdir = '${PREFIX}/lib/pkgconfig'

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF

if [[ ! -f "${PREFIX}/lib/libepoxy.a" ]]; then
  rm -rf "${BUILD_ROOT}/build-epoxy"
  PKG_CONFIG_LIBDIR="${PREFIX}/lib/pkgconfig" meson setup "${BUILD_ROOT}/build-epoxy" "${BUILD_ROOT}/libepoxy" \
    --cross-file "${BUILD_ROOT}/android-arm64.ini" \
    --prefix="${PREFIX}" \
    --default-library=static \
    -Dglx=no -Dx11=false -Degl=yes -Dtests=false -Ddocs=false
  ninja -C "${BUILD_ROOT}/build-epoxy" install
fi

if [[ ! -f "${BUILD_ROOT}/build-virgl/vtest/virgl_test_server" ]]; then
  rm -rf "${BUILD_ROOT}/build-virgl"
  PKG_CONFIG_LIBDIR="${PREFIX}/lib/pkgconfig" meson setup "${BUILD_ROOT}/build-virgl" "${BUILD_ROOT}/virglrenderer" \
    --cross-file "${BUILD_ROOT}/android-arm64.ini" \
    --prefix="${PREFIX}" \
    --default-library=static \
    -Dplatforms=egl -Dvrend=true -Dvenus=false -Dtests=false -Dfuzzer=false -Dcheck-gl-errors=false
fi
ninja -C "${BUILD_ROOT}/build-virgl" vtest/virgl_test_server

"${BIN}/llvm-strip" -s "${BUILD_ROOT}/build-virgl/vtest/virgl_test_server" -o "${OUT}"
chmod 755 "${OUT}"
echo "[build-virgl] Built ${OUT} ($(stat -c%s "${OUT}") bytes)"
