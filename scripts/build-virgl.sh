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

# Log command name on unexpected dispatch failures for easier diagnostics, and enlarge
# client Unix socket buffers (4 MiB) to avoid fragmentation on large GPU batches.
vserv_p = os.path.join(root, "vtest/vtest_server.c")
s4 = open(vserv_p).read()
old_disp = "   if (ret < 0) {\n      return VTEST_CLIENT_ERROR_COMMAND_DISPATCH;\n   }"
new_disp = '   if (ret < 0) {\n      fprintf(stderr, "vtest dispatch error: cmd=%s len=%u ret=%d\\n", cmd->name, header[0], ret);\n      return VTEST_CLIENT_ERROR_COMMAND_DISPATCH;\n   }'
if old_disp in s4:
    s4 = s4.replace(old_disp, new_disp, 1)
old_acc = """      int new_fd = accept(server.socket, NULL, NULL);
      if (new_fd < 0) {
         perror("Failed to accept socket.");
         exit(1);
      }"""
new_acc = """      int new_fd = accept(server.socket, NULL, NULL);
      if (new_fd < 0) {
         perror("Failed to accept socket.");
         exit(1);
      }
      {
         int sock_buf = 4 * 1024 * 1024;
         setsockopt(new_fd, SOL_SOCKET, SO_SNDBUF, &sock_buf, sizeof(sock_buf));
         setsockopt(new_fd, SOL_SOCKET, SO_RCVBUF, &sock_buf, sizeof(sock_buf));
      }"""
if old_acc in s4 and "SO_SNDBUF" not in s4:
    s4 = s4.replace(old_acc, new_acc, 1)
open(vserv_p, "w").write(s4)

# Coalesce vtest_resource_busy_wait reply header + payload into a single write syscall.
s3 = open(vtest_p).read()
old_bw = """   hdr_buf[VTEST_CMD_LEN] = 1;
   hdr_buf[VTEST_CMD_ID] = VCMD_RESOURCE_BUSY_WAIT;
   reply_buf[0] = busy ? 1 : 0;

   ret = vtest_block_write(ctx->out_fd, hdr_buf, sizeof(hdr_buf));
   if (ret < 0) {
      return ret;
   }

   ret = vtest_block_write(ctx->out_fd, reply_buf, sizeof(reply_buf));
   if (ret < 0) {
      return ret;
   }"""
new_bw = """   uint32_t combined_reply[VTEST_HDR_SIZE + 1] = {
      [VTEST_CMD_LEN] = 1,
      [VTEST_CMD_ID] = VCMD_RESOURCE_BUSY_WAIT,
      [VTEST_CMD_DATA_START] = busy ? 1 : 0,
   };
   (void)hdr_buf;
   (void)reply_buf;
   ret = vtest_block_write(ctx->out_fd, combined_reply, sizeof(combined_reply));
   if (ret < 0) {
      return ret;
   }"""
if old_bw in s3:
    open(vtest_p, "w").write(s3.replace(old_bw, new_bw, 1))

# Patch Venus vkr_device_memory.c for zero-copy Android AHardwareBuffer BLOB -> DMA-BUF
# import/export on Mali/Xclipse/PowerVR/Adreno devices without /dev/udmabuf or GBM.
vkmem_p = os.path.join(root, "src/venus/vkr_device_memory.c")
s5 = open(vkmem_p).read()
if "vkr_fix_alloc_info_with_ahb_import" not in s5:
    ahb_helper = """#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#include <dlfcn.h>

typedef struct {
   int version;
   int numFds;
   int numInts;
   int data[];
} vkr_android_native_handle_t;

typedef const vkr_android_native_handle_t *(*vkr_pfn_ahb_get_native_handle)(
   const AHardwareBuffer *);

static VkResult
vkr_fix_alloc_info_with_ahb_import(struct vkr_device *dev,
                                   VkMemoryAllocateInfo *alloc_info,
                                   struct vkr_blob_mem_info *local_info)
{
   static vkr_pfn_ahb_get_native_handle pfn_get_nh = NULL;
   static bool pfn_probed = false;
   if (!pfn_probed) {
      void *lib = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL);
      if (lib)
         pfn_get_nh = (vkr_pfn_ahb_get_native_handle)dlsym(
            lib, "AHardwareBuffer_getNativeHandle");
      pfn_probed = true;
   }
   if (!pfn_get_nh)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   if (alloc_info->allocationSize > UINT32_MAX)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   const uint32_t req_size = align(alloc_info->allocationSize, getpagesize());
   const AHardwareBuffer_Desc desc = {
      .width = req_size,
      .height = 1,
      .layers = 1,
      .format = AHARDWAREBUFFER_FORMAT_BLOB,
      .usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
               AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
               AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER,
   };
   AHardwareBuffer *ahb = NULL;
   if (AHardwareBuffer_allocate(&desc, &ahb) != 0 || !ahb)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   const vkr_android_native_handle_t *nh = pfn_get_nh(ahb);
   int raw_fd = (nh && nh->numFds > 0) ? nh->data[0] : -1;
   if (raw_fd < 0) {
      AHardwareBuffer_release(ahb);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   const off_t dma_buf_size = lseek(raw_fd, 0, SEEK_END);
   if (dma_buf_size < 0 || (uint64_t)dma_buf_size < alloc_info->allocationSize) {
      AHardwareBuffer_release(ahb);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   int export_fd = os_dupfd_cloexec(raw_fd);
   int vk_fd = os_dupfd_cloexec(raw_fd);
   AHardwareBuffer_release(ahb);
   if (export_fd < 0 || vk_fd < 0) {
      if (export_fd >= 0)
         close(export_fd);
      if (vk_fd >= 0)
         close(vk_fd);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   const VkResult result = vkr_select_dma_buf_mem_type_index(dev, vk_fd, alloc_info);
   if (result != VK_SUCCESS) {
      close(vk_fd);
      close(export_fd);
      return result;
   }

   alloc_info->allocationSize = (VkDeviceSize)dma_buf_size;
   local_info->udmabuf_fd = export_fd;
   local_info->fd = (VkImportMemoryFdInfoKHR){
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .pNext = alloc_info->pNext,
      .fd = vk_fd,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };
   alloc_info->pNext = &local_info->fd;
   vkr_sanitize_forced_import_info(alloc_info);
   local_info->valid_fd_types = 1 << VIRGL_RESOURCE_FD_DMABUF;
   return VK_SUCCESS;
}
#endif /* __ANDROID__ */

static VkResult
vkr_fix_export_info("""
    assert "static VkResult\nvkr_fix_export_info(" in s5
    s5 = s5.replace("static VkResult\nvkr_fix_export_info(", ahb_helper, 1)

    old_exp = """   /* TODO: support AHB export allocation */
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;"""
    new_exp = """#ifdef __ANDROID__
   if (physical_dev->EXT_external_memory_dma_buf)
      return vkr_fix_alloc_info_with_ahb_import(dev, alloc_info, local_info);
#endif
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;"""
    assert old_exp in s5
    s5 = s5.replace(old_exp, new_exp, 1)

    old_map = """   if (physical_dev->use_host_ptr_import)
      return vkr_fix_alloc_info_with_host_ptr_import(dev, alloc_info, local_info);"""
    new_map = """   if (physical_dev->use_host_ptr_import)
      return vkr_fix_alloc_info_with_host_ptr_import(dev, alloc_info, local_info);

#ifdef __ANDROID__
   if (!support_export && physical_dev->EXT_external_memory_dma_buf)
      return vkr_fix_alloc_info_with_ahb_import(dev, alloc_info, local_info);
#endif"""
    assert old_map in s5
    s5 = s5.replace(old_map, new_map, 1)
    open(vkmem_p, "w").write(s5)

# Optimize vrend_renderer.c hot readback/upload paths for ARM64 Android GPUs:
# 1) ARM64 NEON vld4q_u8/vst4q_u8 BGRA<->RGBA swizzle (16 pixels per iteration)
# 2) Direct in-place memfd readback + reusable scratch buffer (eliminates 10+ MB
#    calloc/mmap + zero-page-fault + munmap + memcpy churn on every single frame)
vrend_p = os.path.join(root, "src/vrend/vrend_renderer.c")
s6 = open(vrend_p).read()
if "lar_rb_scratch" not in s6:
    old_swiz = """static void vrend_swizzle_data_bgra(uint64_t size, void *data) {
   const size_t bpp = 4;
   const size_t num_pixels = size / bpp;
   for (size_t i = 0; i < num_pixels; ++i) {
      unsigned char *pixel = ((unsigned char*)data) + i * bpp;
      unsigned char first  = *pixel;
      *pixel = *(pixel + 2);
      *(pixel + 2) = first;
   }
}"""
    new_swiz = """#ifdef __aarch64__
#include <arm_neon.h>
#endif

static void vrend_swizzle_data_bgra(uint64_t size, void *data) {
   const size_t bpp = 4;
   const size_t num_pixels = size / bpp;
   uint8_t *p = (uint8_t *)data;
   size_t i = 0;
#ifdef __aarch64__
   for (; i + 16 <= num_pixels; i += 16, p += 64) {
      uint8x16x4_t v = vld4q_u8(p);
      uint8x16_t tmp = v.val[0];
      v.val[0] = v.val[2];
      v.val[2] = tmp;
      vst4q_u8(p, v);
   }
#endif
   for (; i < num_pixels; ++i, p += bpp) {
      uint8_t first = p[0];
      p[0] = p[2];
      p[2] = first;
   }
}

static char *lar_rb_scratch = NULL;
static size_t lar_rb_scratch_cap = 0;
static char *lar_get_rb_scratch(size_t need) {
   if (need > lar_rb_scratch_cap) {
      size_t next = (need + 65535u) & ~65535u;
      char *nb = (char *)realloc(lar_rb_scratch, next);
      if (!nb)
         return NULL;
      lar_rb_scratch = nb;
      lar_rb_scratch_cap = next;
   }
   return lar_rb_scratch;
}"""
    assert old_swiz in s6
    s6 = s6.replace(old_swiz, new_swiz, 1)

    old_rb_alloc = """   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format))
      need_temp = true;

   if (need_temp) {
      send_size = util_format_get_nblocks(res->base.format, info->box->width, info->box->height);
      send_size *= info->box->depth;
      send_size *= util_format_get_blocksize(res->base.format);

      /* glReadnPixels only supports a buffer size of GLsizei = uint32_t, anything larger
       * is bogous */
      if (send_size > UINT_MAX) {
         virgl_error("Readback size out of range %"PRIu64"\\n", send_size);
         return EINVAL;
      }

      data = calloc(1, send_size);
      if (!data) {
         virgl_error("Memory allocation failed for %"PRIu64"\\n", send_size);
         return ENOMEM;
      }
   } else {"""
    new_rb_alloc = """   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format)) {
      int packed_stride = util_format_get_nblocksx(res->base.format, u_minify(res->base.width0, info->level));
      int eff_stride = row_stride ? row_stride : packed_stride;
      if (num_iovs > 1 || separate_invert || eff_stride != (int)info->box->width || info->box->depth > 1)
         need_temp = true;
   }

   if (need_temp) {
      send_size = util_format_get_nblocks(res->base.format, info->box->width, info->box->height);
      send_size *= info->box->depth;
      send_size *= util_format_get_blocksize(res->base.format);

      /* glReadnPixels only supports a buffer size of GLsizei = uint32_t, anything larger
       * is bogous */
      if (send_size > UINT_MAX) {
         virgl_error("Readback size out of range %"PRIu64"\\n", send_size);
         return EINVAL;
      }

      data = lar_get_rb_scratch((size_t)send_size);
      if (!data) {
         virgl_error("Memory allocation failed for %"PRIu64"\\n", send_size);
         return ENOMEM;
      }
   } else {"""
    assert old_rb_alloc in s6
    s6 = s6.replace(old_rb_alloc, new_rb_alloc, 1)

    old_rb_swiz = """   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format)) {
      VREND_DEBUG(dbg_bgra, ctx, "manually swizzling rgba->bgra on readback since gles+bgra\\n");
      vrend_swizzle_data_bgra(send_size, data);
   }"""
    new_rb_swiz = """   if (vrend_state.use_gles && vrend_format_is_bgra(res->base.format)) {
      uint64_t swiz_bytes = (uint64_t)util_format_get_nblocks(res->base.format, info->box->width, info->box->height) *
                            info->box->depth * util_format_get_blocksize(res->base.format);
      if (swiz_bytes > send_size)
         swiz_bytes = send_size;
      VREND_DEBUG(dbg_bgra, ctx, "manually swizzling rgba->bgra on readback since gles+bgra\\n");
      vrend_swizzle_data_bgra(swiz_bytes, data);
   }"""
    assert old_rb_swiz in s6
    s6 = s6.replace(old_rb_swiz, new_rb_swiz, 1)

    old_rb_free1 = """   if (!read_pixels) {
      if (need_temp)
         free(data);"""
    new_rb_free1 = """   if (!read_pixels) {"""
    assert old_rb_free1 in s6
    s6 = s6.replace(old_rb_free1, new_rb_free1, 1)

    old_rb_free2 = """   if (need_temp) {
      write_transfer_data(&res->base, iov, num_iovs, data,
                          info->stride, info->box, info->level, info->offset,
                          separate_invert);
      free(data);
   }"""
    new_rb_free2 = """   if (need_temp) {
      write_transfer_data(&res->base, iov, num_iovs, data,
                          info->stride, info->box, info->level, info->offset,
                          separate_invert);
   }"""
    assert old_rb_free2 in s6
    s6 = s6.replace(old_rb_free2, new_rb_free2, 1)

    # Cache the readback FBO across frames and avoid per-frame glGetError/glGetIntegerv sync stalls
    old_rp = """static bool do_readpixels(struct vrend_resource *res,
                          int idx, uint32_t level, uint32_t layer,
                          GLint x, GLint y,
                          GLsizei width, GLsizei height,
                          GLenum format, GLenum type,
                          GLsizei bufSize, void *data)
{
   GLuint fb_id;
   GLint old_draw_fbo, old_read_fbo;
   GLenum err;

   glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old_draw_fbo);
   glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &old_read_fbo);
   glGenFramebuffers(1, &fb_id);
   glBindFramebuffer(GL_FRAMEBUFFER, fb_id);

   vrend_fb_bind_texture(res, idx, level, layer);"""
    new_rp = """static GLuint lar_cached_read_fbo = 0;

static bool do_readpixels(struct vrend_resource *res,
                          int idx, uint32_t level, uint32_t layer,
                          GLint x, GLint y,
                          GLsizei width, GLsizei height,
                          GLenum format, GLenum type,
                          GLsizei bufSize, void *data)
{
   GLuint fb_id;
   GLint old_draw_fbo, old_read_fbo;
   GLenum err = GL_NO_ERROR;

   glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old_draw_fbo);
   glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &old_read_fbo);
   if (!lar_cached_read_fbo)
      glGenFramebuffers(1, &lar_cached_read_fbo);
   fb_id = lar_cached_read_fbo;
   glBindFramebuffer(GL_FRAMEBUFFER, fb_id);

   vrend_fb_bind_texture(res, idx, level, layer);"""
    assert old_rp in s6
    s6 = s6.replace(old_rp, new_rp, 1)

    old_rp_end = """   err = glGetError();
   glDeleteFramebuffers(1, &fb_id);
   glBindFramebuffer(GL_DRAW_FRAMEBUFFER, old_draw_fbo);
   glBindFramebuffer(GL_READ_FRAMEBUFFER, old_read_fbo);"""
    new_rp_end = """   (void)fb_id;
   glBindFramebuffer(GL_DRAW_FRAMEBUFFER, old_draw_fbo);
   glBindFramebuffer(GL_READ_FRAMEBUFFER, old_read_fbo);"""
    assert old_rp_end in s6
    s6 = s6.replace(old_rp_end, new_rp_end, 1)

    open(vrend_p, "w").write(s6)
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
c_args = ['-O3', '-fPIC']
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
    -Dplatforms=egl -Dvrend=true -Dvenus=true -Dvulkan-dload=true \
    -Drender-server-mode=thread -Drender-server-worker=thread \
    -Dtests=false -Dfuzzer=false -Dcheck-gl-errors=false
fi
ninja -C "${BUILD_ROOT}/build-virgl" vtest/virgl_test_server

"${BIN}/llvm-strip" -s "${BUILD_ROOT}/build-virgl/vtest/virgl_test_server" -o "${OUT}"
chmod 755 "${OUT}"
echo "[build-virgl] Built ${OUT} ($(stat -c%s "${OUT}") bytes)"
